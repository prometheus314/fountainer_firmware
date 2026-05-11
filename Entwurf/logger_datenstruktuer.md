# Logger-Datenstruktur für ESP32-S3

**Dateiname:** `logger_datenstruktuer.md`  
**Zielplattform:** ESP32-S3 / Embedded C  
**Ziel:** Statischer, speichereffizienter Logger mit variabel langen, nullterminierten Strings, automatischem Überschreiben der ältesten Einträge und einfacher Integration in bestehende Firmware.

---

## 1. Zielsetzung

Die Logger-Datenstruktur soll folgende Eigenschaften besitzen:

- kein `malloc()` und kein `free()` im normalen Betrieb;
- vollständig statisch reservierter Speicher;
- variabel lange Logtexte;
- maximale Textlänge von 50 Zeichen;
- jeder String wird mit `\0` abgeschlossen;
- möglichst wenig Speicherverlust durch ungenutzte String-Puffer;
- Metadaten pro Logeintrag;
- FIFO-Verhalten;
- automatisches Entfernen der ältesten Logeinträge, wenn neuer Speicher benötigt wird;
- effiziente Iteration über gespeicherte Logs;
- einfache Anbindung an bestehende Log-, CLI-, Netzwerk- oder Fountain-Protokollpfade;
- deterministischer maximaler RAM-Verbrauch.

Die zentrale Designentscheidung lautet:

> Die Logeinträge werden als variabel große Records in einem statischen Byte-Ring gespeichert. Die Verkettung zum nächsten Eintrag wird implizit durch die Record-Größe beschrieben.

Ein echter Pointer pro Record ist deshalb nicht erforderlich.

---

## 2. Grundidee

Ein Eintrag besitzt einen kleinen binären Header und unmittelbar danach den nullterminierten Text:

```text
+-------------+----------------------+
| Record      | Log-Text             |
| Header      | '\0'-terminiert      |
+-------------+----------------------+
```

Mehrere Records liegen direkt hintereinander:

```text
+--------+--------------+--------+------------------+--------+---------+
| Header | "Start\0"    | Header | "Pressure low\0" | Header | "OK\0"  |
+--------+--------------+--------+------------------+--------+---------+
^
head
                                                               ^
                                                               tail
```

Jeder Header enthält ein Byte `record_size`.

Der nächste Record beginnt dadurch bei:

```c
next_position = current_position + record_size;
```

Damit ersetzt `record_size` gleichzeitig die gespeicherte Record-Länge und die Information, wo der nächste Record beginnt.

---

## 3. Warum kein echter Pointer pro Logeintrag?

Auf dem ESP32-S3 benötigt ein normaler Pointer typischerweise 4 Byte. Bei 500 Logeinträgen wären das 2000 Byte reiner Verwaltungsaufwand.

Da die Records direkt hintereinander im Speicher liegen und jeder Record seine eigene Größe kennt, kann der nächste Record ohne Pointer gefunden werden. Das spart Speicher und vereinfacht die Datenstruktur.

---

## 4. Warum `uint8_t record_size` ausreicht

Die maximale Textlänge beträgt 50 Zeichen. Mit Nullterminator sind das 51 Byte. Bei einem 10-Byte-Header ergibt sich ein maximaler Record von 61 Byte.

Ein `uint8_t` kann Werte bis 255 darstellen. Damit ist:

```c
uint8_t record_size;
```

mehr als ausreichend.

---

## 5. Empfohlenes Record-Format

Der Record wird bewusst nicht als `packed struct` direkt in den Bytebuffer gecastet. Stattdessen werden die Felder explizit byteweise serialisiert.

Das vermeidet Alignment-Probleme, unaligned memory accesses, compilerabhängiges Padding und unterschiedliche Struct-Layouts zwischen Toolchains.

Empfohlenes Layout:

```text
Offset   Größe   Inhalt
--------------------------------
0        1       record_size
1        1       level
2        1       component
3        1       flags
4        2       sequence
6        4       timestamp_ms
10       N       message
10+N     1       '\0'
```

Konstanten:

```c
#define LOG_RING_MAX_MESSAGE_LENGTH  50u
#define LOG_RING_RECORD_HEADER_SIZE  10u

#define LOG_RING_RECORD_MIN_SIZE \
    (LOG_RING_RECORD_HEADER_SIZE + 1u)

#define LOG_RING_RECORD_MAX_SIZE \
    (LOG_RING_RECORD_HEADER_SIZE + \
     LOG_RING_MAX_MESSAGE_LENGTH + 1u)
```

---

## 6. Record-Metadaten

### `record_size`

Gesamtgröße des Records inklusive Header und abschließendem Nullbyte.

### `level`

Beispielsweise:

```c
typedef enum
{
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO,
    LOG_LEVEL_WARNING,
    LOG_LEVEL_ERROR,
    LOG_LEVEL_FATAL
} log_level_t;
```

### `component`

Identifiziert das Firmwaremodul, beispielsweise:

```c
enum
{
    LOG_COMPONENT_SYSTEM = 1,
    LOG_COMPONENT_NETWORK,
    LOG_COMPONENT_FOUNTAIN,
    LOG_COMPONENT_SENSOR,
    LOG_COMPONENT_STORAGE
};
```

### `flags`

Beispielsweise:

```c
#define LOG_RING_FLAG_NONE       0x00u
#define LOG_RING_FLAG_TRUNCATED  0x01u
```

Weitere Bits können später für `persisted`, `diagnostic`, `previous boot` usw. verwendet werden.

### `sequence`

Laufende Sequenznummer. Sie ist für Log-Pagination, Fountain `log_read`, Erkennung ausgelassener Records und Backend-Synchronisation nützlich.

### `timestamp_ms`

Zeit seit Boot in Millisekunden. Für Embedded-Systeme ist dies meist effizienter als ein Zeitstring. Eine absolute Uhrzeit kann später aus `boot_time_utc + timestamp_ms` rekonstruiert werden.

---

## 7. Hauptstruktur des Rings

```c
typedef struct
{
    uint8_t *storage;

    uint16_t capacity;

    uint16_t head;
    uint16_t tail;

    uint16_t used;
    uint16_t count;

    uint16_t next_sequence;

    uint32_t overwritten_records;

} log_ring_t;
```

Bedeutung:

- `storage`: statisch reservierter Bytebuffer;
- `capacity`: Gesamtgröße;
- `head`: Offset des ältesten Records;
- `tail`: Schreibposition für den nächsten Record;
- `used`: belegte Bytes inklusive temporärem Wrap-Padding;
- `count`: Anzahl gültiger Records;
- `next_sequence`: Sequenznummer für den nächsten Eintrag;
- `overwritten_records`: Anzahl automatisch verworfener Alt-Records.

---

## 8. Statische Erzeugung per Makro

Empfohlen wird ein Makro, das Speicher und Ringinstanz gemeinsam erzeugt:

```c
#define LOG_RING_DEFINE(NAME, CAPACITY_BYTES)                     \
                                                                  \
    _Static_assert(                                               \
        (CAPACITY_BYTES) >= LOG_RING_RECORD_MAX_SIZE,             \
        "log ring too small");                                    \
                                                                  \
    _Static_assert(                                               \
        (CAPACITY_BYTES) <= UINT16_MAX,                           \
        "log ring must be <= 65535 bytes");                       \
                                                                  \
    static uint8_t NAME##_storage[(CAPACITY_BYTES)];              \
                                                                  \
    static log_ring_t NAME =                                      \
    {                                                             \
        .storage = NAME##_storage,                                \
        .capacity = (uint16_t)(CAPACITY_BYTES),                   \
        .head = 0u,                                               \
        .tail = 0u,                                               \
        .used = 0u,                                               \
        .count = 0u,                                              \
        .next_sequence = 0u,                                      \
        .overwritten_records = 0u                                 \
    }
```

Beispiel:

```c
LOG_RING_DEFINE(g_runtime_log, 8192);
```

Damit entstehen statisch:

```text
g_runtime_log_storage[8192]
g_runtime_log
```

Vorteile:

- deterministischer RAM-Verbrauch;
- kein Heap;
- keine Fragmentierung;
- Speicherverbrauch im Linker-Map-File sichtbar;
- mehrere unabhängige Loggerinstanzen möglich.

---

## 9. Wrap-Marker

Variabel lange Records dürfen nicht über das physische Arrayende gesplittet werden.

Wenn am Ende nicht mehr genug zusammenhängender Platz vorhanden ist, wird:

```c
#define LOG_RING_WRAP_MARKER 0u
```

geschrieben.

Da ein gültiger Record niemals `record_size == 0` haben kann, bedeutet das eindeutig:

```text
springe zu Offset 0
```

Beispiel:

```text
+------------------------------------------+--------+
| gültige Records                          |00 xxxx |
+------------------------------------------+--------+
                                            ^
                                            Wrap
```

Der nächste Record wird anschließend bei Offset `0` geschrieben.

---

## 10. FIFO- und Overwrite-Verhalten

Der Logger arbeitet als FIFO:

```text
[A] -> [B] -> [C] -> [D] -> [E]
```

Wenn ein neuer Record `F` nicht mehr passt, wird der älteste Eintrag entfernt:

```text
[B] -> [C] -> [D] -> [E] -> [F]
```

Die interne Logik lautet sinngemäß:

```c
while (free_space < required_space)
{
    discard_oldest();
}
```

Damit bleiben immer die neuesten Logs erhalten.

---

## 11. Warum kein `malloc()`

Nicht empfohlen:

```c
log_entry_t *entry =
    malloc(sizeof(*entry) + strlen(text) + 1u);
```

Probleme:

- Heapfragmentierung;
- variable Laufzeit;
- Allokationsfehler;
- zusätzliche Heap-Metadaten;
- Logger kann gerade unter Speicherdruck ausfallen;
- schlechter geeignet für Fehler- und Watchdog-Situationen.

Empfehlung:

> Nach der Initialisierung sollte der Logger keine dynamische Speicherallokation benötigen.

---

## 12. Public API

Empfohlene API:

```c
void log_ring_reset(log_ring_t *ring);

bool log_ring_push(
    log_ring_t *ring,
    uint8_t level,
    uint8_t component,
    uint8_t flags,
    uint32_t timestamp_ms,
    const char *message);

bool log_ring_printf(
    log_ring_t *ring,
    uint8_t level,
    uint8_t component,
    uint32_t timestamp_ms,
    const char *format,
    ...);

bool log_ring_peek(
    const log_ring_t *ring,
    log_record_view_t *record);

bool log_ring_discard_oldest(log_ring_t *ring);

uint16_t log_ring_count(const log_ring_t *ring);
uint16_t log_ring_used(const log_ring_t *ring);
uint16_t log_ring_free(const log_ring_t *ring);
uint32_t log_ring_overwritten(const log_ring_t *ring);
```

---

## 13. Record-View

Ein Record muss beim Lesen nicht kopiert werden:

```c
typedef struct
{
    uint8_t record_size;

    uint8_t level;
    uint8_t component;
    uint8_t flags;

    uint16_t sequence;
    uint32_t timestamp_ms;

    const char *message;

} log_record_view_t;
```

`message` zeigt direkt in den Ringbuffer.

Wichtig:

> Der Pointer bleibt nur so lange gültig, wie der betreffende Record nicht überschrieben oder entfernt wird.

---

## 14. Iterator

Für das Durchlaufen:

```c
typedef struct
{
    const log_ring_t *ring;
    uint16_t position;
    uint16_t remaining;

} log_ring_iterator_t;
```

API:

```c
void log_ring_iterator_begin(
    const log_ring_t *ring,
    log_ring_iterator_t *iterator);

bool log_ring_iterator_next(
    log_ring_iterator_t *iterator,
    log_record_view_t *record);
```

Verwendung:

```c
log_ring_iterator_t iterator;
log_record_view_t record;

log_ring_iterator_begin(&g_runtime_log, &iterator);

while (log_ring_iterator_next(&iterator, &record))
{
    printf(
        "#%u [%lu] %s\n",
        record.sequence,
        (unsigned long)record.timestamp_ms,
        record.message
    );
}
```

Während der Iteration darf der Ring ohne zusätzliche Synchronisation nicht gleichzeitig verändert werden.

---

## 15. Integration in ein bestehendes C-Projekt

Empfohlene Struktur:

```text
components/
└── logger/
    ├── include/
    │   ├── log_ring.h
    │   └── logger.h
    ├── log_ring.c
    ├── logger.c
    └── CMakeLists.txt
```

Aufteilung:

```text
log_ring
    generische Datenstruktur

logger
    firmware-spezifische API
```

`log_ring.c` sollte nichts über ESP-IDF, FreeRTOS, Fountain, Netzwerk, UART oder NVS wissen.

---

## 16. Firmware-spezifische Logger-Schicht

Darüber kann eine API liegen:

```c
void logger_init(void);

void logger_write(
    log_level_t level,
    uint8_t component,
    const char *message);

void logger_printf(
    log_level_t level,
    uint8_t component,
    const char *format,
    ...);
```

Die Logger-Schicht kümmert sich um:

- Timestamp;
- Synchronisation;
- Level-Filter;
- Component-Mapping;
- optional ESP-IDF-Ausgabe;
- optional Flash-Persistierung;
- Übergabe an den Ring.

---

## 17. Komfortmakros

Beispiel:

```c
#define LOG_INFO(COMP, FMT, ...)  \
    logger_printf(                \
        LOG_LEVEL_INFO,           \
        COMP,                     \
        FMT,                      \
        ##__VA_ARGS__)

#define LOG_WARN(COMP, FMT, ...)  \
    logger_printf(                \
        LOG_LEVEL_WARNING,        \
        COMP,                     \
        FMT,                      \
        ##__VA_ARGS__)

#define LOG_ERROR(COMP, FMT, ...) \
    logger_printf(                \
        LOG_LEVEL_ERROR,          \
        COMP,                     \
        FMT,                      \
        ##__VA_ARGS__)
```

Verwendung:

```c
LOG_INFO(
    LOG_COMPONENT_NETWORK,
    "Client connected"
);

LOG_WARN(
    LOG_COMPONENT_FOUNTAIN,
    "Pressure low %.2f",
    pressure
);
```

---

## 18. Compile-Time-Level-Filter

Nicht benötigte Debuglogs sollten bereits beim Kompilieren entfallen können:

```c
#ifndef LOG_COMPILE_LEVEL
#define LOG_COMPILE_LEVEL LOG_LEVEL_INFO
#endif
```

Dann beispielsweise:

```c
#if LOG_COMPILE_LEVEL <= LOG_LEVEL_DEBUG

#define LOG_DEBUG(COMP, FMT, ...) \
    logger_printf(                \
        LOG_LEVEL_DEBUG,          \
        COMP,                     \
        FMT,                      \
        ##__VA_ARGS__)

#else

#define LOG_DEBUG(...) ((void)0)

#endif
```

Das reduziert:

- Firmwaregröße;
- Formatierungszeit;
- Stringkonstanten;
- Ringbufferverbrauch.

---

## 19. Formatierung und Stack-Nutzung

Für `printf`-ähnliche Logs wird ein temporärer Stackbuffer empfohlen:

```c
char buffer[
    LOG_RING_MAX_MESSAGE_LENGTH + 1u
];
```

Dann:

```c
vsnprintf(
    buffer,
    sizeof(buffer),
    format,
    args
);
```

Der Buffer existiert nur während des Funktionsaufrufs.

Längere Strings werden abgeschnitten und mit `LOG_RING_FLAG_TRUNCATED` markiert.

---

## 20. Thread-Safety auf ESP32-S3

Die generische Ringimplementierung sollte selbst keine FreeRTOS-Abhängigkeit besitzen.

Empfohlener Ablauf:

```text
Formatierung
    |
    v
vsnprintf()
    |
    v
kurzer Lock
    |
    v
log_ring_push()
    |
    v
Lock freigeben
```

Nicht empfohlen:

```text
Lock
 |
 +-- vsnprintf()
 +-- printf()
 +-- Netzwerk
 +-- Flash
```

Die Critical Section sollte möglichst kurz bleiben.

---

## 21. FreeRTOS-Mutex oder Critical Section

Für normales Logging aus Tasks ist ein Mutex meist ausreichend.

Für sehr kurze, zeitkritische Bereiche kann eine Critical Section verwendet werden.

Wichtig:

> `vsnprintf()` sollte nicht innerhalb einer Critical Section laufen.

---

## 22. ISR-Logging

Formatierter Textlogger ist für ISRs nicht ideal.

Empfehlung:

```c
typedef struct
{
    uint32_t timestamp;
    uint16_t event_id;
    uint16_t value;

} isr_log_event_t;
```

ISR:

```text
kleines binäres Event
-> ISR Queue
```

Task:

```text
Queue lesen
-> Text formatieren
-> log_ring_push()
```

Damit bleiben Interruptlaufzeiten kontrollierbar.

---

## 23. Integration mit ESP-IDF-Logging

Wenn die Firmware bereits `ESP_LOGI`, `ESP_LOGW` und `ESP_LOGE` verwendet, gibt es zwei Strategien.

### Strategie A: explizite eigene Logger-Makros

Bevorzugt:

```c
FLOG_INFO(...)
FLOG_WARN(...)
FLOG_ERROR(...)
```

Vorteil: `level`, `component`, `sequence` und `timestamp` bleiben strukturiert.

### Strategie B: ESP-IDF-vprintf-Hook

Damit können bestehende ESP-IDF-Ausgaben abgefangen werden.

Nachteile:

- strukturierte Metadaten müssen teilweise aus formatiertem Text abgeleitet werden;
- Rekursion muss verhindert werden;
- ANSI-/Tag-/Timestamp-Format muss berücksichtigt werden.

Für das Fountain-Gerät ist eine explizite Logger-API die sauberere Lösung.

---

## 24. Integration in Fountain `log_read` / `log_batch`

Die Struktur passt gut zum vorhandenen Fountain-Protokoll:

```text
Firmwaremodule
    |
    v
logger_printf()
    |
    v
log_ring
    |
    v
Fountain log_read
    |
    v
Iterator ab sequence X
    |
    v
log_batch
```

Die gespeicherten Felder können direkt genutzt werden:

```text
sequence
timestamp_ms
level
component
message
```

Die Logserialisierung sollte Records möglichst direkt aus dem Ring iterieren und in `log_batch` serialisieren, statt zunächst eine zweite große Zwischenliste aufzubauen.

---

## 25. Pagination nach Sequenznummer

Empfohlene Erweiterung:

```c
bool log_ring_iterator_from_sequence(
    const log_ring_t *ring,
    uint16_t sequence,
    log_ring_iterator_t *iterator);
```

Damit kann `log_read` direkt einen Startpunkt definieren.

---

## 26. Sequenz-Wrap

Bei `uint16_t sequence` erfolgt nach 65535 ein Wrap.

Wenn Logs nur innerhalb eines Boots oder kurzen Zeitfensters verfolgt werden, ist das ausreichend.

Für langfristige eindeutige Identifikation kann stattdessen `uint32_t sequence` verwendet werden. Das kostet 2 zusätzliche Byte pro Record.

Empfehlung:

- `uint16_t` für rein lokale/kurzlebige Runtime-Logs;
- `uint32_t` für langfristige Backend-Synchronisation.

---

## 27. Boot-ID

Wenn Logs über Reboots unterschieden werden müssen, sollte die Boot-ID nicht in jedem Record gespeichert werden.

Besser:

```text
Logger-Metadaten:
    boot_id
    boot_start_time

Record:
    sequence
    timestamp_ms
```

Damit bildet `boot_id + sequence` eine logische Record-ID.

---

## 28. Flash-Persistierung

Falls Logs zusätzlich persistent gespeichert werden:

```text
RAM Ring
   |
   +--> schneller Runtime-Logger
   |
   +--> optionaler Flush-Task
           |
           v
       Flash / Partition
```

Der eigentliche `log_ring_push()`-Pfad sollte nicht synchron in Flash schreiben.

---

## 29. Overwrite-Strategie

Empfohlener Standard:

```text
DROP_OLDEST
```

Neue Logs sind bei Runtime-Diagnostik in der Regel relevanter als alte.

Optional:

```c
typedef enum
{
    LOG_OVERFLOW_DROP_OLDEST,
    LOG_OVERFLOW_DROP_NEWEST

} log_overflow_policy_t;
```

---

## 30. Kritische Logs separat speichern

Wenn ERROR/FATAL länger erhalten bleiben sollen, sollte der Haupt-FIFO nicht kompliziert selektiv löschen.

Besser:

```c
LOG_RING_DEFINE(g_runtime_log, 8192);
LOG_RING_DEFINE(g_critical_log, 2048);
```

Ein kritischer Logeintrag kann in beide Ringe geschrieben werden.

---

## 31. Größenempfehlung

Für den Einstieg:

```text
Runtime Ring: 8 KiB bis 16 KiB
Critical Ring optional: 2 KiB bis 4 KiB
```

Bei durchschnittlich 36 Byte pro Record passen ungefähr:

```text
8 KiB  -> ca. 227 Records
16 KiB -> ca. 455 Records
```

Die tatsächliche Zahl hängt von der Textlänge und vom Wrap-Padding ab.

---

## 32. Interner RAM oder PSRAM

Empfehlung:

```text
Critical Logger -> interner RAM
größerer Runtime Logger -> optional PSRAM
```

Ein Logger, der auch in Fehlerfällen zuverlässig funktionieren soll, sollte zumindest seinen kritischen Speicher nicht ausschließlich von PSRAM abhängig machen.

---

## 33. Validierung beschädigter Records

Beim Lesen sollte geprüft werden:

```text
record_size >= minimum
record_size <= maximum
Record endet innerhalb des Arrays
letztes Byte == '\0'
```

Bei interner Inkonsistenz ist ein sicherer Reset des flüchtigen RAM-Rings häufig besser als ein Weiterarbeiten mit beschädigten Offsets.

---

## 34. Unit-Tests

Mindestens testen:

- Initialisierung;
- ein Record;
- variable Längen;
- maximale Länge 50;
- Truncation;
- Wrap;
- Overwrite;
- viele Wrap-Zyklen;
- Iterator-Reihenfolge;
- `count`, `used`, `free`;
- Nullterminierung.

---

## 35. Stress-Test

Empfehlung:

```text
100000 zufällige Records
Länge 0..50
regelmäßige Iteration
gelegentlich discard
```

Nach jedem Schritt prüfen:

```text
used <= capacity
count konsistent
jede Message '\0'-terminiert
jede Recordgröße gültig
Iterator liefert exakt count Records
```

---

## 36. Beispielhafte Firmware-Einbettung

`logger.h`:

```c
#ifndef LOGGER_H
#define LOGGER_H

#include "log_ring.h"

void logger_init(void);

void logger_write(
    uint8_t level,
    uint8_t component,
    const char *message);

void logger_printf(
    uint8_t level,
    uint8_t component,
    const char *format,
    ...);

const log_ring_t *logger_ring(void);

#endif
```

`logger.c` konzeptionell:

```c
#include "logger.h"

#include "esp_timer.h"

LOG_RING_DEFINE(g_log_ring, 8192);

void logger_init(void)
{
    log_ring_reset(&g_log_ring);
}

void logger_write(
    uint8_t level,
    uint8_t component,
    const char *message)
{
    uint32_t timestamp_ms =
        (uint32_t)(esp_timer_get_time() / 1000);

    /* Lock nehmen */

    log_ring_push(
        &g_log_ring,
        level,
        component,
        0u,
        timestamp_ms,
        message
    );

    /* Lock freigeben */
}

const log_ring_t *logger_ring(void)
{
    return &g_log_ring;
}
```

Für `logger_printf()` sollte außerhalb des Locks formatiert werden.

---

## 37. Empfohlene Architektur im Fountain-Gerät

```text
Firmware Module
    |
    | LOG_INFO / LOG_WARN / LOG_ERROR
    v
+----------------------+
| logger               |
| - timestamp          |
| - component mapping  |
| - level filtering    |
| - locking            |
+----------------------+
          |
          v
+----------------------+
| log_ring             |
| - static storage     |
| - variable records   |
| - overwrite          |
| - iterator           |
+----------------------+
          |
          +------------------+
          |                  |
          v                  v
      log_read           optional flash
      log_batch          persistence
          |
          v
      Fountain
```

---

## 38. Zusätzliche Empfehlungen für das Fountain-Gerät

### Sequence Search

Ergänzen:

```c
log_ring_iterator_from_sequence(...)
```

für `log_read`.

### Exportlimit

Der Fountain-Exporter sollte abbrechen können bei:

```text
max_records
oder
max_serialized_bytes
```

### Statistik

Sinnvolle Diagnosewerte:

```text
Log_Record_Count
Log_Buffer_Used
Log_Buffer_Free
Log_Overwritten_Count
```

### Laufzeit-Level

Vor `vsnprintf()` prüfen:

```c
if (level < current_runtime_level)
    return;
```

So wird unnötige Formatierung vermieden.

### Compile-Time-Level

Zusätzlich Makrofilter verwenden.

---

## 39. Was nicht empfohlen wird

Nicht empfohlen sind:

- feste `char message[64]`-Slots für jeden Eintrag;
- `malloc()` pro Record;
- echter Pointer pro FIFO-Record;
- Aufteilung eines Records über das Arrayende;
- Netzwerklogik im generischen Ringmodul;
- lange Locks um Formatierung, Flash oder Netzwerkzugriffe;
- direkte Stringformatierung aus ISR-Kontext.

---

## 40. Zusammenfassung

Die empfohlene Struktur ist:

```text
Compile-Time:
    statischer Bytebuffer

Runtime:
    head
    tail
    used
    count

+-----------------------------------------------------------+
| Record A | Record B | Record C | Wrap | Record D | frei   |
+-----------------------------------------------------------+

Record:
+-----------------------------------------------------------+
| size | level | component | flags | seq | time | text '\0' |
+-----------------------------------------------------------+
```

Der nächste Record wird bestimmt durch:

```c
next = current + record_size;
```

Damit entsteht eine implizite Verkettung ohne Pointer.

Die Struktur bietet:

- sehr geringe Verwaltungsdaten;
- variable Stringlängen;
- deterministischen RAM-Verbrauch;
- keine Heapfragmentierung;
- einfache FIFO-Semantik;
- effiziente Iteration;
- gute Eignung für ESP32-S3;
- direkte Verwendbarkeit für Fountain `log_read` / `log_batch`.

---

## 41. Abschließende Empfehlung

Für das ESP32-S3-Gerät sollte die Implementierung in zwei Ebenen getrennt werden:

```text
log_ring
    vollständig generisch
    kein ESP-IDF
    kein FreeRTOS
    kein Fountain

logger
    ESP32-spezifisch
    Timestamp
    Locking
    Level
    Components
    Makros
    Fountain-Anbindung
```

Der Speicher wird statisch per `LOG_RING_DEFINE()` reserviert. Records bleiben variabel lang und enthalten genau so viel Stringspeicher, wie tatsächlich benötigt wird.

Für einen reinen FIFO-Logger ist dieses Modell effizienter und einfacher als eine klassische verkettete Liste mit einem echten `next`-Pointer pro Eintrag.
