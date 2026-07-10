# Härtetest-Protokoll — 10.07.2026

Getestet wurde die komplette Update- und Verbindungskette am realen Gerät
(ESP32-S3, ohne USB-Verbindung — reine Fernwartung über WLAN/wss+mTLS).
Alle Störungen wurden physisch bzw. real herbeigeführt; jede Bewertung
stützt sich auf forensische Belege aus den Geräte-Logs (Reset-Gründe,
lückenlose Zeitstempel, strukturierte Event-Records).

## Ergebnisübersicht

| # | Störung | Ergebnis | Beleg |
|---|---|---|---|
| 1 | WLAN-Ausfall ~4 min (Access Point aus) | ✅ bestanden | kein Reboot (Uptime zählt durch), Offline-Aufzeichnung, lückenlose Nachlieferung |
| 2 | Stromausfall **mitten im OTA-Download** | ✅ bestanden | Boot auf alter Version (`reset=power-on`), Selbstheilung beim nächsten Connect |
| 3 | Stromausfall **zwischen `applied` und Reboot** | ✅ bestanden | Boot direkt in die **neue** Version (`reset=power-on`) — Umschaltung atomar |
| 4 | **Manipuliertes Image** wird angeboten | ✅ bestanden (mit Befund → behoben) | Ablehnung durch Image-/Signaturprüfung, `OTA_REJECTED_UNSIGNED` geloggt, Betrieb ungestört |

## Test 1 — WLAN-Ausfall

Ablauf: AP „TestNet" um ~18:12 ausgeschaltet, ~5 min später wieder ein.

- 18:13:39 Gerät erkennt Beacon-Timeout → `SESSION_LOST`, Powermodus zurück auf HIGH
- 18:13:50 `LINK_POOR` (Score 34); Reconnect-Versuche alle ~15 s
- ab 18:14:00 **Offline-Recorder**: Pumpen-Telemetrie exakt im 30-s-Raster,
  Netz-Samples im 60-s-Raster — ohne ein einziges Loch
- 18:14:16 Server erklärt das Gerät nach 150 s Heartbeat-Timeout für offline
  (bewusst träge: im Slow-Grid sendet das Gerät nur alle 60 s)
- 18:16:32 Geräte-Watchdog Kanal „session": **Soft-Recovery** (WS-Neustart) als
  Stufe 1; ein Reboot ist konstruktiv gesperrt (`reboot_allowed = link_up` —
  „ohne Funk hilft kein Neustart") → **Bootschleifen durch Funkausfall unmöglich**
- 18:17:35 AP zurück → Session binnen Sekunden; 18:17:42–53 lückenlose
  Nachlieferung von 226 Records aus dem Offline-Fenster

Beobachtung: ~1 min Records von vor dem Abriss wurde doppelt geliefert
(At-least-once-Semantik des quittierten Log-Protokolls — lieber doppelt als
verloren). Optionale Verbesserung: Dedupe per Sequenznummer beim JSONL-Schreiben.

## Test 2 — Stromausfall im Download

- 18:25:29 Download 4.30.1→4.30.2 startet; Versorgung mitten im Download gezogen
- 18:26:30 nach Stromwiederkehr: Boot-Record **`reset=power-on`**, Gerät meldet
  unversehrt die **alte** 4.30.1 — das halb geschriebene Image in der inaktiven
  Partition wurde nie aktiviert
- Server bietet erneut an → Download #2 → applied → Reboot (`reset=software`)
  → 4.30.2 läuft. **Selbstheilend, kein manueller Eingriff.**

## Test 3 — Stromausfall zwischen `applied` und Reboot

Das reale Fenster beträgt nur ~5 s und war manuell nicht treffbar (zwei
Fehlversuche — was selbst ein Ergebnis ist: die Exposition ist winzig). Für
den Nachweis wurde eine Testfirmware (4.30.5) mit auf 20 s gestrecktem
`applied`→Reboot-Delay installiert; das Folgeupdate (4.30.6) enthielt bereits
wieder das normale Timing.

- 21:24:49 `applied` (Partitionsumschaltung vollzogen), Versorgung ~8 s später
  gezogen, ~10 s stromlos
- Ergebnis: Boot **direkt in die neue 4.30.6** mit **`reset=power-on`** —
  die Boot-Konfiguration (`ota_data`, zwei Kopien + CRC) ist atomar und
  stromausfallfest. Kein Fallback nötig, kein Brick möglich.

## Test 4 — Manipuliertes Image (Angriffssimulation)

Angriff: signiertes Original-Image kopiert, eingebettetes Versionsfeld auf
eine höhere Version gepatcht (bricht Image-Checksumme und RSA-Signatur),
als reguläres Update in den Server-Store gelegt.

- Der Server bietet es arglos an — **inklusive korrektem SHA-256**, denn er
  attestiert die (manipulierte) Datei. Merksatz: Ein servergemeldeter Hash
  schützt nicht vor einem kompromittierten Server — nur die Gerätesignatur tut das.
- 21:29:11 Gerät: `esp_image: Checksum failed` → `ota_finish failed` →
  Status `failed/finish_failed` + strukturierter Record **`OTA_REJECTED_UNSIGNED`**.
  Boot-Partition unangetastet, Gerät bleibt auf seiner Version, kein Reboot.

### Befund & Fix: Session-Limbo nach fehlgeschlagenem OTA

Der Test deckte einen echten Designfehler auf: Die Protokoll-Session wird
erst mit `ota_none` betriebsbereit (`running=true` → Reports/Heartbeats).
Nach `ota_available` + **fehlgeschlagenem** Update blieb sie im Zustand
„verhandelt, aber nicht laufend" — 150 s Telemetrie-Stille, bis der Server
die Session kappte und der Geräte-Watchdog (180 s) sie per Soft-Recovery
neu aufbaute. Mit dauerhaft schlechtem Image im Store wäre das eine endlose
Schleife aus 3-Minuten-Löchern gewesen.

**Fix (v4.31.1):** Jeder OTA-Ausgang ohne Reboot (Signatur-/Checksum-
Ablehnung, Download-Fehler, SHA-Mismatch, Link-Gate-Aufschub, Task-Start-
Fehler) überführt die Session jetzt explizit in den Normalbetrieb
(`fountain_proto_ota_failed_note()` → wie nach `ota_none`).

**Retest mit Fix:** Ablehnung 21:37:36 → **erste dp_report 21:37:37**,
danach lückenlos im 10-s-Raster. Vorher: 150 s Ausfall. Behoben.

## Nebenbefunde der Testserie

- Der **Versions-Guard in `build.sh`** hat beim ersten Testbuild scharf
  ausgelöst (inkrementeller Build bettete veraltete Version ein → erzwungener
  Clean-Rebuild) — der werkzeugseitige Schutz gegen Endlos-OTA-Schleifen
  funktioniert praktisch.
- `Device_Build_Version` (Build-Zeitstempel-Datenpunkt) erwies sich als
  wertvoll, um nach jedem Zyklus zweifelsfrei zu belegen, **welches** Binary
  tatsächlich läuft — unabhängig von der Versionsnummer.

## Endstand

Firmware **v4.31.1** (inkl. Limbo-Fix) läuft; Store enthält 4.31.1 (aktiv),
4.30.6 und 4.29.0 (Rollback-Reserven). Alle Testartefakte (manipulierte
Images, Zwischenversionen) wurden entfernt.

## Nachtrag 2026-07-11 — Protokoll-Verifikation & Anzeige-Fix

**Protokoll (Fountain v2.2) vollständig verifiziert:**

- **Golden-Auth-Vektor:** unabhängig in Python nachgerechnet — body_hash
  `df69a908…` und MAC `QsNu1LP0…` stimmen bitgenau. Kanonisierung (JCS,
  sortierte Schlüssel, Shortest-Round-Trip-Floats), 13-Feld-MAC mit
  0x1F-Trenner, 128-Bit-Trunkierung und Base64 entsprechen exakt der
  Python-Serverseite.
- **Host-Tests** (`run_host_tests.sh`): Golden-Test **und** Session-Pfad
  (hello→ota_check→ota_none→command→Replay-Abwehr) bestehen. Neuer Runner
  baut cJSON + mbedTLS ABI-konsistent aus der Toolchain — behebt einen
  irreführenden „MISMATCH", der beim Linken der Espressif-Header gegen die
  System-`libmbedcrypto` entstand (abweichendes `sha256_context`-Layout).
- **Live gegen das Gerät:** `dp_read` (signiert), `dp_write` mit Float 3.75
  (der interop-kritische HMAC-über-Float-Pfad) → `applied`, Readback bestätigt,
  persistiert; `command set_state` → `applied`. Kein einziger
  `mac_mismatch`/`auth_failed` im Serverlog.

**Anzeige-Fix (Server):** Ein veralteter `ota_status` (fehlgeschlagenes
Test-4-Image) blieb im Geräte-Shadow kleben, obwohl das Gerät längst gesund
lief. Fix: Bei `ota_check` mit Ergebnis „kein Update" (`ota_none`) wird jeder
alte OTA-Status aus dem Shadow entfernt.
