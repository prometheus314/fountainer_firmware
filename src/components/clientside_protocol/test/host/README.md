# Host tests (clientside_protocol)

The interop-critical modules (`fp_auth`, `fp_envelope`, `fp_session`, `fountain_msgs`)
depend only on **cJSON** + **mbedTLS** and can therefore be tested on a normal Linux
host — without ESP-IDF. `fp_ws`/`fp_task` are ESP-IDF specific; they are built against
small stand-in headers (`mocks/`: FreeRTOS, `esp_websocket_client`, `esp_log`,
`esp_timer`), and the tests provide the recording implementations for them.

| Step | File | Content |
|-----:|------|---------|
| 1 | `test_auth_golden.c` | golden auth vector from AUTH-CONTRACT.md |
| 2 | `test_session.c` | happy path hello → ota_check → ota_none → command, two instances |
| 3 | `test_envelope.c` | envelope build for all types, type classification, malformed input |
| 4 | `test_auth_negative.c` | canonicalisation, hash/Base64/hex, tampered messages, wrong key/context, broken `auth` block, replay counter |
| 5 | `test_msgs.c` | meta table, parse/build round trip and rejects for all 17 message bodies |
| 6 | `test_session_fsm.c` | state machine: ordering, unknown/misrouted/broken/oversized frames, all handlers with error replies, replay window, OTA, reconnect, close |
| 7 | `test_alloc_fail.c` | out of memory: every allocation fails once (linker `--wrap`) — no crash, no forgery accepted |
| 8 | `test_ws.c` | `fp_ws`: client configuration, events, reassembly of fragmented frames, sending |
| 9 | `test_task.c` | `fp_task`: start with rollback, TX path, alerts/ota_status, OTA transition, 1-s scheduler |

`test_common.h` contains the counting `CHECK` macro and the shared test data.
Every test ends with `<NAME> OK` and the number of checks; the runner ends with
`== ALL HOST TESTS PASSED ==` (exit 0).

With `SAN=1 ./test/host/run_host_tests.sh` all tests additionally run under
ASan/UBSan (leaks, buffer overflows, use-after-free — also in the error paths).

## Recommended: test runner

```bash
cd clientside_protocol
./test/host/run_host_tests.sh
```

The runner builds cJSON **and** mbedTLS from **one** source (the PlatformIO
ESP-IDF toolchain) and therefore needs no system dev packages.

> **Why not simply link against the system library?** A build with the
> Espressif mbedTLS **headers** against the system `libmbedcrypto.so`
> compiles and links, but mixes two ABIs: the `mbedtls_sha256_context`
> layout differs, SHA256 silently returns a **wrong** hash, and the
> golden test wrongly reports `MISMATCH`. The runner avoids this by taking
> headers and code from the same tree.

With the system dev packages installed (`libcjson-dev libmbedtls-dev
build-essential`) this works as well:

```bash
USE_SYSTEM=1 ./test/host/run_host_tests.sh
```

## Manual build (only with system dev packages, ABI-consistent)

```bash
cd clientside_protocol

# 1) Golden auth vector (must reproduce AUTH-CONTRACT.md)
gcc -Wall -Iinclude -I/usr/include/cjson \
    test/host/test_auth_golden.c src/fp_auth.c \
    -lcjson -lmbedcrypto -o /tmp/test_auth && /tmp/test_auth

# 2) Full session path (hello -> ota_check -> ota_none -> command -> replay)
gcc -Wall -Iinclude -I/usr/include/cjson \
    test/host/test_session.c \
    src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
    -lcjson -lmbedcrypto -o /tmp/test_session && /tmp/test_session
```

Both tests end with exit 0 and print `GOLDEN VECTOR : OK` and `SESSION TEST OK` respectively.

Via Docker (without installing anything on the host):

```bash
docker run --rm -v "$PWD/../../..":/work --entrypoint bash debian:bookworm-slim -c '
  apt-get update -qq && apt-get install -y -qq build-essential libcjson-dev libmbedtls-dev
  cd /work/esp32-s3_fountain_framework_v1/clientside_protocol
  gcc -Iinclude -I/usr/include/cjson test/host/test_session.c \
      src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
      -lcjson -lmbedcrypto -o /tmp/t && /tmp/t'
```
