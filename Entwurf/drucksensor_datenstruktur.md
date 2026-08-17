# Datenstruktur für Drucksensor-Messwerte auf ESP32-S3

**Zielplattform:** ESP32-S3 / Embedded C  
**Abtastrate:** 1 Messwert pro Sekunde  
**Ziel:** Jeder Messzyklus wird erfasst; ein Datenverlust darf nicht still auftreten.

---

## 1. Grundentscheidung

Für Druckmesswerte sollte **nicht dieselbe variable Record-Struktur wie beim Logger** verwendet werden.

Beim Logger ist die Nutzlast unterschiedlich groß:

```text
Header + variabler String + '\0'
```

Beim Drucksensor hat jeder Datensatz dieselbe feste Form:

```text
Sequenz + Zeitstempel + Druckwert + Status
```

Darum ist ein **statischer Ringbuffer aus festen Samples** effizienter und robuster:

```text
+----------+----------+----------+----------+----------+
| Sample 0 | Sample 1 | Sample 2 | Sample 3 | Sample 4 |
+----------+----------+----------+----------+----------+
```

Vorteile:

- kein `record_size` notwendig;
- kein Wrap-Marker notwendig;
- kein Pointer pro Sample;
- kein `malloc()`;
- konstante Recordgröße;
- O(1)-Zugriff;
- sehr einfache Speicherbedarfsberechnung;
- gut für 1-Hz-Sampling geeignet.

---

## 2. Wichtig: Ein Ringbuffer allein garantiert keinen unbegrenzten No-Loss-Betrieb

Ein endlicher RAM-Puffer kann nur eine endliche Ausfallzeit überbrücken.

Wenn der Producer dauerhaft schneller schreibt als der Consumer Daten persistiert, wird jeder endliche Puffer irgendwann voll.

Deshalb gilt für die Messwertpipeline:

```text
Sensor
  |
  v
RAM-Ring
  |
  v
Persistenz-Task
  |
  v
Flash / Datei / Backend
```

Der RAM-Ring ist ein **deterministischer Zwischenspeicher**. Für eine harte No-Loss-Anforderung muss zusätzlich eine persistente Stufe vorhanden sein oder der RAM für die maximal spezifizierte Offlinezeit dimensioniert werden.

Anders als beim Logger sollte bei einem vollen Messwertring **nicht automatisch der älteste Messwert überschrieben werden**.

---

## 3. Empfohlener Sample-Typ

Wenn Millibarauflösung genügt und der Messbereich unter 65,535 bar liegt, ist folgende Struktur kompakt und gut geeignet:

```c
typedef struct
{
    uint32_t sequence;
    uint32_t timestamp_ms;

    uint16_t pressure_mbar;
    uint16_t status;

} pressure_sample_t;
```

Größe:

```text
sequence        4 Byte
timestamp_ms    4 Byte
pressure_mbar   2 Byte
status          2 Byte
----------------------
               12 Byte
```

Bei größeren oder negativen Wertebereichen kann `pressure_mbar` als `int32_t` ausgeführt werden. Dann sind 16 Byte pro Sample ein guter, einfacher Zielwert.

---

## 4. Warum Integer statt `float`?

Ein `float` benötigt ebenfalls 4 Byte und wäre technisch möglich:

```c
float pressure_bar;
```

Für Speicherung und Übertragung ist ein skalierter Integer oft angenehmer:

```c
uint16_t pressure_mbar;
```

Beispiele:

```text
2.500 bar -> 2500 mbar
3.175 bar -> 3175 mbar
0.500 bar ->  500 mbar
```

Vorteile:

- exakt definierte Binärdarstellung;
- reproduzierbare Serialisierung;
- einfache Grenzwertvergleiche;
- gleiche Bedeutung auf Firmware und Backend;
- kompakt.

Wenn die Sensorauflösung feiner ist, kann stattdessen Pascal oder ein anderer Skalierungsfaktor verwendet werden.

---

## 5. Sequenznummer

Jeder Messzyklus erhält eine fortlaufende Nummer:

```c
sample.sequence = next_sequence++;
```

Beispiel:

```text
1000
1001
1002
1003
1004
```

Fehlt später eine Sequenz:

```text
1000
1001
1003
```

ist unmittelbar sichtbar, dass `1002` verloren gegangen ist.

Für ein No-Loss-System ist diese Information sehr wertvoll. Empfohlen wird `uint32_t`.

---

## 6. Zeitstempel

Auch bei exakt 1 Hz sollte ein Zeitstempel gespeichert werden.

```c
uint32_t timestamp_ms;
```

Damit lässt sich erkennen:

- ob Sampling verspätet war;
- ob ein Task blockiert wurde;
- ob ein Messzyklus zeitlich aus dem Raster lief;
- ob der Sensor ungewöhnlich lange brauchte.

Bei Bedarf kann alternativ Unix-Zeit in Sekunden gespeichert werden.

---

## 7. Status pro Messzyklus

Ein fehlgeschlagener Sensorzugriff sollte nicht dazu führen, dass für diese Sekunde überhaupt kein Sample existiert.

Empfohlen:

```c
#define PRESSURE_STATUS_VALID         0x0001u
#define PRESSURE_STATUS_SENSOR_ERROR  0x0002u
#define PRESSURE_STATUS_OUT_OF_RANGE  0x0004u
#define PRESSURE_STATUS_CALIBRATED    0x0008u
#define PRESSURE_STATUS_STALE         0x0010u
```

Dann kann auch ein fehlgeschlagener Messversuch gespeichert werden:

```text
sequence = 4711
timestamp = ...
pressure = 0
status = SENSOR_ERROR
```

Damit ist dokumentiert, dass der Messzyklus stattgefunden hat, der Sensorwert aber ungültig war.

---

## 8. Ringbuffer-Struktur

```c
typedef struct
{
    pressure_sample_t *samples;

    uint32_t capacity;

    uint32_t read_index;
    uint32_t write_index;

    uint32_t count;

    uint32_t overflow_count;
    uint32_t high_watermark;

} pressure_ring_t;
```

Bedeutung:

- `read_index`: ältester noch nicht konsumierter Sample;
- `write_index`: Zielposition des nächsten Samples;
- `count`: aktuell gepufferte Samples;
- `overflow_count`: wie oft ein Push wegen vollem Ring scheiterte;
- `high_watermark`: maximal gleichzeitig belegte Samples.

---

## 9. Compile-Time-Erzeugung per Makro

```c
#define PRESSURE_RING_DEFINE(NAME, SAMPLE_COUNT)                  \
                                                                  \
    _Static_assert(                                               \
        (SAMPLE_COUNT) > 0u,                                     \
        "pressure ring must contain samples");                    \
                                                                  \
    static pressure_sample_t NAME##_storage[(SAMPLE_COUNT)];      \
                                                                  \
    static pressure_ring_t NAME =                                 \
    {                                                             \
        .samples = NAME##_storage,                                \
        .capacity = (SAMPLE_COUNT),                               \
        .read_index = 0u,                                        \
        .write_index = 0u,                                       \
        .count = 0u,                                             \
        .overflow_count = 0u,                                    \
        .high_watermark = 0u                                     \
    }
```

Beispiel:

```c
PRESSURE_RING_DEFINE(
    g_pressure_ring,
    3600
);
```

Bei 1 Hz kann dieser Ring exakt eine Stunde Messwerte aufnehmen.

---

## 10. Speicherbedarf bei 12 Byte pro Sample

| Samples | Zeitraum bei 1 Hz | Speicher |
|---:|---:|---:|
| 60 | 1 Minute | 720 Byte |
| 600 | 10 Minuten | 7,03 KiB |
| 3600 | 1 Stunde | 42,19 KiB |
| 7200 | 2 Stunden | 84,38 KiB |
| 86400 | 24 Stunden | 0,99 MiB |

Der Speicherbedarf ist damit exakt planbar.

---

## 11. Push-Semantik

Für Messwerte mit No-Loss-Anforderung sollte ein voller Ring **keine alten Daten überschreiben**.

```c
bool pressure_ring_push(
    pressure_ring_t *ring,
    const pressure_sample_t *sample)
{
    if ((ring == NULL) ||
        (sample == NULL))
    {
        return false;
    }

    if (ring->count >= ring->capacity)
    {
        ring->overflow_count++;
        return false;
    }

    ring->samples[ring->write_index] = *sample;

    ring->write_index++;

    if (ring->write_index >= ring->capacity)
    {
        ring->write_index = 0u;
    }

    ring->count++;

    if (ring->count > ring->high_watermark)
    {
        ring->high_watermark = ring->count;
    }

    return true;
}
```

Ein Fehlschlag muss als kritischer Systemzustand behandelt werden. Er darf nicht still ignoriert werden.

---

## 12. `peek()` vor `pop()`

Für persistente Speicherung sollte nicht zuerst entfernt und danach geschrieben werden.

Falsch:

```text
pop
-> Flash schreiben
-> Flashfehler
-> Sample verloren
```

Richtig:

```text
peek
-> persistieren
-> Persistierung erfolgreich?
     |
     +-- ja -> discard/pop
     +-- nein -> Sample bleibt im Ring
```

Empfohlene API:

```c
bool pressure_ring_peek(
    const pressure_ring_t *ring,
    pressure_sample_t *sample);

bool pressure_ring_discard(
    pressure_ring_t *ring);
```

---

## 13. Sampling-Task

Die Messung sollte in einem eigenen periodischen Task stattfinden.

```text
jede Sekunde
    |
    v
Sensor lesen
    |
    v
Sample erzeugen
    |
    v
Ring push
```

Der Sampling-Task darf nicht auf Folgendes warten:

- Netzwerk;
- Backend;
- JSON-Serialisierung;
- Logupload;
- lange Flashoperationen.

---

## 14. FreeRTOS-Timing

Für ein stabiles 1-Hz-Raster sollte `vTaskDelayUntil()` verwendet werden:

```c
static void pressure_task(void *arg)
{
    TickType_t last_wake =
        xTaskGetTickCount();

    for (;;)
    {
        vTaskDelayUntil(
            &last_wake,
            pdMS_TO_TICKS(1000)
        );

        pressure_sample_once();
    }
}
```

Das ist besser als ein einfaches:

```c
vTaskDelay(pdMS_TO_TICKS(1000));
```

weil sich die Ausführungszeit der Messfunktion sonst langfristig als Drift aufsummieren kann.

---

## 15. Beispiel für einen Messzyklus

```c
static uint32_t g_pressure_sequence = 0u;

static void pressure_sample_once(void)
{
    pressure_sample_t sample = {0};

    sample.sequence =
        g_pressure_sequence++;

    sample.timestamp_ms =
        get_timestamp_ms();

    uint16_t pressure_mbar;

    if (pressure_sensor_read_mbar(
            &pressure_mbar))
    {
        sample.pressure_mbar =
            pressure_mbar;

        sample.status =
            PRESSURE_STATUS_VALID;
    }
    else
    {
        sample.pressure_mbar = 0u;

        sample.status =
            PRESSURE_STATUS_SENSOR_ERROR;
    }

    if (!pressure_ring_push(
            &g_pressure_ring,
            &sample))
    {
        pressure_buffer_overflow_handler();
    }
}
```

Damit existiert pro Messzyklus genau ein Sample, unabhängig davon, ob der Sensorwert gültig war.

---

## 16. Producer und Consumer trennen

Empfohlene Architektur:

```text
                   1 Hz
Sensor Task --------------------+
                                |
                                v
                     +--------------------+
                     | pressure_ring      |
                     | statischer RAM     |
                     +--------------------+
                                |
                                v
                     Storage / Export Task
                                |
                 +--------------+--------------+
                 |                             |
                 v                             v
          Flash-Persistenz               Fountain / Backend
```

Der Sensor-Task ist der Producer, der Storage-Task ist der Consumer.

Bei genau einem Producer und einem Consumer kann später optional ein SPSC-Ringbuffer verwendet werden. Bei 1 Hz ist eine kurze, korrekt implementierte Synchronisation aber meist sinnvoller als unnötige Lock-Free-Komplexität.

---

## 17. Persistenzstrategie

Wenn kein Messwert bei längeren Ausfällen verloren gehen darf, sollte der RAM-Ring regelmäßig in einen persistenten Journal-Speicher entleert werden.

Empfohlen:

```text
RAM Ring
   |
   v
Append-only Flash Journal
   |
   v
Backend Upload
```

Nicht ideal ist, jeden einzelnen 1-Hz-Wert als separaten Konfigurations-Key zu speichern.

Sinnvoller sind Blöcke:

```text
10 Samples
30 Samples
60 Samples
```

und eine append-only Struktur.

---

## 18. Batch-API

Für Persistenz und Netzwerk sollten mehrere Samples auf einmal gelesen werden können:

```c
size_t pressure_ring_peek_batch(
    const pressure_ring_t *ring,
    pressure_sample_t *out,
    size_t max_samples);

bool pressure_ring_discard_batch(
    pressure_ring_t *ring,
    size_t count);
```

Ablauf:

```text
peek 60 Samples
-> Flash schreiben
-> Commit erfolgreich
-> discard 60 Samples
```

Dadurch werden Flash- und Netzwerkzugriffe effizienter.

---

## 19. Dimensionierung nach maximaler Blockadezeit

Die Ringgröße sollte nicht willkürlich gewählt werden.

Formel:

```text
capacity = sample_rate × maximale Consumer-Blockadezeit
```

Bei 1 Hz:

```text
10 Minuten -> 600 Samples
1 Stunde   -> 3600 Samples
2 Stunden  -> 7200 Samples
```

Zusätzlich empfehle ich mindestens 25 % Reserve.

Für eine Stunde:

```text
3600 × 1,25 = 4500 Samples
```

Bei 12 Byte pro Sample:

```text
4500 × 12 = 54.000 Byte
```

---

## 20. High-Water-Mark und Frühwarnung

Der Consumer sollte nicht erst bei 100 % Belegung reagieren.

Beispiel:

```c
#define PRESSURE_RING_WARN_PERCENT      75u
#define PRESSURE_RING_CRITICAL_PERCENT  90u
```

Semantik:

```text
75 % -> Warning
90 % -> Critical
100 % -> No-Loss-Vertrag gefährdet
```

Sinnvolle Diagnosewerte:

```text
Pressure_Samples_Total
Pressure_Samples_Buffered
Pressure_Buffer_Highwater
Pressure_Buffer_Overflow
Pressure_Samples_Persisted
Pressure_Samples_Uploaded
Pressure_Sensor_Read_Errors
Pressure_Last_Sequence
```

---

## 21. Integration in das bestehende Fountain-Gerät

Die Historie sollte vom aktuellen Datenpunkt getrennt werden.

```text
pressure_sensor
    |
    v
pressure_sampler
    |
    +------------------------------+
    |                              |
    v                              v
pressure_ring              Fon_Current_Pressure
Historie                    aktueller Livewert
    |
    v
Storage / Backend
```

`Fon_Current_Pressure` repräsentiert den aktuellen Zustand.

Der Messwertring enthält dagegen **jede einzelne 1-Hz-Messung**.

Das verhindert, dass Historienanforderungen mit dem normalen Datapoint-Modell vermischt werden.

---

## 22. Backend-Übertragung

Für die Historienübertragung sollten mindestens folgende Felder übertragen werden:

```text
sequence
timestamp
pressure
status
```

Beispiel:

```json
{
  "first_seq": 12000,
  "samples": [
    [12000, 100000, 2471, 1],
    [12001, 101000, 2475, 1],
    [12002, 102000,    0, 2]
  ]
}
```

Eine binäre Darstellung kann später noch effizienter sein.

---

## 23. Optionale Blockkompression

Bei langfristiger Persistenz kann ein Block so aufgebaut werden:

```text
Block Header:
    first_sequence
    start_timestamp
    sample_interval_ms = 1000

Samples:
    pressure
    status
```

Dann muss nicht für jeden Sample erneut Sequenz und Timestamp vollständig gespeichert werden.

Das spart Speicher, ist aber eher für Flash/Backend geeignet.

Im RAM-Ring würde ich die vollständigen 12-Byte-Samples beibehalten, weil sie Diagnose und Fehleranalyse vereinfachen.

---

## 24. Power-Loss

RAM überlebt keinen Stromausfall.

Wenn auch bei Power-Loss kein bereits erfasster Messwert verloren gehen darf, muss die maximale unpersistierte Zeit definiert werden.

Beispiel:

```text
10 Samples sammeln
-> alle 10 Sekunden persistieren
```

Dann können bei abruptem Power-Loss theoretisch bis zu die noch nicht bestätigten RAM-Samples verloren gehen.

Für eine strengere Anforderung braucht es:

- kleinere Persistenzblöcke;
- geeigneten nichtflüchtigen Speicher;
- oder Energiepuffer/Power-Fail-Handling.

---

## 25. Warum der Messwertring nicht wie der Logger überschreiben sollte

Logger:

```text
voll -> ältesten Log löschen -> neuen Log speichern
```

Messwert-Historie mit No-Loss-Anforderung:

```text
voll -> KEIN stilles Überschreiben
     -> Fehlerstatus
     -> Persistenzpfad/Storageproblem melden
```

Das ist der wichtigste semantische Unterschied.

---

## 26. Empfohlene Public API

```c
void pressure_ring_reset(
    pressure_ring_t *ring);

bool pressure_ring_push(
    pressure_ring_t *ring,
    const pressure_sample_t *sample);

bool pressure_ring_peek(
    const pressure_ring_t *ring,
    pressure_sample_t *sample);

bool pressure_ring_discard(
    pressure_ring_t *ring);

size_t pressure_ring_peek_batch(
    const pressure_ring_t *ring,
    pressure_sample_t *out,
    size_t max_samples);

bool pressure_ring_discard_batch(
    pressure_ring_t *ring,
    size_t count);

uint32_t pressure_ring_count(
    const pressure_ring_t *ring);

uint32_t pressure_ring_free(
    const pressure_ring_t *ring);

uint32_t pressure_ring_overflow_count(
    const pressure_ring_t *ring);
```

---

## 27. Empfohlene Projektstruktur

```text
components/
└── pressure_history/
    ├── include/
    │   ├── pressure_ring.h
    │   └── pressure_history.h
    ├── pressure_ring.c
    ├── pressure_history.c
    └── CMakeLists.txt
```

Trennung:

```text
pressure_ring
    generischer fester Ringbuffer
    kein ESP-IDF
    kein Fountain

pressure_history
    Sensorintegration
    FreeRTOS
    Timestamps
    Persistenz
    Fountain/Backend Export
```

---

## 28. Tests

Mindestens testen:

1. ein Sample;
2. exakt 1 Hz über mehrere Stunden;
3. lückenlose Sequenznummern;
4. korrekte Timestamp-Abstände;
5. Index-Wrap am Arrayende;
6. Ring fast voll;
7. Ring voll;
8. Consumer für 10 Minuten gestoppt;
9. Consumer für die maximal spezifizierte Offlinezeit gestoppt;
10. Sensorfehler;
11. Flashfehler;
12. Netzwerk offline;
13. Batch-Persistenz;
14. Reboot;
15. Power-Loss-Szenario.

Ein zentraler Test-Invariant sollte sein:

```text
overflow_count == 0
```

für alle spezifizierten normalen Betriebs- und Ausfallszenarien.

---

## 29. Abschließende Empfehlung

Für die Druckmessung würde ich folgende Struktur verwenden:

```c
typedef struct
{
    uint32_t sequence;
    uint32_t timestamp_ms;
    uint16_t pressure_mbar;
    uint16_t status;

} pressure_sample_t;
```

und den Speicher statisch erzeugen:

```c
PRESSURE_RING_DEFINE(
    g_pressure_ring,
    3600
);
```

Bei 1 Hz ergibt das eine Stunde Pufferzeit und etwa 42 KiB RAM bei 12 Byte pro Sample.

Für eine echte No-Loss-Anforderung sollte die Gesamtarchitektur jedoch so aussehen:

```text
1-Hz Sensor Sampling
        |
        v
statischer RAM-Ring
        |
        v
persistentes Journal
        |
        v
Backend
```

Die Kernregel lautet:

> **Logdaten dürfen nach einer definierten Policy alte Records überschreiben. Messdaten, deren Verlust verboten ist, dürfen bei vollem Buffer nicht still überschrieben werden.**

Der Ring muss deshalb anhand der maximalen erwarteten Consumer-/Storage-Ausfallzeit dimensioniert und mit einer persistenten zweiten Stufe kombiniert werden, wenn die Messhistorie einen Reboot oder längere Verbindungsunterbrechungen überstehen soll.
