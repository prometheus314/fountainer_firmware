# Series production of the `fountainer_firmware`

## 1. Goal

The existing `fountainer_firmware` is to be moved from a development/single-device build to a reproducible series production process.

The goal is a build and provisioning system with which many devices can be prepared automatically. It should separate clearly between:

1. **shared firmware data**
2. **build metadata**
3. **device-specific production data**

The firmware is still built with **VS Code**, **PlatformIO** and **ESP-IDF**.

The existing OTA, mTLS, signature and datapoint setup is kept and only extended by a structured production process.

---

# 2. Basic principle

For series production, firmware and device-specific data should be separated from each other as far as possible.

The firmware itself contains the program logic and the firmware/build version.

Device-specific data such as:

- serial number
- hardware version
- server domain
- server port
- client certificate
- client key
- HMAC key
- HMAC key ID
- production batch
- production date
- further future factory values

are managed separately.

Long-term goal:

```text
                    Firmware source code
                           │
                           ▼
                    version.txt
                           │
                 gen_build_info.py
                           │
                           ▼
                generated/build_info.h
                           │
                           ▼
                 ┌───────────────────┐
                 │ shared            │
                 │ firmware.bin      │
                 └───────────────────┘
                           │
                           │
         ┌─────────────────┴───────────────────┐
         │                                     │
         ▼                                     ▼
   Device Record 0                       Device Record 1
   SN FNT-000001                         SN FNT-000002
   Server xyz                            Server xyz
   Certificate A                         Certificate B
         │                                     │
         ▼                                     ▼
 factory_FNT000001.bin                 factory_FNT000002.bin
         │                                     │
         └──────────────┬──────────────────────┘
                        ▼
                 Production flashing
```

The actual firmware of a release thus stays identical for all devices. Only the factory data differ.

---

# 3. Separation of the data

## 3.1 Firmware and release data

These values apply to a firmware release and not to a single device.

Examples:

```text
Firmware Version
Build Version
Git Commit
Build Profile
Build Date
```

The firmware version is still kept in:

```text
version.txt
```

Example:

```text
4.34.0
```

The file is the central source for the firmware version.

In addition, a script should create an automatically generated header file.

Proposed path:

```text
generated/include/build_info.h
```

Example:

```c
#pragma once

#define FOUNTAINER_FW_VERSION        "4.34.0"
#define FOUNTAINER_BUILD_VERSION     1786651234567ULL
#define FOUNTAINER_BUILD_GIT_SHA     "d82bb91"
#define FOUNTAINER_BUILD_PROFILE     "production"
```

This file is not edited manually.

It is generated automatically during a production build.

The source code then only uses:

```c
#include "build_info.h"
```

For example:

```c
dp_set_str(Device_SW_Version, FOUNTAINER_FW_VERSION);
dp_set_u64(Device_Build_Version, FOUNTAINER_BUILD_VERSION);
```

---

# 4. Firmware version and build version

Firmware version and build version serve different purposes.

## Firmware version

Example:

```text
4.34.0
```

It denotes a software release.

Among other things it is used for OTA comparisons.

## Build version

Example:

```text
1786651234567
```

It identifies the concrete build of a release.

This makes it possible, for example, to distinguish two builds of the same firmware version.

Example:

```text
Firmware version: 4.34.0
Build version:    1786651234567
Git commit:       d82bb91
```

The build version should be generated only once per release build.

If 100 devices are then produced with this release, all devices use the same firmware and build version.

Not recommended:

```text
FNT-000001 -> Firmware 4.34.0 / Build 1001
FNT-000002 -> Firmware 4.34.0 / Build 1002
FNT-000003 -> Firmware 4.34.0 / Build 1003
```

Recommended:

```text
Release 4.34.0
Build 1786651234567
Git d82bb91

FNT-000001 -> same firmware
FNT-000002 -> same firmware
FNT-000003 -> same firmware
```

The devices differ only in their factory data.

---

# 5. Production database

Device-specific production data are to be stored in a JSON file.

Proposed path:

```text
production/devices.json
```

The file should use a versioned schema.

Example:

```json
{
  "schema_version": 1,

  "defaults": {
    "server_port": 8443,
    "server_path": "/ws",
    "firmware_profile": "fountainer-prod"
  },

  "devices": [
    {
      "record_id": 0,
      "serial": "FNT-000001",
      "hw_revision": "HW1.0",

      "firmware_profile": "fountainer-prod",

      "server": {
        "host": "fountainer.example.com",
        "port": 8443
      },

      "security": {
        "client_cert": "secrets/FNT-000001/client.crt",
        "client_key": "secrets/FNT-000001/client.key",
        "hmac_key_id": "FNT-000001",
        "hmac_key": "secrets/FNT-000001/hmac.key"
      },

      "manufacturing": {
        "batch": "2026-08-A",
        "status": "allocated"
      }
    },

    {
      "record_id": 1,
      "serial": "FNT-000002",
      "hw_revision": "HW1.0",

      "firmware_profile": "fountainer-prod",

      "server": {
        "host": "fountainer.example.com",
        "port": 8443
      },

      "security": {
        "client_cert": "secrets/FNT-000002/client.crt",
        "client_key": "secrets/FNT-000002/client.key",
        "hmac_key_id": "FNT-000002",
        "hmac_key": "secrets/FNT-000002/hmac.key"
      },

      "manufacturing": {
        "batch": "2026-08-A",
        "status": "allocated"
      }
    }
  ]
}
```

A device can thus be selected either by:

```text
record_id
```

or, better, by:

```text
serial
```

Example:

```text
devices[0] -> FNT-000001
devices[1] -> FNT-000002
```

The serial number should nevertheless be the primary device identity.

The array position must not be the only identification of a device, since it could change when records are sorted or removed.

---

# 6. Serial number

Every device gets a unique serial number.

Proposed format:

```text
FNT-000001
FNT-000002
FNT-000003
...
```

Alternatively, the existing numeric format of `Device_Serial_Number` can continue to be used.

All that matters is:

- every serial number is unique
- serial numbers are never reused
- serial numbers are not overwritten automatically
- serial numbers already used stay documented permanently

---

# 7. Server configuration

The server domain is to be part of the respective device record.

Example:

```json
"server": {
  "host": "fountainer.example.com",
  "port": 8443
}
```

The production data thus define the initial state of a device.

After the first boot the values can still be taken over into the normal NVS configuration system.

The existing remote configuration is thereby kept.

Conceptually:

```text
Factory Server
     │
     ▼
fountainer.example.com
     │
     ▼
first boot
     │
     ▼
Network_Server
Network_Server_Port
in the normal NVS
     │
     ▼
later changeable remotely
```

The factory configuration is therefore the initial value, while the normal network configuration stays changeable.

---

# 8. Dedicated factory partition

For series production a separate NVS partition is recommended in the long term.

Example:

```text
nvs          -> changeable runtime configuration
factory      -> device/production data
logstore     -> persistent logs
ota_0        -> firmware slot A
ota_1        -> firmware slot B
```

The factory partition contains, for example:

```text
Namespace: device

serial
hw_rev

server
server_port

client_cert
client_key

hmac_key
hmac_key_id

production_batch
production_date
```

A possible addition to the partition table would be:

```csv
factory, data, nvs, <OFFSET>, 0x10000,
```

The actual offset has to be fixed on the basis of the final `partitions.csv`.

A size of, for example, 64 KiB is sufficient for the intended production data, provided certificates and keys are included in the size planning.

---

# 9. Factory data vs. normal NVS

It should be clearly defined which data belong to production and which data may be changed during operation.

## Factory data

These values are fixed during manufacturing:

```text
Serial Number
Hardware Revision
Device ID
Client Certificate
Client Private Key
HMAC Key
HMAC Key ID
Factory Server
Production batch
Production date
```

## Normal NVS

These values stay changeable at runtime:

```text
Wi-Fi SSID
Wi-Fi Password

Network_Server
Network_Server_Port

IP configuration

Pump configuration
Pressure limits
Calibration values

Logging configuration
further runtime settings
```

The existing datapoint and NVS architecture is thereby kept.

---

# 10. Factory configuration module

The rest of the firmware code should not access the factory NVS partition directly.

Instead a dedicated module is introduced.

Proposed structure:

```text
src/components/factory_config/
├── factory_config.c
└── include/
    └── factory_config.h
```

Example:

```c
typedef struct
{
    uint64_t serial;

    char hw_version[16];

    char server_host[128];
    uint16_t server_port;

} factory_config_t;
```

API:

```c
esp_err_t factory_config_init(void);

const factory_config_t *factory_config_get(void);
```

The rest of the source code uses only this interface.

Example:

```c
const factory_config_t *cfg = factory_config_get();

printf("Serial: %llu\n", cfg->serial);
```

The concrete storage thus stays exchangeable.

Later, factory values could for example be loaded partly from:

- NVS
- eFuse
- encrypted NVS
- Secure Element
- DS Peripheral

without the application having to be adapted.

---

# 11. Certificates and keys

The firmware already uses device-specific TLS certificates and keys.

For series production these values should be generated and managed per device.

Example:

```text
production/
└── secrets/
    ├── FNT-000001/
    │   ├── client.crt
    │   ├── client.key
    │   └── hmac.key
    │
    ├── FNT-000002/
    │   ├── client.crt
    │   ├── client.key
    │   └── hmac.key
    │
    └── ...
```

Private keys should not be stored directly as plain text in `devices.json`.

Not recommended:

```json
{
  "client_key": "-----BEGIN PRIVATE KEY-----..."
}
```

Recommended:

```json
{
  "client_key": "secrets/FNT-000001/client.key"
}
```

Even better is to keep the actual secrets entirely outside the Git repository.

Example:

```text
fountainer_firmware/
production-data/
CA/
```

The JSON file then only contains references to the respective files.

---

# 12. Proposed project structure

```text
fountainer_firmware/
│
├── version.txt
├── platformio.ini
├── partitions.csv
│
├── production/
│   ├── devices.json
│   └── schema/
│       └── devices.schema.json
│
├── generated/
│   └── include/
│       └── build_info.h
│
├── tools/
│   ├── create_devices.py
│   ├── build_release.py
│   ├── build_device.py
│   ├── gen_build_info.py
│   ├── gen_factory_nvs.py
│   ├── flash_device.py
│   ├── verify_device.py
│   └── sign_firmware.py
│
└── dist/
```

Secrets can be kept outside the repository.

For example:

```text
../fountainer_production_secrets/
├── FNT-000001/
├── FNT-000002/
└── ...
```

---

# 13. Script `create_devices.py`

This script creates new device records.

Example:

```bash
python tools/create_devices.py \
    --count 20 \
    --batch 2026-08-A \
    --hw-revision HW1.0 \
    --server fountainer.example.com
```

Result:

```text
FNT-000001
FNT-000002
FNT-000003
...
FNT-000020
```

The script automatically extends:

```text
production/devices.json
```

In addition it can:

- assign serial numbers
- generate or request certificates
- generate HMAC keys
- assign HMAC key IDs
- set the production batch
- create secret directories
- validate data

## Safety checks

The script must check at least:

```text
serial number unique
record_id unique
certificate unique
HMAC key ID unique
server name present
hardware version present
mandatory fields present
no serial number already used
```

An existing record must never be overwritten silently.

---

# 14. Script `gen_build_info.py`

This script generates the build information.

Inputs:

```text
version.txt
Git commit
build time
build profile
```

Output:

```text
generated/include/build_info.h
```

Example:

```c
#ifndef FOUNTAINER_BUILD_INFO_H
#define FOUNTAINER_BUILD_INFO_H

#define FOUNTAINER_FW_VERSION        "4.34.0"
#define FOUNTAINER_BUILD_VERSION     1786651234567ULL
#define FOUNTAINER_BUILD_GIT_SHA     "d82bb91"
#define FOUNTAINER_BUILD_PROFILE     "production"

#endif
```

Optionally the following can be generated as well:

```c
#define FOUNTAINER_BUILD_DATE        "2026-08-13"
#define FOUNTAINER_BUILD_TIME        "20:45:00"
```

Firmware version, build version and Git commit should be sufficient for unique identification.

---

# 15. Release build

In addition to the device-related script there should be a script that produces the shared firmware build.

Example:

```bash
python tools/build_release.py
```

Sequence:

```text
1. Read version.txt

2. Check Git status

3. Determine Git commit

4. Generate build version

5. Generate build_info.h

6. Start PlatformIO production build

7. Sign firmware

8. Generate SHA256

9. Generate release manifest

10. Copy artifacts to dist/
```

Optionally a production build should be aborted if there are uncommitted changes.

Example:

```text
ERROR:
Working tree contains uncommitted changes.
Production build aborted.
```

This makes every series build uniquely reproducible later.

---

# 16. Script `build_device.py`

This script processes a selected device record.

Recommended usage:

```bash
python tools/build_device.py --serial FNT-000123
```

Alternatively:

```bash
python tools/build_device.py --device 123
```

The serial number is the better interface, however.

Sequence:

```text
1. Load devices.json

2. Look up device

3. Validate record

4. Load release information

5. Generate factory NVS data

6. Generate factory partition

7. Generate manufacturing manifest

8. Store artifacts in dist/
```

In the long term this script should not compile the complete firmware again.

It then only produces the device-specific production artifacts.

---

# 17. Interim solution for the existing code

Currently device-specific certificates are embedded in the firmware.

An implementation in two stages is therefore advisable.

## Stage 1

At first the existing certificate embedding is kept.

```text
devices.json
     │
     ▼
build_device.py --serial FNT-000123
     │
     ├── build_info.h
     ├── device_config.h
     ├── certs_gen.c
     │
     ▼
FNT-000123-firmware.bin
```

This allows the production database and the new build system to be introduced without making major changes to the TLS code right away.

## Stage 2

Afterwards the device-specific data are removed from the firmware binary.

```text
shared firmware.bin

+

FNT-000123 factory.bin
```

The firmware thereby becomes identical for all devices of the same release.

This is the preferred architecture in the long term.

---

# 18. Factory NVS generator

The script:

```text
tools/gen_factory_nvs.py
```

reads:

```text
production/devices.json
```

and first creates a temporary file:

```text
build/factory/FNT-000123.csv
```

Example:

```csv
key,type,encoding,value
device,namespace,,
serial,data,string,FNT-000123
hw_rev,data,string,HW1.0
server,data,string,fountainer.example.com
server_port,data,u16,8443
```

Certificates and keys are added as well.

From this file

```text
factory.bin
```

is then generated.

The temporary files should be deleted after the build, especially if they contain secrets.

---

# 19. Manufacturing manifest

A production manifest should be generated automatically for every device.

Example:

```text
dist/4.34.0/devices/FNT-000123/manufacturing_manifest.json
```

Content:

```json
{
  "serial": "FNT-000123",

  "firmware": {
    "version": "4.34.0",
    "build": 1786651234567,
    "git": "d82bb91"
  },

  "hardware": {
    "revision": "HW1.0"
  },

  "server": {
    "host": "fountainer.example.com",
    "port": 8443
  },

  "production": {
    "batch": "2026-08-A"
  },

  "images": {
    "firmware_sha256": "...",
    "factory_sha256": "..."
  }
}
```

This makes it possible to trace at any later time:

```text
Which firmware was written to this device?

Which build version was used?

Which Git commit was used?

Which hardware version does the device have?

Which server configuration was used ex works?

Which production batch does the device belong to?
```

---

# 20. Output directory

Recommended structure:

```text
dist/
└── 4.34.0/
    │
    ├── release/
    │   ├── firmware.bin
    │   ├── firmware.signed.bin
    │   ├── build_manifest.json
    │   └── sha256.txt
    │
    └── devices/
        │
        ├── FNT-000001/
        │   ├── factory.bin
        │   └── manufacturing_manifest.json
        │
        ├── FNT-000002/
        │   ├── factory.bin
        │   └── manufacturing_manifest.json
        │
        └── FNT-000003/
            ├── factory.bin
            └── manufacturing_manifest.json
```

Optionally a complete flash image can be generated in addition:

```text
fullflash.bin
```

A device could then be programmed completely in a single flash operation.

---

# 21. Production flashing

The production device is later programmed by a dedicated script.

Example:

```bash
python tools/flash_device.py \
    --serial FNT-000123 \
    --port COM7
```

Sequence:

```text
Connect device
     │
     ▼
Detect ESP32-S3
     │
     ▼
Load device record
     │
     ▼
Validate record
     │
     ▼
Write bootloader
     │
     ▼
Write partition table
     │
     ▼
Write firmware
     │
     ▼
Write factory partition
     │
     ▼
Restart device
     │
     ▼
Production test
     │
     ▼
PASS / FAIL
```

---

# 22. Production test

After flashing, the script should check the device automatically.

For example over USB/serial.

At least the following must be checked:

```text
Serial number
Hardware version
Firmware version
Build version

Factory data readable
Certificates present
Server domain correct
Server port correct

Wi-Fi initialisation possible
NVS functional

Firmware starts without reset loop
```

Optional:

```text
TLS connection
Server handshake
Datapoint communication
Basic sensor test
Relay output
Watchdog
OTA check
```

Only after a successful test does the device get the production status:

```text
PASS
```

---

# 23. Status of a device record

The record should have a production status.

Example:

```json
"manufacturing": {
  "batch": "2026-08-A",
  "status": "allocated"
}
```

Possible status values:

```text
allocated
provisioned
flashed
tested
passed
failed
shipped
retired
```

Example after successful production:

```json
"manufacturing": {
  "batch": "2026-08-A",
  "status": "passed",
  "firmware_version": "4.34.0",
  "build_version": 1786651234567
}
```

The JSON file can thus serve as a simple production database at the same time.

For larger quantities it can later be replaced by an SQLite or server database.

---

# 24. PlatformIO integration

PlatformIO stays responsible for the actual firmware build.

The production process, however, is controlled by the Python scripts.

Recommended:

```text
Python Production Script
        │
        ▼
generated files
        │
        ▼
PlatformIO
        │
        ▼
ESP-IDF Build
        │
        ▼
Post-Build Signing
```

The existing PlatformIO configuration should be extended by a clear production environment.

Example:

```ini
[env:esp32s3_prod]
platform = espressif32
framework = espidf
board = esp32-s3-devkitc-1

extra_scripts =
    pre:tools/platformio_prebuild.py
    post:tools/platformio_postbuild.py
```

Devices should not be set up as individual PlatformIO environments.

Not recommended:

```text
env:FNT000001
env:FNT000002
env:FNT000003
...
```

Recommended:

```text
env:esp32s3_prod
```

The device is selected outside PlatformIO via:

```bash
python tools/build_device.py --serial ...
```

---

# 25. Build reproducibility

Every production build should be documented unambiguously.

At least:

```text
Firmware Version
Build Version
Git Commit
PlatformIO Environment
ESP-IDF Version
Build Profile
Firmware SHA256
```

Example `build_manifest.json`:

```json
{
  "firmware_version": "4.34.0",
  "build_version": 1786651234567,
  "git_commit": "d82bb91",

  "environment": "esp32s3_prod",

  "firmware": {
    "file": "firmware.signed.bin",
    "sha256": "..."
  }
}
```

Optionally tool versions can be stored as well.

Example:

```json
"toolchain": {
  "platformio": "...",
  "esp_idf": "5.5",
  "python": "..."
}
```

---

# 26. Git rules

Generated and secret files should not be checked into Git.

Example `.gitignore`:

```gitignore
# Generated build files
generated/
dist/
build/

# Production secrets
production/secrets/

# Temporary factory data
*.factory.csv
*.factory.bin
```

Whether `devices.json` itself is stored in the repository depends on which data it contains.

If the file contains only harmless production metadata, it can be versioned.

If it contains sensitive information, it should also live outside the repository.

---

# 27. Security rules

The following rules should apply to series production:

1. Never store private keys directly in the source code.
2. Never check private keys into Git.
3. Never check HMAC keys into Git.
4. Production scripts must not overwrite existing serial numbers.
5. Production builds should only be created from a defined Git commit.
6. Every generated binary gets a SHA256 hash.
7. Every device gets a manufacturing manifest.
8. Production operations must be logged as PASS or FAIL.
9. Temporary files with secrets are deleted after use.
10. Irreversible eFuse steps are handled separately from the normal build/flash process.

---

# 28. Recommended overall workflow

## Step 1 – Set the firmware version

```bash
cat version.txt
```

Example:

```text
4.34.0
```

---

## Step 2 – Build the release

```bash
python tools/build_release.py
```

Result:

```text
dist/4.34.0/release/
```

with:

```text
firmware.signed.bin
build_manifest.json
sha256.txt
```

---

## Step 3 – Create new devices

```bash
python tools/create_devices.py \
    --count 20 \
    --batch 2026-08-A \
    --hw-revision HW1.0 \
    --server fountainer.example.com
```

---

## Step 4 – Provision the device

```bash
python tools/build_device.py \
    --serial FNT-000123
```

Result:

```text
dist/4.34.0/devices/FNT-000123/
```

---

## Step 5 – Flash the device

```bash
python tools/flash_device.py \
    --serial FNT-000123 \
    --port COM7
```

---

## Step 6 – Verify the device

Automatically or separately:

```bash
python tools/verify_device.py \
    --serial FNT-000123 \
    --port COM7
```

Result:

```text
PASS
```

or:

```text
FAIL
```

---

# 29. Long-term goal

In the end the complete production process should look like this:

```text
                    RELEASE
                       │
                       ▼
              version.txt = 4.34.0
                       │
                       ▼
                build_release.py
                       │
                       ▼
               shared firmware.bin
                       │
                       │
              PRODUCTION DATABASE
                       │
          ┌────────────┼────────────┐
          ▼            ▼            ▼
     FNT-000001   FNT-000002   FNT-000003
          │            │            │
          ▼            ▼            ▼
     factory.bin  factory.bin  factory.bin
          │            │            │
          ▼            ▼            ▼
        FLASH        FLASH        FLASH
          │            │            │
          ▼            ▼            ▼
         TEST         TEST         TEST
          │            │            │
          ▼            ▼            ▼
         PASS         PASS         PASS
```

---

# 30. Recommended implementation in phases

## Phase 1 – Production database

Introduce:

```text
production/devices.json
tools/create_devices.py
```

At first, serial number, hardware version, server data and security file paths are managed.

---

## Phase 2 – Build information

Extend the existing `gen_build_info.py`.

Generate:

```text
generated/include/build_info.h
```

with:

```text
Firmware Version
Build Version
Git Commit
Build Profile
```

---

## Phase 3 – Device-related build orchestrator

Introduce:

```text
tools/build_device.py
```

Call:

```bash
python tools/build_device.py --serial FNT-000123
```

In this phase certificates can at first still be embedded in the firmware as before.

---

## Phase 4 – Factory partition

Introduce a dedicated:

```text
factory
```

NVS partition.

Device-specific values are removed from the firmware binary and moved to:

```text
factory.bin
```

From this point on, one firmware binary can be used for all devices of the same release.

---

## Phase 5 – Production station

Introduce:

```text
tools/flash_device.py
tools/verify_device.py
```

These scripts handle:

```text
Flashing
Readback
Validation
Functional test
PASS/FAIL
Manufacturing manifest
```

---

# 31. Most important architecture decision

The most important separation is:

```text
Firmware release
        ≠
Device identity
```

The firmware version describes the software.

The build version describes a concrete build of this software.

The serial number describes the physical device.

Factory data describe the individual configuration and security identity of the device.

These pieces of information should not be mixed unnecessarily.

This makes series production:

- reproducible
- scalable
- traceable
- OTA-friendly
- more secure
- easier to automate

and the existing Fountainer code can be moved to this structure step by step without completely rebuilding the existing firmware architecture.
