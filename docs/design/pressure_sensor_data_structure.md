# Data structure for pressure sensor readings on the ESP32-S3

**Target platform:** ESP32-S3 / embedded C  
**Sampling rate:** 1 reading per second  
**Goal:** every measurement cycle is captured; data loss must never happen silently.

---

## 1. Basic decision

Pressure readings should **not use the same variable record structure as the logger**.

In the logger the payload varies in size:

```text
Header + variable string + '\0'
```

For the pressure sensor every record has the same fixed form:

```text
Sequence + timestamp + pressure value + status
```

A **static ring buffer of fixed samples** is therefore more efficient and more robust:

```text
+----------+----------+----------+----------+----------+
| Sample 0 | Sample 1 | Sample 2 | Sample 3 | Sample 4 |
+----------+----------+----------+----------+----------+
```

Advantages:

- no `record_size` needed;
- no wrap marker needed;
- no pointer per sample;
- no `malloc()`;
- constant record size;
- O(1) access;
- very simple calculation of the memory requirement;
- well suited to 1 Hz sampling.

---

## 2. Important: a ring buffer alone does not guarantee unlimited no-loss operation

A finite RAM buffer can only bridge a finite outage.

If the producer permanently writes faster than the consumer persists data, every finite buffer eventually fills up.

The measurement pipeline therefore looks like this:

```text
Sensor
  |
  v
RAM ring
  |
  v
Persistence task
  |
  v
Flash / file / backend
```

The RAM ring is a **deterministic intermediate buffer**. For a hard no-loss requirement there must also be a persistent stage, or the RAM must be sized for the maximum specified offline time.

Unlike the logger, a full measurement ring should **not automatically overwrite the oldest reading**.

---

## 3. Recommended sample type

If millibar resolution is sufficient and the measuring range is below 65.535 bar, the following structure is compact and well suited:

```c
typedef struct
{
    uint32_t sequence;
    uint32_t timestamp_ms;

    uint16_t pressure_mbar;
    uint16_t status;

} pressure_sample_t;
```

Size:

```text
sequence        4 bytes
timestamp_ms    4 bytes
pressure_mbar   2 bytes
status          2 bytes
----------------------
               12 bytes
```

For larger or negative value ranges `pressure_mbar` can be an `int32_t`. 16 bytes per sample are then a good, simple target.

---

## 4. Why integer instead of `float`?

A `float` also needs 4 bytes and would be technically possible:

```c
float pressure_bar;
```

For storage and transmission a scaled integer is often more convenient:

```c
uint16_t pressure_mbar;
```

Examples:

```text
2.500 bar -> 2500 mbar
3.175 bar -> 3175 mbar
0.500 bar ->  500 mbar
```

Advantages:

- exactly defined binary representation;
- reproducible serialisation;
- simple limit comparisons;
- same meaning in firmware and backend;
- compact.

If the sensor resolution is finer, pascal or another scaling factor can be used instead.

---

## 5. Sequence number

Every measurement cycle gets a consecutive number:

```c
sample.sequence = next_sequence++;
```

Example:

```text
1000
1001
1002
1003
1004
```

If a sequence number is missing later:

```text
1000
1001
1003
```

it is immediately visible that `1002` was lost.

This information is very valuable for a no-loss system. `uint32_t` is recommended.

---

## 6. Timestamp

A timestamp should be stored even at exactly 1 Hz.

```c
uint32_t timestamp_ms;
```

It shows:

- whether sampling was late;
- whether a task was blocked;
- whether a measurement cycle drifted off the time grid;
- whether the sensor took unusually long.

Alternatively, Unix time in seconds can be stored if needed.

---

## 7. Status per measurement cycle

A failed sensor access should not mean that no sample exists at all for that second.

Recommended:

```c
#define PRESSURE_STATUS_VALID         0x0001u
#define PRESSURE_STATUS_SENSOR_ERROR  0x0002u
#define PRESSURE_STATUS_OUT_OF_RANGE  0x0004u
#define PRESSURE_STATUS_CALIBRATED    0x0008u
#define PRESSURE_STATUS_STALE         0x0010u
```

A failed measurement attempt can then be stored as well:

```text
sequence = 4711
timestamp = ...
pressure = 0
status = SENSOR_ERROR
```

This documents that the measurement cycle took place but the sensor value was invalid.

---

## 8. Ring buffer structure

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

Meaning:

- `read_index`: oldest sample not yet consumed;
- `write_index`: target position of the next sample;
- `count`: samples currently buffered;
- `overflow_count`: how often a push failed because the ring was full;
- `high_watermark`: maximum number of samples occupied at the same time.

---

## 9. Compile-time creation by macro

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

Example:

```c
PRESSURE_RING_DEFINE(
    g_pressure_ring,
    3600
);
```

At 1 Hz this ring holds exactly one hour of readings.

---

## 10. Memory requirement at 12 bytes per sample

| Samples | Period at 1 Hz | Memory |
|---:|---:|---:|
| 60 | 1 minute | 720 bytes |
| 600 | 10 minutes | 7.03 KiB |
| 3600 | 1 hour | 42.19 KiB |
| 7200 | 2 hours | 84.38 KiB |
| 86400 | 24 hours | 0.99 MiB |

The memory requirement can thus be planned exactly.

---

## 11. Push semantics

For readings with a no-loss requirement a full ring should **not overwrite old data**.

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

A failure must be treated as a critical system state. It must not be ignored silently.

---

## 12. `peek()` before `pop()`

For persistent storage, do not remove first and write afterwards.

Wrong:

```text
pop
-> write flash
-> flash error
-> sample lost
```

Right:

```text
peek
-> persist
-> persisting successful?
     |
     +-- yes -> discard/pop
     +-- no -> sample stays in the ring
```

Recommended API:

```c
bool pressure_ring_peek(
    const pressure_ring_t *ring,
    pressure_sample_t *sample);

bool pressure_ring_discard(
    pressure_ring_t *ring);
```

---

## 13. Sampling task

The measurement should run in its own periodic task.

```text
every second
    |
    v
read sensor
    |
    v
create sample
    |
    v
ring push
```

The sampling task must not wait for any of the following:

- network;
- backend;
- JSON serialisation;
- log upload;
- long flash operations.

---

## 14. FreeRTOS timing

For a stable 1 Hz grid `vTaskDelayUntil()` should be used:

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

This is better than a plain:

```c
vTaskDelay(pdMS_TO_TICKS(1000));
```

because otherwise the execution time of the measurement function can add up to drift in the long run.

---

## 15. Example of a measurement cycle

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

This way exactly one sample exists per measurement cycle, regardless of whether the sensor value was valid.

---

## 16. Separating producer and consumer

Recommended architecture:

```text
                   1 Hz
Sensor task --------------------+
                                |
                                v
                     +--------------------+
                     | pressure_ring      |
                     | static RAM         |
                     +--------------------+
                                |
                                v
                     Storage / export task
                                |
                 +--------------+--------------+
                 |                             |
                 v                             v
          Flash persistence              Fountain / backend
```

The sensor task is the producer, the storage task is the consumer.

With exactly one producer and one consumer an SPSC ring buffer can optionally be used later. At 1 Hz, however, a short, correctly implemented synchronisation usually makes more sense than unnecessary lock-free complexity.

---

## 17. Persistence strategy

If no reading may be lost during longer outages, the RAM ring should be drained regularly into a persistent journal store.

Recommended:

```text
RAM ring
   |
   v
Append-only flash journal
   |
   v
Backend upload
```

Storing every single 1 Hz value as a separate configuration key is not ideal.

Blocks make more sense:

```text
10 samples
30 samples
60 samples
```

together with an append-only structure.

---

## 18. Batch API

For persistence and network it should be possible to read several samples at once:

```c
size_t pressure_ring_peek_batch(
    const pressure_ring_t *ring,
    pressure_sample_t *out,
    size_t max_samples);

bool pressure_ring_discard_batch(
    pressure_ring_t *ring,
    size_t count);
```

Sequence:

```text
peek 60 samples
-> write flash
-> commit successful
-> discard 60 samples
```

This makes flash and network accesses more efficient.

---

## 19. Sizing by maximum blocking time

The ring size should not be chosen arbitrarily.

Formula:

```text
capacity = sample_rate × maximum consumer blocking time
```

At 1 Hz:

```text
10 minutes -> 600 samples
1 hour     -> 3600 samples
2 hours    -> 7200 samples
```

In addition, a reserve of at least 25 % is recommended.

For one hour:

```text
3600 × 1.25 = 4500 samples
```

At 12 bytes per sample:

```text
4500 × 12 = 54,000 bytes
```

---

## 20. High-water mark and early warning

The consumer should not react only at 100 % fill level.

Example:

```c
#define PRESSURE_RING_WARN_PERCENT      75u
#define PRESSURE_RING_CRITICAL_PERCENT  90u
```

Semantics:

```text
75 % -> warning
90 % -> critical
100 % -> no-loss contract at risk
```

Useful diagnostic values:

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

## 21. Integration into the existing Fountain device

The history should be separated from the current datapoint.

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
history                     current live value
    |
    v
Storage / backend
```

`Fon_Current_Pressure` represents the current state.

The measurement ring, by contrast, contains **every single 1 Hz measurement**.

This prevents history requirements from being mixed with the normal datapoint model.

---

## 22. Backend transfer

For the history transfer at least the following fields should be transmitted:

```text
sequence
timestamp
pressure
status
```

Example:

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

A binary representation can be even more efficient later.

---

## 23. Optional block compression

For long-term persistence a block can be built like this:

```text
Block header:
    first_sequence
    start_timestamp
    sample_interval_ms = 1000

Samples:
    pressure
    status
```

Sequence and timestamp then do not have to be stored in full again for every sample.

This saves memory but is better suited to flash/backend.

In the RAM ring the complete 12-byte samples should be kept, because they simplify diagnostics and fault analysis.

---

## 24. Power loss

RAM does not survive a power failure.

If no reading that has already been captured may be lost on power loss either, the maximum unpersisted time must be defined.

Example:

```text
collect 10 samples
-> persist every 10 seconds
```

On an abrupt power loss, the RAM samples not yet confirmed can then theoretically be lost.

A stricter requirement needs:

- smaller persistence blocks;
- suitable non-volatile memory;
- or an energy buffer/power-fail handling.

---

## 25. Why the measurement ring should not overwrite like the logger

Logger:

```text
full -> delete oldest log -> store new log
```

Measurement history with a no-loss requirement:

```text
full -> NO silent overwriting
     -> error status
     -> report persistence path/storage problem
```

This is the most important semantic difference.

---

## 26. Recommended public API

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

## 27. Recommended project structure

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

Separation:

```text
pressure_ring
    generic fixed ring buffer
    no ESP-IDF
    no Fountain

pressure_history
    sensor integration
    FreeRTOS
    timestamps
    persistence
    Fountain/backend export
```

---

## 28. Tests

Test at least:

1. one sample;
2. exactly 1 Hz over several hours;
3. gapless sequence numbers;
4. correct timestamp intervals;
5. index wrap at the end of the array;
6. ring almost full;
7. ring full;
8. consumer stopped for 10 minutes;
9. consumer stopped for the maximum specified offline time;
10. sensor error;
11. flash error;
12. network offline;
13. batch persistence;
14. reboot;
15. power-loss scenario.

A central test invariant should be:

```text
overflow_count == 0
```

for all specified normal operating and failure scenarios.

---

## 29. Final recommendation

For the pressure measurement the following structure is recommended:

```c
typedef struct
{
    uint32_t sequence;
    uint32_t timestamp_ms;
    uint16_t pressure_mbar;
    uint16_t status;

} pressure_sample_t;
```

with the memory created statically:

```c
PRESSURE_RING_DEFINE(
    g_pressure_ring,
    3600
);
```

At 1 Hz this gives one hour of buffer time and about 42 KiB of RAM at 12 bytes per sample.

For a real no-loss requirement, however, the overall architecture should look like this:

```text
1 Hz sensor sampling
        |
        v
static RAM ring
        |
        v
persistent journal
        |
        v
Backend
```

The core rule is:

> **Log data may overwrite old records according to a defined policy. Measurement data whose loss is forbidden must not be overwritten silently when the buffer is full.**

The ring must therefore be sized by the maximum expected consumer/storage outage and combined with a persistent second stage if the measurement history is to survive a reboot or longer connection interruptions.
