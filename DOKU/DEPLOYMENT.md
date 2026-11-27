# Deployment und Betrieb

Wie ein Image auf das Geraet kommt. Versionierung und Release-Ablauf im
Detail: [Development.md](Development.md) §4.

## Flashen per USB

Fuer Erstinbetriebnahme und Recovery:

```bash
./flash.sh                 # baut env esp32s3 mit Versions-Guard, flasht, startet den Monitor
pio run -e esp32s3 -t upload --upload-port /dev/ttyACM0   # nur flashen
pio device monitor -b 115200
```

Aenderungen an `partitions.csv` (z. B. `logstore`, `factory`, `script`)
gehen nur per USB, nicht per OTA. Pinbelegung und Kalibrierung:
[Hardware.md](Hardware.md).

## OTA-Update

```bash
./build.sh --no-hw                               # -> binary/fountain-<version>.bin
./OTA_update.sh binary/fountain-<version>.bin    # kopiert nach ../fountainer_server/FIRMWARE_UPDATES/
```

Ablauf auf dem Geraet:

1. **Angebot** – nach jedem (Re-)Connect sendet das Geraet `ota_check`; der
   Server antwortet `ota_none` oder mit einem signierten `ota_available`
   (Version, URL, Groesse, SHA-256). Ein `reboot`-Kommando stoesst die
   Pruefung sofort an.
2. **Link-Sperre** – bei Link-Zustand POOR lehnt das Geraet ab
   (`link_poor`); der Server bietet beim naechsten Connect erneut an.
3. **Download** – HTTPS mit CA-Pinning und Client-Zertifikat in den
   inaktiven Slot (`ota_0`/`ota_1`, je 7,5 MB).
4. **Pruefen vor Aktivieren** – SHA-256 der Partition gegen das Manifest und
   RSA-3072-Signatur des Images. Fehler -> Abbruch, alter Slot bleibt aktiv.
5. **Aktivieren** – `otadata` umschalten, `ota_status: applied`, sauberer
   WLAN-Abbau, Neustart.

Stromausfall vor Schritt 5 laesst das Geraet auf dem alten Slot. Ein
abgebrochener Download wird nicht fortgesetzt, sondern neu begonnen.

## Netzwerk-Konfiguration aus der Ferne

`Network_*`-Datenpunkte schreiben und mit `Network_Save = 4` einen
Trial-Reboot ausloesen: die neue Konfiguration bleibt nur, wenn innerhalb
von 120 s eine Server-Session zustande kommt, sonst automatischer Rollback
auf `Backup_*`. Details: [Robustness.md](Robustness.md).

## Serienfertigung

Ein signiertes Release-Image fuer alle Geraete; die geraeteindividuelle
Identitaet (Seriennummer, `device_id = esp32-<wifi-sta-mac>`, Zertifikat,
HMAC-Key) liegt in der `factory`-Partition.

```bash
python3 tools/create_devices.py --batch <charge> --mac 02:00:00:00:00:01 --server <server-host>
python3 tools/build_release.py  --env esp32s3_prod
python3 tools/build_device.py   --serial FNT-XXXXXX
python3 tools/flash_device.py   --serial FNT-XXXXXX --port /dev/ttyACM0
python3 tools/verify_device.py  --serial FNT-XXXXXX --port /dev/ttyACM0
python3 tools/register_server_devices.py --serial FNT-XXXXXX
```

Die Geraeteliste steht in `production/devices.json`, die Geheimnisse
liegen ausserhalb des Repositorys. Seriennummern werden nie wiederverwendet,
vorhandene Eintraege nie ueberschrieben. Ohne factory-Partition nutzt die
Firmware eine einkompilierte Labor-Identitaet. PKI: [Zertifikate.md](Zertifikate.md).

## Sicherheit im Betrieb

| Mechanismus | Stand |
|---|---|
| WSS mit mTLS (CA-Pinning, Geraetezertifikat) | aktiv, wenn Zertifikate eingebettet bzw. in der factory-Partition sind; sonst `ws://` (Labor) |
| Bearer-Token beim WebSocket-Upgrade | aktiv |
| HMAC-SHA256 fuer Steuernachrichten, Replay-Schutz | aktiv |
| Signierte OTA-Images (RSA-3072, Software-Pruefung) | aktiv |
| Secure Boot v2, Flash-Verschluesselung | vorbereitet (Images im Secure-Boot-v2-Format), eFuses bewusst nicht gebrannt |

## Lokaler Zugriff

- **Wartungszugang:** WSS-Server auf Port 4443 (mTLS, gleiche CA), gleiches
  Protokoll wie zum Server; Gegenstueck ist der Wartungsclient im Server-Repo.
- **Web-UI:** HTTP auf Port 80 mit Basic-Auth (`Web_User`/`Web_Password`),
  Script bearbeiten und aktivieren: [WebUI.md](WebUI.md).
- **CANopen:** optionaler Slave am CAN-Bus: [CANopen.md](CANopen.md).
