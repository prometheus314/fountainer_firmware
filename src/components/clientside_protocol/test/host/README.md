# Host-Tests (clientside_protocol)

Die interop-kritischen Module (`fp_auth`, `fp_envelope`, `fp_session`, `fountain_msgs`)
hängen nur von **cJSON** + **mbedTLS** ab und sind daher auf einem normalen Linux-Host
testbar — ohne ESP-IDF. `fp_ws`/`fp_task` sind ESP-IDF-spezifisch; sie werden gegen
kleine Stellvertreter-Header (`mocks/`: FreeRTOS, `esp_websocket_client`, `esp_log`,
`esp_timer`) gebaut, die Tests liefern die aufgezeichneten Implementierungen dazu.

| Schritt | Datei | Inhalt |
|--------:|-------|--------|
| 1 | `test_auth_golden.c` | goldener Auth-Vektor aus AUTH-CONTRACT.md |
| 2 | `test_session.c` | Gutpfad hello → ota_check → ota_none → command, zwei Instanzen |
| 3 | `test_envelope.c` | Envelope-Aufbau aller Typen, Typ-Klassifikation, fehlerhafte Eingaben |
| 4 | `test_auth_negative.c` | Kanonisierung, Hash/Base64/Hex, manipulierte Nachrichten, falscher Schlüssel/Kontext, defekter `auth`-Block, Replay-Zähler |
| 5 | `test_msgs.c` | Meta-Tabelle, Parse/Build-Roundtrip und Rejects aller 17 Nachrichtenkörper |
| 6 | `test_session_fsm.c` | Zustandsmaschine: Reihenfolge, unbekannte/fehlgeleitete/kaputte/übergroße Frames, alle Handler mit Fehlerantworten, Replay-Fenster, OTA, Reconnect, Close |
| 7 | `test_alloc_fail.c` | Speichermangel: jede Allokation fällt einmal aus (Linker-`--wrap`) — kein Absturz, keine angenommene Fälschung |
| 8 | `test_ws.c` | `fp_ws`: Client-Konfiguration, Events, Reassemblierung gestückelter Frames, Senden |
| 9 | `test_task.c` | `fp_task`: Start mit Rollback, TX-Pfad, Alerts/ota_status, OTA-Übergang, 1-s-Scheduler |

`test_common.h` enthält das zählende `CHECK`-Makro und die gemeinsamen Testdaten.
Jeder Test endet mit `<NAME> OK` und der Zahl der Prüfungen; der Runner endet mit
`== ALLE HOST-TESTS BESTANDEN ==` (Exit 0).

Mit `SAN=1 ./test/host/run_host_tests.sh` laufen alle Tests zusätzlich unter
ASan/UBSan (Leaks, Pufferüberläufe, Use-after-free — auch in den Fehlerpfaden).

## Empfohlen: Testrunner

```bash
cd clientside_protocol
./test/host/run_host_tests.sh
```

Der Runner baut cJSON **und** mbedTLS aus **einer** Quelle (der PlatformIO-
ESP-IDF-Toolchain) und braucht daher keine System-Dev-Pakete.

> **Warum nicht einfach gegen die System-Lib linken?** Ein Build mit den
> Espressif-mbedTLS-**Headern** gegen die System-`libmbedcrypto.so`
> kompiliert und linkt, mischt aber zwei ABIs: Das `mbedtls_sha256_context`-
> Layout weicht ab, der SHA256 liefert still einen **falschen** Hash, und der
> Golden-Test meldet fälschlich `MISMATCH`. Der Runner vermeidet das, indem
> Header und Code aus demselben Baum stammen.

Mit installierten System-Dev-Paketen (`libcjson-dev libmbedtls-dev
build-essential`) geht auch:

```bash
USE_SYSTEM=1 ./test/host/run_host_tests.sh
```

## Manueller Build (nur mit System-Dev-Paketen, ABI-konsistent)

```bash
cd clientside_protocol

# 1) Goldener Auth-Vektor (muss AUTH-CONTRACT.md reproduzieren)
gcc -Wall -Iinclude -I/usr/include/cjson \
    test/host/test_auth_golden.c src/fp_auth.c \
    -lcjson -lmbedcrypto -o /tmp/test_auth && /tmp/test_auth

# 2) Voller Session-Pfad (hello -> ota_check -> ota_none -> command -> Replay)
gcc -Wall -Iinclude -I/usr/include/cjson \
    test/host/test_session.c \
    src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
    -lcjson -lmbedcrypto -o /tmp/test_session && /tmp/test_session
```

Beide Tests enden mit Exit 0 und geben `GOLDEN VECTOR : OK` bzw. `SESSION TEST OK` aus.

Per Docker (ohne Host-Installation):

```bash
docker run --rm -v "$PWD/../../..":/work --entrypoint bash debian:bookworm-slim -c '
  apt-get update -qq && apt-get install -y -qq build-essential libcjson-dev libmbedtls-dev
  cd /work/esp32-s3_fountain_framework_v1/clientside_protocol
  gcc -Iinclude -I/usr/include/cjson test/host/test_session.c \
      src/fp_session.c src/fp_envelope.c src/fp_auth.c src/fountain_msgs.c \
      -lcjson -lmbedcrypto -o /tmp/t && /tmp/t'
```
