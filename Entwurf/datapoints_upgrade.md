# Datenpunkte: Anlage, Speicherung, Zugriff und Erweiterung (Upgrade-Leitfaden)

Analysestand: Firmware v4.23.2 (DP_CFG_VERSION 7, 76 Datenpunkte).
Quellen: `src/components/datapoints/{dp_list.def, datapoints.h, datapoints.c}`
sowie alle Aufrufstellen im Projekt (verifiziert per Volltextsuche).

---

## 1. Grundidee in einem Satz

Alle Mess-, Status- und Konfigurationswerte des Geräts sind **benannte,
typisierte Datenpunkte** in EINEM zusammenhängenden RAM-Abbild
(„Prozessabbild" wie bei einer SPS / ein kleines Block-Device), beschrieben
durch EINE Quelle der Wahrheit (`dp_list.def`), aus der der Compiler alles
Weitere generiert — es gibt **keinerlei per-Datenpunkt-Code** im Lese-/
Schreibpfad.

```text
dp_list.def (1 Zeile je Punkt)
     │  X-Macro, 4-fach inkludiert
     ├──> dp_id_t          Enum  DP_ID_<Name> … DP_COUNT        (Header)
     ├──> dp_image_t       Struct: ein Feld je Punkt (<Name>_img)(Header)
     ├──> g_dp[DP_COUNT]   const Deskriptortabelle im FLASH      (C-Datei)
     └──> dp_set_defaults  Zuweisungen NUR für NVS-Punkte        (C-Datei)
```

---

## 2. Wie ein Datenpunkt ANGELEGT wird (der X-Macro-Mechanismus)

### 2.1 Die eine Zeile

```c
/*  name               type acc persist default min   max     deadband */
DP( Fon_Min_Pressure,  F32, RW, NVS,    2.0f,   0.0f, 10.0f,  0 )
```

`dp_list.def` hat absichtlich **keinen Include-Guard**: Die Datei wird
mehrfach inkludiert, jedes Mal mit einer anderen Definition des `DP(...)`-
Makros. Aus der Beispielzeile entsteht:

| Wo | Generat |
|---|---|
| `datapoints.h` (Enum) | `DP_ID_Fon_Min_Pressure` (Position in `g_dp[]`) |
| `datapoints.h` (Image) | `float Fon_Min_Pressure_img;` als Feld in `dp_image_t` — der **Offset ergibt sich automatisch** aus der Struct-Anordnung |
| `datapoints.c` (Deskriptor) | `{ .name="Fon_Min_Pressure", .type=DP_F32, .access=DP_RW, .persist=DP_NVS, .off=offsetof(dp_image_t, Fon_Min_Pressure_img), .min=0.0f, .max=10.0f, .deadband=0 }` |
| `datapoints.c` (Defaults) | `DP_REF(Fon_Min_Pressure) = 2.0f;` in `dp_set_defaults()` — **nur weil persist=NVS**; für VOLATILE/STATIC expandiert die Zeile zu nichts |

Die Feldtypen kommen aus der `DP_FIELD_<TYPE>`-Makrofamilie; `STR` erzeugt
`char name[DP_STR_MAX]` (64 Bytes — SSID/Passwörter passen).

### 2.2 Das Speicherbild („Block-Device")

```c
typedef union {
    dp_image_t img;                    /* typisierte Sicht                */
    uint8_t    raw[sizeof(dp_image_t)];/* Byte-Sicht (für generischen Code)*/
} dp_store_t;
dp_store_t g_dp_store;                 /* DIE eine RAM-Instanz            */
#define DP_BASE    (g_dp_store.raw)
#define DP_REF(nm) (g_dp_store.img.nm##_img)
```

- **Nur das Wertebild liegt im RAM** (~1,3 KB bei 76 Punkten, dominiert von
  den 15 × 64-Byte-Strings); die Deskriptortabelle `g_dp[]` ist `const` und
  liegt im **Flash**.
- Offsets über `offsetof()` sind **alignment-sicher** — der Compiler ordnet
  die Felder mit natürlichem Alignment an; niemand rechnet Offsets von Hand.
- Die **Größe „wohnt im Typ"**: `dp_type_size[]` (BOOL/U8/ENUM/I8=1,
  U16/I16=2, U32/I32/F32=4, U64=8, STR=64). Deskriptor + Typtabelle genügen,
  um jeden Slot generisch zu bewegen: `DP_SLOT(d) = DP_BASE + d->off`,
  `DP_SIZE(d) = dp_type_size[d->type]`.

### 2.3 Die drei Persistenzklassen

| persist | Bedeutung | Beispiele |
|---|---|---|
| `VOLATILE` | Mess-/Statuswert; lebt nur im RAM; erscheint im **periodischen dp_report** | Drücke, Zustände, Zähler, Score |
| `NVS` | Konfiguration; wird als **ein zusammenhängender Blob** in NVS persistiert; erscheint NICHT im periodischen Report (nur per benanntem dp_read) | `Fon_*`-Grenzen, `Network_*`, `Log_*`, `Net_PS_Override` |
| `STATIC` | einmalig bei `dp_init` aus der Identity gesetzt | Seriennummer, HW/SW-Version |

**Kritische Layout-Regel:** Alle NVS-Punkte müssen in `dp_list.def`
**gruppiert (zusammenhängend)** stehen. `dp_compute_cfg_region()` ermittelt
beim Init nur `[min(off) … max(off+size))` über alle NVS-Deskriptoren —
läge ein VOLATILE-Punkt dazwischen, würde er mit ins NVS-Blob geschrieben
und beim Load überschrieben. Deshalb stehen z. B. `Network_Save` und die
`Log_*`-Statuspunkte ausdrücklich **nach** dem NVS-Block (Kommentar
„after the NVS region!" in der .def).

---

## 3. Lebenszyklus beim Boot (`dp_init`)

```text
1. Mutex anlegen; nvs_flash_init (heilt NO_FREE_PAGES/NEW_VERSION per Erase)
2. memset(g_dp_store, 0)                 -> alles 0 / Leerstrings
3. dp_compute_cfg_region()               -> [s_cfg_off, +s_cfg_size)
4. dp_set_defaults()                     -> Compile-Zeit-Defaults der NVS-Punkte
5. dp_config_load()                      -> NVS-Blob NUR übernehmen, wenn
      Schlüssel "ver" == DP_CFG_VERSION  UND  Blob-Länge == s_cfg_size
      sonst: Warnung, Defaults bleiben   (Erstboot / Schema-Wechsel)
6. Identity setzen (Serial als U64, HW/SW-Version als STR)
7. s_last = Abbild                       -> Baseline für On-Change-Reports
```

**Upgrade-Verhalten (wichtig!):** Ein Firmware-Update, das `DP_CFG_VERSION`
erhöht (oder auch nur die Blob-GRÖSSE ändert), verwirft die gespeicherte
Konfiguration bewusst komplett — es gibt **keine Feld-Migration**. Danach
greifen die Compile-Defaults; im Projekt zieht anschließend
`network_config_defaults_apply()` (main, außerhalb der Komponente) die
WLAN-/Server-Provisionierung aus der eingebetteten `network.json` nach.
Praxis-Konsequenz: Nach jedem Version-Bump sind individuell verstellte
Werte (z. B. kalibrierte `Fon_Flow_K_*`) wieder auf Default — vor solchen
Updates ggf. per `dp_read` sichern und danach per `dp_write` zurückspielen.

---

## 4. Wie der ZUGRIFF erfolgt — die vier Wege

### 4.1 Typisiert: `DP_REF(<Name>)` — der App-Weg

```c
DP_REF(Fon_Current_Pressure) = flBar;      /* schreiben  */
float p = DP_REF(Fon_Pressure_Filtered);   /* lesen      */
```
Expandiert zu einem direkten Struct-Feldzugriff (`g_dp_store.img.X_img`) —
**eine Instruktion**, kein Lookup, keine Funktion. Compile-Fehler bei
Tippfehlern im Namen (im Gegensatz zum String-Lookup).

**Atomaritätsregeln (das Threading-Fundament):**
- Ein natürlich ausgerichteter Skalar **≤ 4 Bytes** ist auf dem ESP32
  (Xtensa, 32-bit) atomar lesbar/schreibbar → Messwert-Updates durch ihren
  EINEN Besitzer brauchen **kein Lock** (Single-Writer-Prinzip: z. B.
  schreibt nur der Monitor `System_Uptime`, nur der Pump-Task `Fon_*`-Werte).
- **Nicht lock-frei sicher**: `U64` (8 Bytes, torn read möglich — betrifft
  nur die Seriennummer, die nach Init konstant ist), `STR` (memcpy über
  64 Bytes) und jede **Mehr-Feld-Konsistenz** oder **Read-Modify-Write**
  auf fremden Punkten.

### 4.2 Grob-Lock: `dp_lock(ticks)` / `dp_unlock()`

Ein einzelner rekursionsfreier FreeRTOS-Mutex über das GANZE Abbild.
Nutzungsmuster im Projekt (verifiziert):
- `pump_task.c mirror_dps()`: ~18 zusammengehörige Fon_/Log-Spiegel in
  einem Block (der Server soll ein konsistentes Set sehen).
- `wlan_com.c` GOT_IP: die drei `Network_IP/Subnet/Gateway`-Strings
  (STR ⇒ Lockpflicht) in einem Zug.
- `link_quality.c`, `network_config.c` analog.
Die High-Level-API (4.4) nimmt den Mutex intern — App-Code braucht ihn nur
für eigene Multi-Feld-Transaktionen. Konvention: **kurz halten**, kein
Logging/IO unter dem Lock (logging() liest selbst den data_store).

### 4.3 Generisch: Deskriptor + `DP_GET`/`DP_SET`

```c
const dp_desc_t *d = dp_find("Fon_Min_Pressure");   /* linearer Namens-Lookup */
float v; DP_GET(&v, d);                              /* memcpy(size aus Typ)   */
```
`dp_raw_get/set` sind size-geswitchte memcpys (1/2/4/8/N) — für jede
Ausrichtung korrekt, für die üblichen Größen eine einzelne Load/Store-
Instruktion. Dieser Weg trägt die gesamte Protokollschicht: **einen neuen
Datenpunkt anzulegen berührt den Lese-/Schreibpfad nie.**

### 4.4 High-Level-JSON-API (Protokoll-Mapping)

Alle vier Funktionen ziehen zuerst unter dem Mutex einen **kompletten
Snapshot** (`memcpy` des Abbilds auf den Stack) und arbeiten dann lockfrei
auf der Kopie — Konsistenz ohne lange Sperrzeiten:

| Funktion | Protokoll | Verhalten |
|---|---|---|
| `dp_read_into(names, out, unknown)` | `dp_read` → `dp_report` | leeres/fehlendes `names` = **Voll-Snapshot ALLER Punkte** (auch NVS/STATIC!); benannte Liste = genau diese; Unbekannte optional nach `unknown_out` |
| `dp_write_batch(dp, errors, &persisted)` | `dp_write` → `dp_write_result` | siehe 4.5 — atomar, all-or-nothing |
| `dp_report_full(out)` | periodischer `dp_report` | **nur VOLATILE**-Punkte (Mess/Status); setzt zugleich die On-Change-Baseline `s_last` neu |
| `dp_report_changes(out)` | On-Change-Report | nur VOLATILE, die „meldefähig" sind: diskret (BOOL/ENUM) immer bei Änderung, F32 nur wenn `|neu−alt| ≥ deadband`; Baseline wird je gemeldetem Punkt nachgezogen. **Randbefund: derzeit von keiner Stelle aufgerufen** — der Report-Pfad nutzt ausschließlich `dp_report_full` im `Fon_Report_Interval`-Raster (10 s / 60 s im Slow-Grid). Die `deadband`-Spalte ist damit aktuell wirkungslos (vorbereitete Infrastruktur). |
| `dp_refresh()` | vor jedem Report | frischt berechnete Werte auf — heute nur noch `System_Memory_Free` (die übrigen System-Metriken schreibt der Monitor-Task direkt; der TODO-Kommentar in der Funktion ist historisch) |

Der Protokoll-Fluss (Aufrufkette, verifiziert):
```text
fp_task (60/10-s-Raster) ──> fp_session_dp_report_send(NULL)
     └─> cfg->fill_snapshot  ==  task_com cb_fill_snapshot
              ├─ dp_refresh()
              ├─ names? dp_read_into(names, …)     (Antwort auf dp_read)
              └─ sonst  dp_report_full(…)          (periodischer Report)
```

### 4.5 Der Schreibpfad im Detail (`dp_write_batch`) — atomar & validiert

```text
1. Snapshot des Abbilds in ein PRIVATES tmp (unter Lock)
2. Je Batch-Eintrag:  dp_find  ─ unbekannt?        -> "unknown_name"
                      access != RW?                -> "read_only"
                      dp_value_from_json in tmp:
                        JSON-Typ passt?            -> "type_mismatch"
                        min/max (nur Numerik)?     -> "out_of_range"
                        (BOOL: echtes JSON-Bool; U64: Dezimal-/Hex-STRING;
                         STR: strncpy + erzwungene NUL)
3. dp_constraints_ok(tmp): FACHLICHE Cross-Feld-Regeln über das ERGEBNIS
   (z. B. Min<Max-Druck, Alert-Bänder, Min<Max-Laufzeit, Report 1..3600)
   -> "constraint_violation" mit dem Namen des Verletzers
4. Irgendein Fehler => return false, NICHTS committed; errors{} nennt
   JEDEN Verursacher (der Server zeigt sie im dp_write_result)
5. Commit unter Lock — bewusst NICHT das ganze tmp zurückkopieren:
     a) nur die NVS-Config-REGION (damit parallel eingetroffene
        Messwerte im VOLATILE-Bereich nicht überschrieben werden)
     b) plus EXAKT die im Batch geschriebenen RW-VOLATILE-Felder
        (Kommandopunkte wie Fon_Fault_Ack/Fon_Event_Label — historischer
        Bug: bis v4.18.1 wurden diese still verworfen)
6. dp_config_save(): Region als EIN NVS-Blob + "ver"-Key; scheitert das,
   meldet *pbPersisted=false und task_com hängt "warning":"nvs_save_failed"
   an das dp_write_result (RAM-only-Änderung ist für den Server sichtbar)
```

### 4.6 Kommandopunkte + Interception (Muster außerhalb der Komponente)

RW-VOLATILE-Punkte dienen als **Kommandokanäle** („liest immer 0"):
- `Network_Save` (1=persist, 2=persist+reboot, 3=Backup-Restore) und
  `Log_Command` (1=Ring leeren, 2=Prev-Boot-Ack, 3=flush) werden in
  `task_com.cb_on_dp_write` **VOR** dem generischen Batch abgefangen und
  aus dem Batch entfernt — ihre Seiteneffekte (NVS-Persist, Reboot,
  Log-Verwaltung) gehören nicht in die Datenpunkt-Komponente.
- `Fon_Fault_Ack`/`Fon_Event_Label` gehen dagegen DURCH den Batch (seit
  dem 4.5-Commit-Fix) und werden vom Pump-Task **gepollt** (200-ms-Zyklus:
  lesen, bei ≠0 handeln, auf 0 zurücksetzen).

### 4.7 Zugriffs-Landkarte (wer nutzt was — Ist-Stand)

| Modul | DP_REF schreiben | dp_lock | High-Level |
|---|---|---|---|
| `device/pump_task` | alle `Fon_*`-Messwerte + Log/WD-Spiegel | ✓ (mirror, Kommandopoll, Config-Lesen) | — |
| `device/task_measure` | Klima, Chip-Temp | — (Einzel-Skalare) | — |
| `main/main` (Monitor) | `System_*`, `Log_*`-Status, WD-Diagnose | — | — |
| `core/power_mgmt` | `System_Power_Mode` | — | — |
| `network/wlan_com` | `Network_IP/…`-Spiegel | ✓ (Strings!) | — |
| `network/link_quality` | `Net_*` | ✓ (Sechserpack) | — |
| `network/network_config` | Defaults/Backup/Restore | ✓ | `dp_config_save`, `dp_find` |
| `network/task_com` | — | — | `dp_read_into`, `dp_write_batch`, `dp_report_full`, `dp_refresh` |

Serverseite (Vollständigkeit halber): Web-API `/api/dp_read` (benannt,
liest live — auch NVS/STATIC) und `/api/dp_write`; der UI-„Shadow" wird
aus den periodischen `dp_report`s gespeist und bei jedem Reconnect geleert
(„n.a." bis frische Werte da sind); die NVS-Konfigpunkte holt der Server
einmalig nach Connect per benanntem dp_read (`config_names`-Liste).

---

## 5. UPGRADE-ANLEITUNG: einen neuen Datenpunkt anlegen (Checkliste)

### Fall A — Mess-/Statuswert (RO, VOLATILE) — der häufigste, „gratis"

```text
1. Eine Zeile in dp_list.def, im passenden thematischen Block:
   DP( Fon_Neuer_Wert, F32, RO, VOLATILE, 0, NAN, NAN, 0 )
   (default/min/max sind für VOLATILE bedeutungslos; deadband nur relevant,
    falls dp_report_changes je aktiviert wird)
2. KEIN Version-Bump. Position im .def ist frei (außerhalb des NVS-Blocks).
3. Beschreiben per DP_REF aus GENAU EINEM Besitzer-Task; ≤4-Byte-Skalar
   ohne Lock, STR/Mehrfeld unter dp_lock.
4. Er erscheint automatisch: im periodischen dp_report, im Voll-dp_read
   und in der Server-UI-Volltabelle. Optional serverseitig DP_META
   (Einheit/Map) in server/static/index.html ergänzen.
```

### Fall B — Konfigurationswert (RW, NVS) — mit Migrationsfolge!

```text
1. Zeile INNERHALB des zusammenhängenden NVS-Blocks der dp_list.def
   einfügen (zwischen Fon_Min_Pressure … Net_PS_Override), mit sinnvollem
   default und min/max (die Schreibvalidierung!).
2. DP_CFG_VERSION in datapoints.h um 1 erhöhen — PFLICHT: das Blob-Layout
   ändert sich (selbst ein Anhängen ändert die Größe, und der Load prüft
   ver UND size).
3. Bewusst sein: Beim ersten Boot des Updates werden ALLE NVS-Punkte auf
   ihre Defaults zurückgesetzt (keine Migration); network.json seedet die
   Netz-Provisionierung nach. Verstellte Werte vorher sichern!
4. Gehört der Wert zu einer Fachregel? -> dp_constraints_ok in
   datapoints.c erweitern (Fehlercode constraint_violation).
5. Konsument anbinden (z. B. pump_task config_from_dps liest 1×/s).
6. Serverseitig: WRITABLE-Liste + ggf. DP_META in index.html.
7. NICHT im periodischen Report enthalten — falls der Server ihn nach
   Connect im Shadow haben soll: in die config_names-Liste in
   server/app.py aufnehmen.
```

### Fall C — Kommandopunkt (RW, VOLATILE, „liest immer 0")

```text
1. Zeile NACH dem NVS-Block (Kommentar beachten!), min/max = gültiger
   Kommandobereich:  DP( X_Command, U8, RW, VOLATILE, 0, 0.0f, 3.0f, 0 )
2. Kein Version-Bump.
3. Ausführung wählen:
   a) POLLING durch den Besitzer-Task (Muster Fon_Fault_Ack): im Zyklus
      lesen, bei ≠0 handeln, unter dp_lock auf 0 zurücksetzen. Einfach,
      Latenz = Zyklus.
   b) INTERCEPTION in task_com.cb_on_dp_write VOR dem Batch (Muster
      Network_Save/Log_Command): für Seiteneffekte, die sofort bzw. vor/
      nach dem Batch-Commit passieren müssen (Persist, Reboot) — Wert aus
      dem Batch-Duplikat ENTFERNEN, sonst doppelte Wirkung.
4. Serverseitig in WRITABLE aufnehmen; Semantik als Kommentar in der .def
   UND als meta-Hinweis in der UI dokumentieren.
```

### Häufige Fehler (aus der Projektgeschichte)

- **NVS-Punkt außerhalb des Blocks** → landet nicht im Blob bzw. zerreißt
  die Region (compute nimmt min..max über die Offsets!).
- **Version-Bump vergessen** → alter Blob wird geladen, die neuen Felder
  tragen zufällige Alt-Bytes des Nachbarn (Größen-Check fängt NUR
  Größenänderungen; gleiche Größe + geänderte Reihenfolge wäre unbemerkt —
  deshalb: bei JEDER Layoutänderung bumpen, auch bei Umsortierung).
- **RW-VOLATILE vor v4.18.2-Semantik erwartet**: der Batch committet diese
  Felder jetzt einzeln — Readback im dp_write_result prüfen.
- **STR per DP_REF ohne Lock** kopieren (nicht atomar) — immer dp_lock.
- **Wire-Formate**: U64 geht als Hex-STRING über die Leitung ("%016llX",
  akzeptiert dezimal/hex per strtoull); BOOL verlangt echtes JSON-true/false
  (keine 0/1-Zahl!); F32-Schreibwerte unterliegen der JCS-Float-Regel der
  Signaturschicht (glatte Floats sendet der Server als Int — Altbug-Fix).

---

## 6. Eigenheiten & offene Punkte (bei dieser Analyse festgehalten)

1. `dp_report_changes` + `deadband`-Spalte: vollständig implementiert,
   **derzeit ohne Aufrufer** (periodischer Full-Report deckt alles ab).
   Kandidat für die Zukunft: On-Change zwischen den Full-Reports für
   BOOL/ENUM (Zustandswechsel sofort melden statt bis zu 60 s Latenz im
   Slow-Grid).
2. `dp_refresh()` enthält einen historischen TODO-Kommentar; real füllt
   der Monitor-Task die System-Metriken direkt — nur `System_Memory_Free`
   wird hier noch aktualisiert (doppelt gemoppelt mit Min_Memory im
   Monitor: harmlos, aber vereinheitlichbar).
3. Der Header verweist auf eine `DATAPOINTS.md`, die im Repo nicht (mehr)
   existiert — dieses Dokument ersetzt sie.
4. `dp_find` ist ein linearer String-Vergleich über 76 Einträge — für die
   Aufruffrequenz (dp_write/benannte Reads) völlig ausreichend; bei einem
   späteren Katalog >200 Punkte wäre eine Hash/Sortier-Variante zu erwägen.
5. `WO` (write-only) ist im Typsystem vorgesehen, wird aber von keinem
   Punkt genutzt (und vom Lesepfad nicht ausgefiltert — ein WO-Punkt wäre
   heute trotzdem lesbar).
