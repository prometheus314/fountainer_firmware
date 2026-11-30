# Installation and Building

Quick guide for a fresh clone. Background (build scripts, versioning,
conventions) is in [Development.md](Development.md).

## Prerequisites

| Tool | Used for |
|---|---|
| PlatformIO (Core, e.g. `pip install platformio`) | Firmware build; pulls `espressif32@6.13.0` with ESP-IDF 5.5 itself |
| Python 3 | PlatformIO pre/post scripts under `tools/` |
| gcc, make | Host tests under `test/host/` |
| cmake (>= 3.20), ninja, g++ (C++20) | Pressure simulator `simulator/` |
| `libboost-system-dev libssl-dev nlohmann-json3-dev catch2` | Simulator (same as `fountainer_client_framework`) |
| docker (optional) | only for `tools/vendor_duktape.sh` (regenerating Duktape) |

Board: the Fountainer 24 V board (`fountainer_hw_24v`, HW2.x) — the only
supported hardware — with 24 V supply, connected via USB-C (`/dev/ttyUSB0`,
UART0 console through the CP2102N).

## Dependencies

- ESP-IDF and `espressif/esp_websocket_client` are downloaded by PlatformIO
  and the IDF Component Manager on the first build (`managed_components/`,
  git-ignored).
- Duktape 2.7.0 is checked in (`src/components/scripting/duktape/`, MIT).
- The simulator needs `fountainer_client_framework` as a sibling checkout
  (`../fountainer_client_framework`, can be overridden with
  `-DFOUNTAINER_FRAMEWORK_DIR=...`).

## Secrets and placeholders

There are no real keys in the repository. The firmware still builds without them:

| Input (git-ignored) | Without real data |
|---|---|
| `src/network/network.json` (Wi-Fi, server) | copied from `network.json.example` on the first build; then enter your own values or set them at runtime via the `Network_*` datapoints |
| `src/network/certs/` (`ca.crt.pem`, `client.crt.pem`, `client.key.pem`) | missing -> warning, the firmware falls back to unencrypted `ws://` (lab only) |
| OTA signing key `../DO_NOT_COMMIT/CA/ota_signing/ota_signing_key.pem` | missing -> image stays unsigned (warning); signed devices reject it via OTA |

The `esp32s3_prod` environment deliberately aborts without a CA certificate
and without a signing key. Setting up the PKI and issuing certificates:
[Certificates.md](Certificates.md).

## Building

```bash
pio run -e esp32s3_ota          # signed OTA image
./build.sh --no-hw              # host tests + OTA image + simulator, without a board
```

`build.sh` stores the image as `binary/fountain-<version>.bin` and checks
the embedded version against `version.txt` (see
[Development.md](Development.md) §4).

## Environments

| Env | Purpose |
|---|---|
| `esp32s3` | Development via USB (flashing, monitor) |
| `esp32s3_ota` | OTA image for the server |
| `esp32s3_test` | as above plus on-target self-test (`-DFW_SELFTEST=1`), never for production |
| `esp32s3_prod` | Series production: one image for all devices, identity from the factory partition; via `tools/build_release.py` |

## Out-of-tree build

If the checkout is on a drive without execute permission (e.g. CIFS with
`noexec`) or should stay clean:

```bash
export PLATFORMIO_WORKSPACE_DIR=~/.cache/fountainer_build/firmware/pio   # instead of .pio/
export FOUNTAINER_BUILD_DIR=~/.cache/fountainer_build/firmware          # host tests, simulator
export TMPDIR=~/.cache/fountainer_build/firmware/tmp                    # test/host/run.sh
bash build.sh --no-hw
```

`build.sh` honours `PLATFORMIO_WORKSPACE_DIR`/`PLATFORMIO_BUILD_DIR`.
`flash.sh` and `tools/build_release.py` still expect the image under `.pio/build/`.

## sdkconfig

`sdkconfig.defaults` is the single source. The generated
`sdkconfig.esp32s3*` files are only recreated when they are missing; so
after changing the defaults run `rm sdkconfig.esp32s3*`.
