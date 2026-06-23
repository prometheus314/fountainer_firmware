# Update-Prozess (OTA) — Fountainer Firmware

Stand: v4.22.1 (2026-07-09). Beschreibt den kompletten Weg eines Firmware-
Updates vom Build bis zum aktivierten Boot-Slot — insbesondere, **wie der
ESP32-S3 sich das Update herunterlädt**. Alle Schritte sind auf dem Testbed
live verifiziert (inkl. der Negativtests in §7).

## 1. Überblick / Rollen

```text
Build-Host (dieser Rechner)          Linux-Server (VM, 192.168.1.12)      ESP32-S3 (192.168.1.51)
─────────────────────────            ────────────────────────────────     ───────────────────────
version.txt -> Build (PlatformIO)    FIRMWARE_UPDATES/ (FirmwareStore)    ota_check bei (Re-)Connect
RSA-Signatur (Post-Build-Script) --> fountain-X.Y.Z.bin                -> ota_available (signiert)
Verify + Staging (Kopie)             wss :8443 (mTLS) + https :8080   <-- Download esp_https_ota
                                     ota_status-Protokollierung          sha256- & RSA-Verify -> Reboot
```

Beteiligte Quellen: `tools/sign_firmware.py`, `flash.sh`,
`src/network/ota_task.c`, `src/network/task_com.c`,
`src/components/clientside_protocol/` (Protokoll), serverseitig
`server/ota.py` (FirmwareStore), `server/app.py` (`_on_ota_check`),
`server/http_firmware.py` (https-Auslieferung).

## 2. Build & Signierung (Build-Host)

1. **Version setzen**: `echo "4.23.0" > version.txt` — die Version landet im
   ESP-IDF-App-Descriptor des Images (Offset 48, 32 Bytes).
2. **Bauen**: `pio run -e esp32s3_ota` (identisch zu `esp32s3`; getrenntes
   Build-Verzeichnis für OTA-Artefakte).
3. **Signieren (automatisch)**: `tools/sign_firmware.py` hängt als
   Post-Build-Action an `firmware.bin` und ersetzt es in-place durch die
   signierte Fassung:
   `espsecure.py sign_data --version 2 --keyfile ../CA/ota_signing/ota_signing_key.pem`
   (RSA-3072-Signaturblock, „Signed App Verification without Secure Boot" —
   KEINE eFuses, vollständig reversibel).
4. **⚠ Stale-Build-Falle**: Ein inkrementeller Build übernimmt eine
   version.txt-Änderung nicht immer. Immer die EINGEBETTETE Version prüfen
   (macht `flash.sh` automatisch):
   ```bash
   dd if=.pio/build/esp32s3_ota/firmware.bin bs=1 skip=48 count=32 | tr -d '\0'
   # weicht sie ab: pio run -e esp32s3_ota -t clean && erneut bauen
   ```
5. **Signatur prüfen**:
   ```bash
   espsecure.py verify_signature --version 2 \
       --keyfile ../CA/ota_signing/ota_signing_key.pem firmware.bin
   ```

## 3. Staging auf dem Server

```bash
cp .pio/build/esp32s3_ota/firmware.bin \
   ../fountainer_server/FIRMWARE_UPDATES/fountain-4.23.0.bin
```

Der `FirmwareStore` scannt das Verzeichnis bei jeder Anfrage: Version aus dem
Dateinamen (`fountain-<semver>.bin`), dazu Größe und **sha256** des Images.
Kein Server-Neustart nötig.

## 4. Update-Angebot (Protokoll, Server → ESP)

- Der ESP sendet **`ota_check` genau einmal je (Re-)Connect** — direkt nach
  akzeptiertem `hello_ack` (die Nachricht dient zugleich als signierter
  Session-Proof, seq=1). Er enthält `current_version`.
- Der Server vergleicht semantisch (`FirmwareStore.newer_than`):
  - keine neuere Datei → **`ota_none`** (unsigniert) → Betrieb startet normal.
  - neuere Datei → **`ota_available`** — SIGNIERT (HMAC, scope=control) und
    damit das **attestierte Manifest** des Updates:
    ```json
    { "version": "4.23.0",
      "url": "https://192.168.1.12:8080/fountain-4.23.0.bin",
      "size": 1234567,
      "sha256": "<hex>" }
    ```
- **Anstoßen eines Updates bei laufender Session**: da `ota_check` nur beim
  Connect passiert, nach dem Staging einmal das (signierte) `reboot`-Kommando
  schicken — der ESP verbindet neu und zieht das Update:
  ```bash
  curl -b ck.txt -H "Content-Type: application/json" \
       -d '{"device_id":"esp32-…","command":"reboot"}' \
       http://192.168.1.12:8010/api/command
  ```

## 5. Download auf dem ESP32-S3 (Kern des Prozesses)

Ablauf in `src/network/ota_task.c`; ausgelöst durch den Protokoll-Callback
`on_ota` (nur nach ERFOLGREICHER Signaturprüfung der `ota_available`-Nachricht
in der Protokollkomponente):

1. **Job-Kopie + eigener Task**: `ota_start()` kopiert url/version/size/sha256
   aus der Nachricht (sie ist danach weg) und startet den einmaligen
   `ota_run`-Task — der WebSocket-Task wird NIE blockiert. Zusätzlich hält
   `power_mgmt_activity_note()` das System im HIGH-Modus (160 MHz, kein
   Modem-Sleep) für maximale Downloadrate.
2. **HTTPS-Client mit mTLS**: Der Download nutzt `esp_https_ota` (Advanced
   API) über `esp_http_client` mit
   - `cert_pem` = eigene Root-CA (**CA-Pinning** — nur unser Server),
   - `client_cert_pem`/`client_key_pem` = Geräte-Zertifikat (**der Server
     verlangt ein Client-Zertifikat**, Fremde bekommen das Binary nicht),
   - 30-s-Timeout. (Unprovisioniert = NULL-Felder → Klartext-http-Fallback
     nur für die Entwicklung.)
3. **Streaming in den inaktiven Slot**: `esp_https_ota_begin()` öffnet die
   Verbindung und wählt automatisch die INAKTIVE App-Partition
   (`ota_0`/`ota_1`, je 7,5 MB — die laufende Firmware bleibt unberührt).
   Dann streamt eine Schleife aus `esp_https_ota_perform()` das Image in
   Chunks direkt in den Flash; der Fortschritt (`ota_status downloading`,
   Prozent aus `get_image_len_read`/`get_image_size`) geht parallel über die
   bestehende WebSocket-Session an den Server. Ein `dp_read` WÄHREND des
   Downloads funktioniert weiter (TX-Queue-Architektur).
4. **Vollständigkeit**: `esp_https_ota_is_complete_data_received()` — bei
   Abbruch/Verlust: `abort()` (Slot wird NICHT aktiviert), `ota_status
   failed/download_failed`.
5. **sha256-Attestierung**: VOR der Aktivierung liest `ota_verify_sha256()`
   den frisch geschriebenen Slot in 4-KB-Blöcken zurück und vergleicht mit
   dem **server-attestierten** Hash aus dem signierten Manifest. Mismatch →
   `abort()` + `ota_status failed/sha256_mismatch`. (Erst dieser Schritt
   macht aus Transportintegrität echte Authentizität der DATEI.)
6. **RSA-Signaturprüfung + Aktivierung**: `esp_https_ota_finish()` prüft den
   RSA-3072-Signaturblock des Images (Bootloader-Konfiguration
   `SECURE_SIGNED_APPS_NO_SECURE_BOOT` + `…ON_UPDATE`) und schreibt erst bei
   Erfolg den neuen Boot-Slot in die `otadata`-Partition. Ein unsigniertes
   oder falsch signiertes Image endet hier als `finish_failed` — das Gerät
   läuft unverändert weiter.
7. **Reboot**: `ota_status applied` (100 %) wird gesendet, 500 ms Wartezeit
   damit der Frame das Gerät verlässt, dann **sauberer WLAN-Teardown**
   (`wlan_com_teardown_for_reboot`: protected Deauth + Warten auf
   STA_DISCONNECTED — sonst hält der AP die 802.11w-Association und
   verweigert den Re-Login minutenlang) und `esp_restart()`.
8. **Nach dem Boot**: Der neue Slot startet; beim Reconnect meldet
   `ota_check` die neue Version → `ota_none`. Alle Phasen erscheinen
   zusätzlich als Events (`EVT_OTA_STARTED/APPLIED/FAILED/
   REJECTED_UNSIGNED`) und strukturierte Log-Records (Modul `ota`), die der
   Server über `log_read` einsammelt.

**Hinweis Datenpunkte**: Erhöht ein Update `DP_CFG_VERSION` (NVS-Schema),
werden beim ersten Boot alle RW/NVS-Datenpunkte aus den network.json-
Defaults neu geseedet — Laufzeit-Konfiguration vorher sichern, falls nötig.

## 6. Fehlerfälle (Verhalten je Phase)

| Phase | Fehler | Verhalten |
|---|---|---|
| begin | Verbindung/TLS | `ota_status failed/begin_failed`; Gerät läuft weiter |
| Download | Abbruch/kurz | `abort()` → Slot inaktiv, `download_failed` |
| sha256 | Mismatch | `abort()` → Slot inaktiv, `sha256_mismatch` |
| finish | Signatur ungültig | `finish_failed` + `EVT_OTA_REJECTED_UNSIGNED`; Slot inaktiv |
| jede | — | ERROR-Record im Log-Ring (Flash-Ebene: persistiert) |

Ein fehlgeschlagenes OTA hinterlässt also NIE ein teilaktives System — die
laufende Firmware bleibt bootfähig, ein erneutes Angebot kommt beim nächsten
Connect.

## 7. Sicherheitskette (dreischichtig, live negativ-getestet)

1. **Transport**: wss/https mit mTLS (CA-Pinning + Pflicht-Client-Zertifikat)
   — Test: ohne Client-Zertifikat lehnt der Server ab.
2. **Manifest**: `ota_available` ist HMAC-signiert (scope=control) und
   attestiert url+size+**sha256** — ein manipuliertes Binary scheitert am
   Hash-Vergleich VOR der Aktivierung.
3. **Image**: RSA-3072-Signaturblock, geprüft von der laufenden App bei
   `finish()` — Test: unsigniertes Image → `finish_failed`, kein Slot-Wechsel.

## 8. Grenzen des OTA / USB-Fallback

- **Nicht per OTA änderbar**: Bootloader und **Partitionstabelle** (deshalb
  war die logstore-Partition ein USB-Meilenstein). Prozedur dafür:
  `otadata` löschen (Region 0xf000/0x2000, damit ota_0 bootet) und
  `pio run -e esp32s3 -t upload` — liegt die neue Partition HINTER den
  unveränderten Slots, bleibt sogar die NVS-Konfiguration erhalten.
- **USB-Erstflashen/Notfall**: `./flash.sh` (baut, prüft eingebettete
  Version, flasht komplett). esptool immer über den vollen Pfad
  `~/.platformio/packages/tool-esptoolpy/esptool.py` aufrufen
  (`python -m esptool` existiert im penv nicht).

## 9. Kurzreferenz: komplettes Update in 5 Kommandos

```bash
cd fountainer_firmware
echo "4.23.0" > version.txt
pio run -e esp32s3_ota                       # baut + signiert (Post-Script)
dd if=.pio/build/esp32s3_ota/firmware.bin bs=1 skip=48 count=32 | tr -d '\0'  # muss 4.23.0 zeigen!
cp .pio/build/esp32s3_ota/firmware.bin ../fountainer_server/FIRMWARE_UPDATES/fountain-4.23.0.bin
# dann per Web-UI/API das reboot-Kommando senden -> Gerät zieht das Update beim Reconnect
```
