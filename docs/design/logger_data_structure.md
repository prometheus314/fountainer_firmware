# Logger data structure for the ESP32-S3

**File name:** `logger_data_structure.md`  
**Target platform:** ESP32-S3 / embedded C  
**Goal:** static, memory-efficient logger with variable-length, null-terminated strings, automatic overwriting of the oldest entries and easy integration into existing firmware.

---

## 1. Objective

The logger data structure should have the following properties:

- no `malloc()` and no `free()` in normal operation;
- fully statically reserved memory;
- variable-length log texts;
- maximum text length of 50 characters;
- every string is terminated with `\0`;
- as little memory as possible lost to unused string buffers;
- metadata per log entry;
- FIFO behaviour;
- automatic removal of the oldest log entries when new space is needed;
- efficient iteration over stored logs;
- easy connection to existing log, CLI, network or Fountain protocol paths;
- deterministic maximum RAM usage.

The central design decision is:

> The log entries are stored as variable-size records in a static byte ring. The link to the next entry is described implicitly by the record size.

A real pointer per record is therefore not required.

---

## 2. Basic idea

An entry has a small binary header immediately followed by the null-terminated text:

```text
+-------------+----------------------+
| Record      | Log text             |
| header      | '\0'-terminated      |
+-------------+----------------------+
```

Several records lie directly one after another:

```text
+--------+--------------+--------+------------------+--------+---------+
| Header | "Start\0"    | Header | "Pressure low\0" | Header | "OK\0"  |
+--------+--------------+--------+------------------+--------+---------+
^
head
                                                               ^
                                                               tail
```

Every header contains one byte `record_size`.

The next record therefore starts at:

```c
next_position = current_position + record_size;
```

`record_size` thus replaces both the stored record length and the information where the next record starts.

---

## 3. Why no real pointer per log entry?

On the ESP32-S3 a normal pointer typically needs 4 bytes. With 500 log entries that would be 2000 bytes of pure management overhead.

Since the records lie directly one after another in memory and every record knows its own size, the next record can be found without a pointer. This saves memory and simplifies the data structure.

---

## 4. Why `uint8_t record_size` is enough

The maximum text length is 50 characters. With the null terminator that is 51 bytes. With a 10-byte header the maximum record is 61 bytes.

A `uint8_t` can represent values up to 255. So:

```c
uint8_t record_size;
```

is more than enough.

---

## 5. Recommended record format

The record is deliberately not cast directly into the byte buffer as a `packed struct`. Instead the fields are serialised explicitly byte by byte.

This avoids alignment problems, unaligned memory accesses, compiler-dependent padding and different struct layouts between toolchains.

Recommended layout:

```text
Offset   Size    Content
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

Constants:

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

## 6. Record metadata

### `record_size`

Total size of the record including header and terminating null byte.

### `level`

For example:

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

Identifies the firmware module, for example:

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

For example:

```c
#define LOG_RING_FLAG_NONE       0x00u
#define LOG_RING_FLAG_TRUNCATED  0x01u
```

Further bits can later be used for `persisted`, `diagnostic`, `previous boot` etc.

### `sequence`

Running sequence number. It is useful for log pagination, Fountain `log_read`, detection of skipped records and backend synchronisation.

### `timestamp_ms`

Time since boot in milliseconds. For embedded systems this is usually more efficient than a time string. An absolute time can later be reconstructed from `boot_time_utc + timestamp_ms`.

---

## 7. Main structure of the ring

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

Meaning:

- `storage`: statically reserved byte buffer;
- `capacity`: total size;
- `head`: offset of the oldest record;
- `tail`: write position for the next record;
- `used`: occupied bytes including temporary wrap padding;
- `count`: number of valid records;
- `next_sequence`: sequence number for the next entry;
- `overwritten_records`: number of old records discarded automatically.

---

## 8. Static creation by macro

A macro that creates the storage and the ring instance together is recommended:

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

Example:

```c
LOG_RING_DEFINE(g_runtime_log, 8192);
```

This statically creates:

```text
g_runtime_log_storage[8192]
g_runtime_log
```

Advantages:

- deterministic RAM usage;
- no heap;
- no fragmentation;
- memory usage visible in the linker map file;
- several independent logger instances possible.

---

## 9. Wrap marker

Variable-length records must not be split across the physical end of the array.

If there is no longer enough contiguous space at the end,

```c
#define LOG_RING_WRAP_MARKER 0u
```

is written.

Since a valid record can never have `record_size == 0`, this unambiguously means:

```text
jump to offset 0
```

Example:

```text
+------------------------------------------+--------+
| valid records                            |00 xxxx |
+------------------------------------------+--------+
                                            ^
                                            Wrap
```

The next record is then written at offset `0`.

---

## 10. FIFO and overwrite behaviour

The logger works as a FIFO:

```text
[A] -> [B] -> [C] -> [D] -> [E]
```

If a new record `F` no longer fits, the oldest entry is removed:

```text
[B] -> [C] -> [D] -> [E] -> [F]
```

The internal logic is essentially:

```c
while (free_space < required_space)
{
    discard_oldest();
}
```

This way the newest logs are always kept.

---

## 11. Why no `malloc()`

Not recommended:

```c
log_entry_t *entry =
    malloc(sizeof(*entry) + strlen(text) + 1u);
```

Problems:

- heap fragmentation;
- variable runtime;
- allocation failures;
- additional heap metadata;
- the logger can fail precisely under memory pressure;
- less suitable for fault and watchdog situations.

Recommendation:

> After initialisation the logger should not need any dynamic memory allocation.

---

## 12. Public API

Recommended API:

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

## 13. Record view

A record does not have to be copied when reading:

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

`message` points directly into the ring buffer.

Important:

> The pointer stays valid only as long as the record in question is not overwritten or removed.

---

## 14. Iterator

For traversal:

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

Usage:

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

During iteration the ring must not be modified concurrently without additional synchronisation.

---

## 15. Integration into an existing C project

Recommended structure:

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

Split:

```text
log_ring
    generic data structure

logger
    firmware-specific API
```

`log_ring.c` should know nothing about ESP-IDF, FreeRTOS, Fountain, network, UART or NVS.

---

## 16. Firmware-specific logger layer

An API can sit on top of it:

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

The logger layer takes care of:

- timestamp;
- synchronisation;
- level filter;
- component mapping;
- optional ESP-IDF output;
- optional flash persistence;
- handing over to the ring.

---

## 17. Convenience macros

Example:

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

Usage:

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

## 18. Compile-time level filter

Debug logs that are not needed should be removable at compile time already:

```c
#ifndef LOG_COMPILE_LEVEL
#define LOG_COMPILE_LEVEL LOG_LEVEL_INFO
#endif
```

Then for example:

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

This reduces:

- firmware size;
- formatting time;
- string constants;
- ring buffer usage.

---

## 19. Formatting and stack usage

For `printf`-like logs a temporary stack buffer is recommended:

```c
char buffer[
    LOG_RING_MAX_MESSAGE_LENGTH + 1u
];
```

Then:

```c
vsnprintf(
    buffer,
    sizeof(buffer),
    format,
    args
);
```

The buffer exists only during the function call.

Longer strings are truncated and marked with `LOG_RING_FLAG_TRUNCATED`.

---

## 20. Thread safety on the ESP32-S3

The generic ring implementation itself should have no FreeRTOS dependency.

Recommended sequence:

```text
Formatting
    |
    v
vsnprintf()
    |
    v
short lock
    |
    v
log_ring_push()
    |
    v
release lock
```

Not recommended:

```text
Lock
 |
 +-- vsnprintf()
 +-- printf()
 +-- network
 +-- flash
```

The critical section should stay as short as possible.

---

## 21. FreeRTOS mutex or critical section

For normal logging from tasks a mutex is usually sufficient.

For very short, time-critical sections a critical section can be used.

Important:

> `vsnprintf()` should not run inside a critical section.

---

## 22. ISR logging

A formatted text logger is not ideal for ISRs.

Recommendation:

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
small binary event
-> ISR queue
```

Task:

```text
read queue
-> format text
-> log_ring_push()
```

This keeps interrupt runtimes under control.

---

## 23. Integration with ESP-IDF logging

If the firmware already uses `ESP_LOGI`, `ESP_LOGW` and `ESP_LOGE`, there are two strategies.

### Strategy A: explicit own logger macros

Preferred:

```c
FLOG_INFO(...)
FLOG_WARN(...)
FLOG_ERROR(...)
```

Advantage: `level`, `component`, `sequence` and `timestamp` stay structured.

### Strategy B: ESP-IDF vprintf hook

This allows existing ESP-IDF output to be intercepted.

Disadvantages:

- structured metadata partly has to be derived from formatted text;
- recursion must be prevented;
- the ANSI/tag/timestamp format must be taken into account.

For the Fountain device an explicit logger API is the cleaner solution.

---

## 24. Integration into Fountain `log_read` / `log_batch`

The structure fits the existing Fountain protocol well:

```text
Firmware modules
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
Iterator from sequence X
    |
    v
log_batch
```

The stored fields can be used directly:

```text
sequence
timestamp_ms
level
component
message
```

The log serialisation should iterate records as directly as possible from the ring and serialise them into `log_batch`, instead of first building a second large intermediate list.

---

## 25. Pagination by sequence number

Recommended extension:

```c
bool log_ring_iterator_from_sequence(
    const log_ring_t *ring,
    uint16_t sequence,
    log_ring_iterator_t *iterator);
```

This lets `log_read` define a starting point directly.

---

## 26. Sequence wrap

With `uint16_t sequence` a wrap occurs after 65535.

If logs are only tracked within one boot or a short time window, this is sufficient.

For long-term unique identification `uint32_t sequence` can be used instead. That costs 2 additional bytes per record.

Recommendation:

- `uint16_t` for purely local/short-lived runtime logs;
- `uint32_t` for long-term backend synchronisation.

---

## 27. Boot ID

If logs have to be distinguished across reboots, the boot ID should not be stored in every record.

Better:

```text
Logger metadata:
    boot_id
    boot_start_time

Record:
    sequence
    timestamp_ms
```

`boot_id + sequence` then forms a logical record ID.

---

## 28. Flash persistence

If logs are additionally stored persistently:

```text
RAM ring
   |
   +--> fast runtime logger
   |
   +--> optional flush task
           |
           v
       Flash / partition
```

The actual `log_ring_push()` path should not write to flash synchronously.

---

## 29. Overwrite strategy

Recommended default:

```text
DROP_OLDEST
```

For runtime diagnostics new logs are usually more relevant than old ones.

Optional:

```c
typedef enum
{
    LOG_OVERFLOW_DROP_OLDEST,
    LOG_OVERFLOW_DROP_NEWEST

} log_overflow_policy_t;
```

---

## 30. Storing critical logs separately

If ERROR/FATAL entries are to be kept longer, the main FIFO should not delete selectively in a complicated way.

Better:

```c
LOG_RING_DEFINE(g_runtime_log, 8192);
LOG_RING_DEFINE(g_critical_log, 2048);
```

A critical log entry can be written to both rings.

---

## 31. Size recommendation

To start with:

```text
Runtime ring: 8 KiB to 16 KiB
Critical ring optional: 2 KiB to 4 KiB
```

At an average of 36 bytes per record, roughly the following fit:

```text
8 KiB  -> approx. 227 records
16 KiB -> approx. 455 records
```

The actual number depends on the text length and on the wrap padding.

---

## 32. Internal RAM or PSRAM

Recommendation:

```text
Critical logger -> internal RAM
larger runtime logger -> optional PSRAM
```

A logger that is supposed to work reliably in fault cases as well should at least not make its critical storage depend exclusively on PSRAM.

---

## 33. Validation of corrupted records

When reading, the following should be checked:

```text
record_size >= minimum
record_size <= maximum
record ends inside the array
last byte == '\0'
```

On internal inconsistency a safe reset of the volatile RAM ring is often better than continuing with corrupted offsets.

---

## 34. Unit tests

Test at least:

- initialisation;
- one record;
- variable lengths;
- maximum length 50;
- truncation;
- wrap;
- overwrite;
- many wrap cycles;
- iterator order;
- `count`, `used`, `free`;
- null termination.

---

## 35. Stress test

Recommendation:

```text
100000 random records
length 0..50
regular iteration
occasional discard
```

Check after every step:

```text
used <= capacity
count consistent
every message '\0'-terminated
every record size valid
iterator returns exactly count records
```

---

## 36. Example firmware embedding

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

`logger.c` conceptually:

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

    /* take lock */

    log_ring_push(
        &g_log_ring,
        level,
        component,
        0u,
        timestamp_ms,
        message
    );

    /* release lock */
}

const log_ring_t *logger_ring(void)
{
    return &g_log_ring;
}
```

For `logger_printf()` formatting should happen outside the lock.

---

## 37. Recommended architecture in the Fountain device

```text
Firmware modules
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

## 38. Additional recommendations for the Fountain device

### Sequence search

Add:

```c
log_ring_iterator_from_sequence(...)
```

for `log_read`.

### Export limit

The Fountain exporter should be able to stop at:

```text
max_records
or
max_serialized_bytes
```

### Statistics

Useful diagnostic values:

```text
Log_Record_Count
Log_Buffer_Used
Log_Buffer_Free
Log_Overwritten_Count
```

### Runtime level

Check before `vsnprintf()`:

```c
if (level < current_runtime_level)
    return;
```

This avoids unnecessary formatting.

### Compile-time level

Use macro filters in addition.

---

## 39. What is not recommended

Not recommended:

- fixed `char message[64]` slots for every entry;
- `malloc()` per record;
- a real pointer per FIFO record;
- splitting a record across the end of the array;
- network logic in the generic ring module;
- long locks around formatting, flash or network accesses;
- direct string formatting from ISR context.

---

## 40. Summary

The recommended structure is:

```text
Compile time:
    static byte buffer

Runtime:
    head
    tail
    used
    count

+-----------------------------------------------------------+
| Record A | Record B | Record C | Wrap | Record D | free   |
+-----------------------------------------------------------+

Record:
+-----------------------------------------------------------+
| size | level | component | flags | seq | time | text '\0' |
+-----------------------------------------------------------+
```

The next record is determined by:

```c
next = current + record_size;
```

This creates an implicit link without pointers.

The structure offers:

- very little management data;
- variable string lengths;
- deterministic RAM usage;
- no heap fragmentation;
- simple FIFO semantics;
- efficient iteration;
- good suitability for the ESP32-S3;
- direct usability for Fountain `log_read` / `log_batch`.

---

## 41. Final recommendation

For the ESP32-S3 device the implementation should be separated into two levels:

```text
log_ring
    fully generic
    no ESP-IDF
    no FreeRTOS
    no Fountain

logger
    ESP32-specific
    timestamp
    locking
    level
    components
    macros
    Fountain connection
```

The memory is reserved statically by `LOG_RING_DEFINE()`. Records stay variable in length and contain exactly as much string storage as is actually needed.

For a pure FIFO logger this model is more efficient and simpler than a classic linked list with a real `next` pointer per entry.
