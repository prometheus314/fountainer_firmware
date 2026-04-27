# Datenpunktsystem v2 — projektoptimierte Fassung für fountainer_firmware

> Überarbeitung der generischen v2-Definition nach Prüfung gegen den realen
> Stand (Firmware v4.24.0, 78 Datenpunkte, DP_CFG_VERSION 7; Ist-Analyse in
> fountainer_firmware/datapoints_upgrade.md). Kernbefund: **Etwa die Hälfte
> der Zielarchitektur EXISTIERT bereits** (Object Directory, RAM-Image-Union,
> Flash-Deskriptoren, All-or-Nothing-Batch, zentrale Constraints, System-
> Publisher, eventbasierte Netzwerkwerte). Der ursprüngliche Plan würde für
> ein Ein-Geräte-Projekt mit 78 Punkten einen monatelangen API-Big-Bang
> auslösen, um überwiegend Probleme zu lösen, die dieses Projekt nicht hat.
> Diese Fassung behält die drei Ideen mit echtem Nutzen und verwirft den
> Rest mit Begründung.

---

## 0. Prüfergebnis in einer Tabelle

| v2-Baustein | Ist-Stand im Projekt | Urteil |
|---|---|---|
| Object Directory: Union-RAM-Image, `offsetof`-Offsets, const-Deskriptoren im Flash, „Größe wohnt im Typ" | **identisch vorhanden** (dp_store_t/dp_image_t/g_dp[]) | ✔ erledigt |
| Batch-Schreiben all-or-nothing auf Snapshot + zentrale Cross-Feld-Constraints | **vorhanden** (dp_write_batch + dp_constraints_ok, inkl. pbPersisted-Feedback) | ✔ erledigt |
| System-Publisher (Uptime/Heap/Temp/RSSI zyklisch; WLAN/IP eventbasiert über die WIFI/IP-Events) | **vorhanden**: main_monitor_cycle (5 s) + wlan_com-Eventhandler spiegeln GOT_IP/Disconnect direkt | ✔ erledigt |
| Name-basierte Protokollanbindung mit Lookup → Deskriptor | **vorhanden** (dp_find, dp_read_into/dp_write_batch) | ✔ erledigt |
| Single Source of Truth ohne Doppelpflege | **vorhanden** — als X-Macro (dp_list.def) statt JSON; der Compiler selbst ist der Typ-/Symbolvalidator | ✔ erledigt (Form abweichend, s. §2) |
| **Harte Build-Validierung** (Kontiguität, Eindeutigkeit, Regelklassen) | FEHLT — die NVS-Kontiguitätsregel und der Version-Bump sind reine Kommentar-Konvention (reale Fehlerklasse!) | ➜ **übernehmen, als Lint statt Generator** (§2) |
| **Persistenz je Datenpunkt statt Layout-Blob** | FEHLT — heute verwirft JEDER Layoutwechsel die gesamte Konfiguration (No-Migration-Reseed; allein diese Woche 3 Bumps, kalibrierte Werte gehen verloren) | ➜ **übernehmen** — wertvollster Punkt des Plans (§3) |
| Meta-Export für Server/UI | FEHLT — DP_META/WRITABLE in index.html werden von Hand gepflegt (Drift-Gefahr, mehrfach passiert) | ➜ **übernehmen** (§4) |
| `self_clear`-Kommando-Flag | Muster existiert handgeschrieben (Fon_Fault_Ack-Polling setzt auf 0 zurück; Network_Save/Log_Command per Interception) | ➜ **optional übernehmen** (§5) |
| Stabile 16-Bit-IDs im Protokoll, Gruppenbereiche 1000er/10000er | Protokoll (Fountain v2.2) ist NAME-basiert; Server+UI komplett darauf gebaut; 78 Punkte, 1 Gerät | ✘ verwerfen — IDs NUR als NVS-Schlüssel (§3), nicht auf dem Wire |
| Writer-Masken + dp_set_*_ex-Rechteprüfung zur Laufzeit | Schreibschutz ist ARCHITEKTONISCH gelöst: Protokoll-Writes laufen ausnahmslos durch dp_write_batch (lehnt RO ab), interne Writes folgen dem dokumentierten Single-Writer-Prinzip via DP_REF (1 Instruktion, host-getestet) | ✘ verwerfen (§6) |
| Öffentliche dp_get_*/dp_set_*-API als einziger Zugriffsweg | Kollidiert mit dem bewussten DP_REF-Fastpath (Pump-Task spiegelt ~20 Werte alle 200 ms) | ✘ verwerfen (§6) |
| dp_value_t-Union, Statuscode-Enum, I64, binäre Suche | Ohne neue API kein Bedarf; I64 ungenutzt; 78 Punkte → lineare Suche belegt ausreichend | ✘ verwerfen |
| 7-Phasen-Migration inkl. „DP_REF-Zugriffe entfernen" | Big-Bang-Risiko ohne Problemdruck | ✘ ersetzt durch 3 Stufen (§7) |

---

## 1. Leitentscheidung: Evolution statt Neubau

Das bestehende System ist kein „nicht optimales Altsystem" mehr — es setzt die
Kernideen der v2-Zielarchitektur bereits um und ist durch 49 Host-Tests,
Live-Betrieb und die Analyse in datapoints_upgrade.md abgesichert. Die
X-Macro-Quelle bleibt die Single Source of Truth: Sie erzeugt Enum, Image,
Deskriptoren und Defaults ohne Generator-Toolchain, und der C-Compiler
validiert Symbole/Typen gratis. Ein JSON+Generator-Neubau würde diese
Compile-Zeit-Garantien gegen selbstgebaute ersetzen.

Was der Compiler NICHT prüfen kann, übernimmt ein schlankes Lint-Skript (§2).

---

## 2. Stufe 1 — Build-Lint über dp_list.def (die harte Validierung des Plans, ohne Generator)

Neues Pre-Script `tools/lint_datapoints.py`, eingehängt wie
`ensure_network_json.py` in platformio.ini (`extra_scripts = pre:`), bricht
den Build bei Regelverletzung ab. Geprüft wird genau die Fehlerklasse, die
heute nur als Kommentar existiert:

```text
L1  Namen eindeutig; nur [A-Za-z0-9_]; Länge sinnvoll begrenzt
L2  NVS-Punkte bilden EINEN zusammenhängenden Block (kein VOLATILE/STATIC
    dazwischen) — heute die gefährlichste stille Falle
L3  Kommandopunkte (RW+VOLATILE) stehen NACH dem NVS-Block
L4  min <= max (wo nicht NAN); default innerhalb min/max (NVS-Punkte);
    deadband >= 0 und nur bei numerischen Typen
L5  Klassenregeln des Plans, abgebildet auf unsere Spalten:
      RO  + NVS      -> nur Backup_* erlaubt (System-Schreiber)
      RW  + VOLATILE -> Kommandopunkt (muss L3 erfüllen)
      STATIC         -> niemals RW
L6  DP_CFG_VERSION-Wächter: SHA des NVS-BlockLayouts (Namen+Typen in
    Reihenfolge) wird gegen eine eingecheckte Datei
    (src/components/datapoints/nvs_layout.hash) verglichen; Layout
    geändert ohne Hash-Update UND Version-Bump -> Build-FEHLER.
    (Erschlägt „Bump vergessen" — inkl. des Falls gleicher Blob-Größe,
    den der Runtime-Größencheck NICHT fängt.)
```

Aufwand: ~150 Zeilen Python, kein Firmware-Code, sofortiger Schutz.
(Nach Stufe 2 entfällt L6 ersatzlos, weil das Blob-Layout verschwindet.)

---

## 3. Stufe 2 — Persistenz je Datenpunkt (löst den Reseed-Schmerz)

**Problem heute:** Ein einziges neues Konfigfeld ⇒ Version-Bump ⇒ die
GESAMTE Konfiguration fällt auf Defaults zurück (WLAN-Provisionierung rettet
network.json, aber Kalibrier-/Grenzwerte sind weg). Das ist der einzige
strukturelle Schwachpunkt des Bestands — und exakt die Empfehlung §8.2/8.3
des Plans.

**Anpassung an unser Projekt:** NVS-Keys sind auf 15 Zeichen begrenzt —
unsere Namen (z. B. `Fon_Dry_Run_Detect_Time`) passen nicht. Deshalb bekommt
dp_list.def eine **ID-Spalte NUR für NVS-Punkte** (u16, stabil, niemals
wiederverwendet — die einzige Stelle, an der die Plan-IDs wirklich Nutzen
stiften):

```c
/*  name              type acc per   id    default min  max   deadband */
DP( Fon_Min_Pressure, F32, RW, NVS,  101,  2.0f,   0.0f,10.0f, 0 )
...                                  ^^^ neu; VOLATILE/STATIC: 0
```

- NVS-Key = `"d101"` (4–6 Zeichen, immer gültig); Namespace bleibt "dp".
- Laden beim Boot: je NVS-Deskriptor den Key lesen; fehlt er → Default;
  Typgröße passt nicht oder Wert verletzt min/max → Default (Plan §8.3).
  Unbekannte Keys werden ignoriert (entfernte Punkte).
- Schreiben: dp_config_save persistiert nur GEÄNDERTE Punkte (memcmp gegen
  einen NVS-Schattenstand oder dirty-Set aus dp_write_batch) — weniger
  Flash-Wear als der heutige Ganz-Blob ohnehin.
- **Einmalige Migration:** Beim ersten Boot der neuen Fassung wird der alte
  Blob (falls ver==7 und Größe passt) noch geladen und sofort key-basiert
  zurückgeschrieben; danach Blob+"ver"-Key löschen. Ab dann: **Schema-
  Änderungen ohne jeden Konfigurationsverlust**, DP_CFG_VERSION und die
  Kontiguitätsregel (L2/L3/L6) entfallen ersatzlos — auch die Position der
  Punkte in dp_list.def wird frei.
- Lint prüft dann stattdessen: IDs eindeutig, 1..65534, nie wiederverwendet
  (gelöschte IDs wandern in eine `retired_ids`-Liste im Lint-Skript).

Aufwand: ~120 Zeilen in datapoints.c (load/save umbauen), eine .def-Spalte,
Host-relevante Logik bleibt unberührt (pump_manager/link_score sind pure).
Ausrollen per OTA; die Migration ist rückwärts sicher (Fehlschlag ⇒ Defaults
⇒ network.json-Seed — der heutige Zustand, nie schlechter).

---

## 4. Stufe 3 — Meta-Export für Server/UI (gegen den Hand-Pflege-Drift)

Der Plan generiert `datapoints_meta.json` aus JSON; wir generieren es aus
der .def. Dafür wird die .def um zwei OPTIONALE Kommentar-Annotationen je
Zeile erweitert (bleibt reines C, das X-Macro ignoriert Kommentare):

```c
DP( Fon_Current_Pressure, F32, RO, VOLATILE, 0, 0, NAN, NAN, 0.05f ) /*@ unit=bar dec=2 */
DP( Fon_Demand_State,     ENUM,RO, VOLATILE, 0, 0, NAN, NAN, 0 )     /*@ map=demand */
```

`tools/lint_datapoints.py` (dasselbe Skript) exportiert daraus
`fountainer_server/server/datapoints_meta.json`: name, type, access,
persist, unit/dec/map-Hint, writable (= access RW). index.html lädt die
Datei statt der handgepflegten `DP_META`/`WRITABLE`-Konstanten (die Map-
Wertelisten wie demand/fault bleiben als benannte Tabellen im JS).
Damit können UI und Firmware nicht mehr auseinanderlaufen — die Klasse
Fehler „neuer DP ohne Einheit/writable-Eintrag" verschwindet.

---

## 5. Optional — `self_clear` als Deskriptor-Flag

Das Plan-Detail mit gutem Preis-Leistungs-Verhältnis: Kommandopunkte tragen
heute ihr „liest immer 0"-Verhalten als handgeschriebenes Muster (Pump-Task
setzt Fon_Fault_Ack/… selbst zurück; Network_Save/Log_Command via
Interception). Ein `SELFCLEAR`-Flag (neue Spalte oder @-Annotation) lässt
dp_write_batch den Punkt nach dem Commit-Publish automatisch nullen — die
Konsumenten lesen dann eine gelatchte Kopie über den bestehenden
EVT_DP_WRITTEN-Pfad oder ihr Polling wie bisher, ohne eigenen Reset-Code.
Nur umsetzen, wenn weitere Kommandopunkte dazukommen; für die vorhandenen
vier lohnt der Umbau allein nicht.

---

## 6. Bewusst VERWORFEN (mit Begründung am Ist-Stand)

1. **IDs auf dem Wire / Gruppenbereiche / dp_find_by_id als Primärweg**:
   Das Fountain-v2.2-Protokoll, der Server-Shadow, die UI-Volltabelle, die
   config_names-Liste und die Log-Auswertung sind namensbasiert und live
   bewährt. Ein ID-Parallelweg verdoppelt Testfläche ohne messbaren Gewinn
   (Frames sind seit dem 64-K-max_size-Fix kein Engpass; die Log-RECORDS
   nutzen längst numerische event_ids, wo Kompaktheit zählt).
2. **Writer-Masken + verpflichtende dp_set_*_ex-API**: Löst ein Problem
   („interner Code schreibt fremde Punkte"), das per Architektur verhindert
   ist: Es gibt GENAU EINEN Protokoll-Schreibpfad (dp_write_batch, prüft
   access/min/max/constraints — Plan-§7.4-Checks 1–8 sind dort bereits
   implementiert, bis auf die Writer-Stufe), und intern gilt das
   dokumentierte Single-Writer-Prinzip (Zugriffs-Landkarte in
   datapoints_upgrade.md §4.7). Der Umbau würde ~10 Module, den 200-ms-
   Regelkreis und 49 Host-Tests anfassen — für eine Fehlerklasse, die in
   der gesamten Projekthistorie nie aufgetreten ist. Der DP_REF-Fastpath
   bleibt die offizielle interne Schnittstelle (Plan-§23-Empfehlung wird
   hiermit bewusst überstimmt und dokumentiert).
3. **I64, dp_value_t-Union, Statuscode-Enum, binäre Suche**: kein Bedarf
   bei 78 Punkten/aktueller API; „WO"-Access existiert im Typsystem und
   bleibt ungenutzt (bekannter Befund) — wird NICHT ausgebaut, sondern bei
   Gelegenheit entfernt.
4. **JSON-Quelldatei + Codegenerator**: X-Macro bleibt (Begründung §1). Das
   Lint-Skript übernimmt die Generator-VALIDIERUNG, der Compiler die
   Generator-ERZEUGUNG.

---

## 7. Einordnung in die Event-Architektur (Prüfauftrag „bezüglich Events")

Der v2-Plan kennt kein Event-System; das Projekt hat eines (EventManager,
Arbeitspaket 1) mit einer bewussten Abgrenzung, die auch für Datenpunkte
gilt und hier festgeschrieben wird:

```text
Datenpunkt-Abbild  = ZUSTAND   (aktuelle Werte; Verteilung: DP_REF,
                                dp_report, data_store-Observer)
Events             = MELDUNGEN (etwas ist PASSIERT; nie Wertetransport,
                                nie Kommandos)
```

Konkrete Berührungspunkte, alle bereits umgesetzt:
- `EVT_DP_WRITTEN` wird nach jedem erfolgreichen Protokoll-Batch publiziert
  (Anzahl als Payload) → Logging-Bridge erzeugt den DEBUG-Record; Module,
  die auf Konfig-Änderungen reagieren wollen, abonnieren DAS statt zu
  pollen (der Pump-Task liest seine Konfig bewusst weiter 1×/s — billig
  und deterministisch; nicht umbauen).
- Die „eventbasierten Systemdaten" aus Plan-§15.5 sind exakt die
  bestehenden wlan_com-Handler (GOT_IP → Network_*-Spiegel unter dp_lock).
- Kommandopunkte lösen ihre WIRKUNG über Interception (Network_Save/
  Log_Command in task_com) bzw. Owner-Polling (Fon_Fault_Ack) aus — NICHT
  über Events; die Events melden das Ergebnis (EVT_NETWORK_CONFIG_SAVED/
  RESTORED, EVT_PUMP_FAULT_CLEARED).
- Offene, sinnvolle Ergänzung aus dem Plan-§24: `dp_report_changes()` ist
  implementiert, aber ohne Aufrufer. Aktivierung im fp_task zwischen den
  periodischen Full-Reports würde BOOL/ENUM-Zustandswechsel (Pumpe an/aus,
  Fault, Demand) SOFORT melden statt bis zu 60 s verzögert im Slow-Grid —
  die deadband-Spalte bekäme damit erstmals Wirkung. Kandidat für Stufe 1½,
  ein ~20-Zeilen-Eingriff (fill_snapshot-Pfad + fp_task-Raster).

---

## 8. Umsetzungsreihenfolge (ersetzt Plan-§19/§26)

```text
Stufe 1   Lint-Skript (L1–L6) + CI im Build            [kein Firmware-Risiko]
Stufe 1½  dp_report_changes im fp_task aktivieren      [sofortige Statuswechsel]
Stufe 2   ID-Spalte + Key-basierte NVS-Persistenz
          mit Blob-Einmalmigration                      [beendet den Reseed-Schmerz]
Stufe 3   Meta-Export -> Server/UI liest generierte
          datapoints_meta.json                          [beendet den UI-Drift]
Optional  self_clear-Flag, WO-Access entfernen
Je Stufe: Host-Tests + signiertes WLAN-OTA + Live-Verifikation (etabliert).
```

Nicht enthalten und nicht geplant: API-Umbau der Module, Wire-IDs,
Writer-Masken, JSON-Generator — siehe §6.
