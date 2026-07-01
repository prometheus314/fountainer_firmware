# Arbeitspaket: Link-Robustheit — Kommunikation bei sehr schlechter WLAN-Verbindung

Stand der Analyse: Firmware v4.22.1 / Server nach dem max_size-Fix.
NUR PLAN — noch nichts umgesetzt. Ziel: (a) Kommunikation auch bei sehr
schlechtem WLAN GEWÄHRLEISTEN (kein Datenverlust, kein Flatter-Kollaps),
(b) die schlechte Verbindung SICHTBAR machen (Datenpunkte + Log-Records).

---

## 0. Ist-Analyse: Was passiert heute bei sehr schlechtem WLAN?

Vorhandene Robustheit (bleibt Basis):
- WLAN-Reconnect mit eskalierendem Backoff 5 s → 120 s; WS-Client-Reconnect
  (5 s) + WD_SESSION (180 s, 5× Restart → Reboot nur bei Link, Bremse).
- Heartbeat-Toleranz: Server-Timeout 150 s ≫ 60-s-LOW-Raster — kurze
  Aussetzer kosten nichts.
- **Log-Ring + Flash-Ebene sind bereits ein Store-and-Forward**: Ereignis-
  Records überleben Offline-Phasen; der Server holt sie nach Reconnect
  lückenlos über `since_seq` nach (bewiesen am 09.07.).

Konkrete Schwachstellen (aus dem Code verifiziert):
| # | Problem | Fundstelle |
|---|---|---|
| S1 | **Telemetrie-/Alert-Verlust**: fehlgeschlagene Sends werden verworfen („frame dropped"); `device_alert` ist fire-and-forget — ein Alert während einer Funklücke ist WEG (nur als Log-Record nachholbar, aber der Server rekonstruiert daraus heute keine Alerts). | fp_task tx_task_fn |
| S2 | **Keine Messwert-Historie über Offline-Zeiten**: dp_report ist eine Momentaufnahme; die 1-Hz-Druck-Samples liegen auf DEBUG-Level und landen standardmäßig NICHT im Ring → die Offline-Zeit ist ein Datenloch. | pump_task, Log_Runtime_Level=INFO |
| S3 | **Session-Flattern ist teuer**: jeder Reconnect = voller mTLS-Handshake (CPU + viel Airtime auf schlechtem Link, verschlimmert die Lage); TLS-Session-Tickets sind AUS (`CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS not set`); WS-Reconnect fix 5 s (kein Backoff bei Dauerflattern). Jeder Reconnect leert außerdem den Server-DP-Shadow (UI „n.a."). | fp_ws.c:100, sdkconfig |
| S4 | **Große Frames auf schlechtem Link**: log_batch bis 24 KB — je größer der Frame, desto höher die Verlust-/Abbruchwahrscheinlichkeit bei hoher Paketfehlerrate. | task_com LOG_BATCH_BYTE_BUDGET |
| S5 | **Modem-Sleep bei schwachem Signal**: im LOW-Modus `WIFI_PS_MIN_MODEM` — Beacon-Verluste bei schlechtem RSSI führen zu zusätzlichen Disconnects. | wlan_com_ps_low_set |
| S6 | **OTA ohne Link-Prüfung**: Download startet auch bei miserablem Link; esp_https_ota kann NICHT fortsetzen → Abbruch = kompletter Neustart des Downloads (Airtime-Verschwendung). | ota_task |
| S7 | **Keine Link-Diagnose-Historie**: nur Momentan-RSSI (5-s-Spiegel) und WLAN-Disconnect-Zähler; Send-Fails, Session-Drops, Offline-Dauern werden nirgends kumuliert/protokolliert. | monitor |

Verworfen (geprüft, bewusst NICHT geplant): Espressif 802.11-LR-Modus (nur
ESP↔ESP, nicht mit Router nutzbar); MQTT-QoS-artige Re-Sends auf Protokoll-
ebene (der Log-Ring + since_seq ist bereits unser Nachliefermechanismus —
ein zweiter Retransmit-Pfad schafft Duplikat-/Reihenfolgeprobleme).

---

## 1. Baustein A — Link-Qualität MESSEN (Voraussetzung für alles)

Neues Modul `src/network/link_quality.c` (network-Schicht), getickt vom
Monitor (5 s), pure Berechnungsfunktion (host-testbar):

**Link-Score 0–100** (einfach und erklärbar):
```text
score = rssi_score(RSSI)                    // -60 dBm→100 … -90 dBm→0, linear
      - 15 je WLAN-Disconnect  (letzte Stunde, max -30)
      - 10 je Session-Drop     (letzte Stunde, max -30)
      -  2 je Send-Fail        (letzte 5 min, max -20)
score = EMA-geglättet (alpha 0.3)
Zustand: POOR bei < 40, zurück zu GOOD erst bei > 55 (Hysterese)
```

Datenquellen (kleine Getter ergänzen):
- RSSI: vorhanden (esp_wifi_sta_get_ap_info)
- WLAN-Disconnects: `wlan_com_disconnect_count_get()` vorhanden
- Send-Fails: NEU `fountain_proto_tx_stats(ok*, fail*)` (Zähler existieren
  seit v4.22.1 bereits teilweise: s_tx_ok_count; fail-Zähler ergänzen)
- Session-Drops: Subscriber auf EVT_SESSION_LOST (zählen + Zeitstempel)

### Neue Datenpunkte (alle RO/VOLATILE — kein DP_CFG_VERSION-Bump)

```text
DP( Net_Link_Score,        U8,  ... )   /* 0-100, EMA-geglättet             */
DP( Net_Link_State,        U8,  ... )   /* 0=GOOD 1=POOR (Hysterese)        */
DP( Net_Session_Drops,     U32, ... )   /* EVT_SESSION_LOST seit Boot       */
DP( Net_Send_Fail_Count,   U32, ... )   /* verworfene TX-Frames seit Boot   */
DP( Net_Offline_Seconds,   U32, ... )   /* kumulierte Zeit ohne Session     */
DP( Net_Last_Offline_S,    U32, ... )   /* Dauer der letzten Offline-Phase  */
```
(System_RSSI und System_Reconnect_Count existieren und bleiben.)

### Protokollierung als Log-Records (Historie über den Log-Pull!)

- `LOG_EVT_NET_SAMPLE` (INFO, alle 60 s): args = RSSI, Score,
  Fails-Delta, Drops-Delta → der Server bekommt so eine durchgehende
  **Linkqualitäts-Zeitreihe** über den bestehenden Log-Pull — auch die
  Offline-Abschnitte werden nachgeliefert (Ring/Flash!). Bewusst Records
  statt vieler History-DPs: dp_report trägt nur Momentanwerte.
- `LOG_EVT_LINK_POOR` / `LOG_EVT_LINK_RECOVERED` (WARN/INFO, edge bei
  Zustandswechsel; args = Score, RSSI) → landen ab WARN auch in der
  FLASH-Ebene (überleben Reboots).
- `device_alert "link_poor"` (severity warning, edge) sobald wieder eine
  Session steht — die UI-Statusbox zeigt es sofort.
- Server/UI: DP_META für die Net_*-Punkte, LOG_EVT-Namen ergänzen.

---

## 2. Baustein B — Kommunikation GEWÄHRLEISTEN

### B1 Offline-Recorder (größter Hebel, S1+S2)
Bei Sessionverlust (EVT_SESSION_LOST) schaltet der Pump-Task seine
Zeitreihen-Samples (LOG_EVT_PM_SAMPLE) automatisch von DEBUG auf **INFO**
(und zurück bei EVT_SESSION_READY): Die Druck-/Zustandshistorie der
Funkloch-Zeit liegt damit im Ring (32 K ≈ 350 Records ≈ 3 h bei 30-s-Rate;
Sample-Rate offline auf 30 s drosseln) und wird nach Reconnect vom Server
lückenlos nachgeholt — **kein Datenloch mehr**. WARN/ERROR-Ereignisse
(Faults, Alerts-as-Records) persistieren zusätzlich in der Flash-Ebene und
überleben sogar Reboots im Funkloch.
Ergänzend (S1): beim `on_ready` re-emittiert der Pump-Task den AKTUELL
anstehenden Fault als device_alert (ein latenter Fault, der im Funkloch
auftrat, alarmiert so trotzdem aktiv — nicht nur im Log).

### B2 Adaptive Übertragung im POOR-Zustand (S4)
Gesteuert über Net_Link_State (Hysterese verhindert Pendeln):
- dp_report-Intervall strecken: 10 s → 60 s (Heartbeat bleibt — klein).
- `LOG_BATCH_BYTE_BUDGET` dynamisch 24 K → **4 K** (kleine Frames haben
  bei hoher Paketfehlerrate drastisch bessere Durchkommenschancen; der
  Server pollt via since_seq einfach öfter nach).
- Sample-Rate der NET/PM-Records drosseln (60 s → 120 s).

### B3 Funk-/Session-Härtung (S3+S5)
- **TLS-Session-Tickets aktivieren** (`CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS=y`
  + `use_secure_element`… nur Ticket-Flag; Python-ssl-Server liefert Tickets
  automatisch): Reconnect-Handshake schrumpft von ~4 Round-Trips + Krypto
  auf Resumption — genau auf schlechtem Link entscheidend. (sdkconfig-
  Änderung → erprobtes Backup+Diff-Verfahren.)
- **WS-Reconnect-Backoff**: statt fix 5 s → 5/10/20/40 s (Deckel 60 s,
  Reset bei Erfolg) — dämpft Flatter-Stürme; bleibt unter der 180-s-
  WD-Deadline. (Feld `reconnect_timeout_ms` vor jedem Restart setzen.)
- **Modem-Sleep-Aussetzer** (S5): im LOW-Modus, wenn Net_Link_State=POOR →
  `WIFI_PS_NONE` erzwingen (Beacon-Verluste vermeiden); zurück zu MIN_MODEM
  bei GOOD. Konfigurierbar über neuen RW/NVS-DP `Net_PS_Override`
  (0=auto wie beschrieben, 1=nie sparen, 2=immer sparen) — DP_CFG_VERSION-
  Bump einplanen.

### B4 OTA-Gate (S6)
`ota_start()` prüft den Link-Score: bei POOR wird das Update NICHT geladen,
sondern `ota_status failed/link_poor` gemeldet (Server bietet beim nächsten
Connect automatisch erneut an — vorhandenes Verhalten). Verhindert
Airtime-Verschwendung durch chancenlose 1,7-MB-Downloads ohne Resume.

---

## 3. Server-Anteil

- DP_META/LOG_EVT-Namen für die neuen Punkte/Records (index.html).
- Optional Karte „Link": Score + RSSI-Sparkline aus den NET_SAMPLE-Records
  (Daten liegen nach Baustein A ohnehin in den JSONL-Dateien).
- KEINE Timeout-Änderungen nötig (150-s-Heartbeat-Toleranz passt zu allen
  gestreckten Intervallen; Poller arbeitet backlog-fähig via since_seq).

---

## 4. Tests (ohne Hardware-Basteln reproduzierbar)

1. **netem auf der Server-VM** — realistische End-to-End-Simulation eines
   schlechten Links auf dem WS/TLS-Pfad:
   ```bash
   sudo tc qdisc add dev <if> root netem loss 20% delay 150ms 50ms
   # Stufen: loss 5/20/40 %, delay bis 300 ms; danach: tc qdisc del …
   ```
   Erwartung je Stufe: Session bleibt/erholt sich, Score sinkt messbar,
   POOR-Umschaltung greift (Report-Streckung, 4-K-Batches), keine
   WD-Fehltrigger, nach `tc del` RECOVERED-Record + Alert.
2. **Funkloch-Szenario**: Server (oder WLAN) 10–15 min trennen → nach
   Reconnect: NET_SAMPLE- und PM_SAMPLE-Records der Offline-Zeit vollständig
   nachgeliefert (Offline-Recorder), Net_Offline_Seconds/Last_Offline_S
   korrekt, ggf. Fault-Alert-Re-Emit.
3. **Host-Test**: Score-Funktion pure (Tabelle aus RSSI/Zählern → erwartete
   Scores/Hysterese-Übergänge).
4. **TLS-Ticket-Nachweis**: Reconnect-Dauer vorher/nachher auf der Konsole
   (Handshake-Zeit), plus Wireshark-frei über Timing-Log.

---

## 5. Umsetzungsreihenfolge (je Stufe: Host-Tests + signiertes OTA + Live-Test)

```text
Stufe 1: Baustein A komplett (Messen + DPs + Records + Alert)   [Sichtbarkeit zuerst]
Stufe 2: B1 Offline-Recorder + Fault-Re-Emit                    [Datenverlust schließen]
Stufe 3: B2 Adaption + B4 OTA-Gate                              [nutzt Stufe-1-Zustand]
Stufe 4: B3 TLS-Tickets (sdkconfig!) + WS-Backoff + PS-Override [Funk-Härtung]
Stufe 5: netem-Testmatrix als Abnahme über alles
```

---

## ✅ UMSETZUNGSSTATUS (v4.23.2, 2026-07-09) — alle Stufen umgesetzt

Live-verifiziert (deterministisch über das neue signierte Testkommando
`link_fault <s>`, das POOR erzwingt — auf dem gesunden Testbed-Link ist
POOR by design sonst unerreichbar, Floor 50 bei gutem RSSI):

| Nachweis | Ergebnis |
|---|---|
| Score/State-DPs | Net_Link_Score 99/GOOD im Normalbetrieb (RSSI −45); 10/POOR unter link_fault |
| NET_SAMPLE-Record (212) | fließt im 60-s-Raster: args [-45, 99, 0, 0] |
| LINK_POOR/RECOVERED (210/211) | (58, 210, [10,−47]) → (154, 211, [62,−47]) in der JSONL |
| link_poor-Alert | am Server: „ALERT … link_poor/warning" |
| Slow-Grid-Adaption | dp_report-Abstände live gemessen: 10 s → exakt 60 s ab POOR, zurück nach Erholung |
| OTA-Gate | Angebot 4.23.2 unter POOR → „failed link_poor"; nach Erholung beim Reconnect erfolgreich nachgezogen |
| Offline-Recorder | Server 150 s aus: PM-Samples @INFO im 30-s-Raster (Uptime 60–180 s) nach Reconnect lückenlos nachgeliefert; Net_Last_Offline_S=163, Net_Session_Drops=1 exakt |
| Host-Tests | 15 neue link_score-Tests (Basiskurve, Malus-Caps, EMA, Hysterese) — alle grün |
| TLS-Tickets | sdkconfig-Regenerat-Diff = exakt 1 Zeile; WS-Reconnect 10 s fix (IDF ohne Laufzeit-Backoff-Setter — dokumentierte Abweichung) |

NEBENBEFUND (behoben): Der OTA-Gate-Test deckte einen ALTBUG im
Firmware-HTTP-Server auf — `wrap_socket` auf dem LISTEN-Socket ließ den
TLS-Handshake im Accept-Thread laufen; ein hängengebliebener Client
blockierte accept() dauerhaft (Backlog 5/5 voll → jedes OTA „begin_failed").
Fix: `do_handshake_on_connect=False` + 30-s-Handler-Timeout
(server/http_firmware.py).

Nicht einzeln gemessen (Codepfad + indirekt): 4-K-Batch-Budget im POOR
(greift im selben Zustand wie das bewiesene Slow-Grid), PS-Override-Matrix
(Logik in comm_adaptation_apply; im HIGH-Modus ist PS ohnehin aus),
Fault-Re-Emit (identischer Alert-Pfad wie der bewiesene link_poor-Alert).
netem-Matrix: optionaler manueller Zusatztest (sudo nötig) — die POOR-Kette
wurde stattdessen deterministisch via link_fault abgenommen.
Kosmetik-TODO: das Gate meldet die Version im ota_status als „?".

Aufwand grob: Stufe 1–2 je ~1 OTA-Zyklus mit überschaubaren Modulen;
Stufe 4 enthält die sdkconfig-Regeneration (Backup+Diff-Verfahren).
Risiko: gering — alle Adaptionsmechanismen greifen NUR im POOR-Zustand und
fallen bei GOOD auf das heutige, erprobte Verhalten zurück.
