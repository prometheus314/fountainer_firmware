# Update process (OTA) — Fountainer firmware

As of v4.22.1 (2026-07-09). Describes the complete path of a firmware
update from the build to the activated boot slot — in particular **how the
ESP32-S3 downloads the update**. All steps have been verified live on the
testbed (including the negative tests in §7).

## 1. Overview / roles

```text
Build host                           Linux server (VM, 192.168.1.12)      ESP32-S3 (192.168.1.51)
─────────────────────────            ────────────────────────────────     ───────────────────────
version.txt -> build (PlatformIO)    FIRMWARE_UPDATES/ (FirmwareStore)    ota_check on (re)connect
RSA signature (post-build script)--> fountain-X.Y.Z.bin                -> ota_available (signed)
verify + staging (copy)              wss :8443 (mTLS) + https :8080   <-- download esp_https_ota
                                     ota_status logging                  sha256 & RSA verify -> reboot
```

Sources involved: `tools/sign_firmware.py`, `flash.sh`,
`src/network/ota_task.c`, `src/network/task_com.c`,
`src/components/clientside_protocol/` (protocol), on the server side
`server/ota.py` (FirmwareStore), `server/app.py` (`_on_ota_check`),
`server/http_firmware.py` (https delivery).

## 2. Build & signing (build host)

1. **Set the version**: `echo "4.23.0" > version.txt` — the version ends up in
   the ESP-IDF app descriptor of the image (offset 48, 32 bytes).
2. **Build**: `pio run -e esp32s3_ota` (identical to `esp32s3`; separate
   build directory for OTA artefacts).
3. **Sign (automatic)**: `tools/sign_firmware.py` is attached to
   `firmware.bin` as a post-build action and replaces it in place with the
   signed version:
   `espsecure.py sign_data --version 2 --keyfile ../CA/ota_signing/ota_signing_key.pem`
   (RSA-3072 signature block, "Signed App Verification without Secure Boot" —
   NO eFuses, fully reversible).
4. **⚠ Stale build pitfall**: an incremental build does not always pick up a
   version.txt change. Always check the EMBEDDED version
   (`flash.sh` does this automatically):
   ```bash
   dd if=.pio/build/esp32s3_ota/firmware.bin bs=1 skip=48 count=32 | tr -d '\0'
   # if it differs: pio run -e esp32s3_ota -t clean && build again
   ```
5. **Check the signature**:
   ```bash
   espsecure.py verify_signature --version 2 \
       --keyfile ../CA/ota_signing/ota_signing_key.pem firmware.bin
   ```

## 3. Staging on the server

```bash
cp .pio/build/esp32s3_ota/firmware.bin \
   ../fountainer_server/FIRMWARE_UPDATES/fountain-4.23.0.bin
```

The `FirmwareStore` scans the directory on every request: version from the
file name (`fountain-<semver>.bin`), plus size and **sha256** of the image.
No server restart needed.

## 4. Update offer (protocol, server → ESP)

- The ESP sends **`ota_check` exactly once per (re)connect** — right after
  the accepted `hello_ack` (the message also serves as the signed
  session proof, seq=1). It contains `current_version`.
- The server compares semantically (`FirmwareStore.newer_than`):
  - no newer file → **`ota_none`** (unsigned) → operation starts normally.
  - newer file → **`ota_available`** — SIGNED (HMAC, scope=control) and
    thus the **attested manifest** of the update:
    ```json
    { "version": "4.23.0",
      "url": "https://192.168.1.12:8080/fountain-4.23.0.bin",
      "size": 1234567,
      "sha256": "<hex>" }
    ```
- **Triggering an update while a session is running**: since `ota_check` only
  happens on connect, send the (signed) `reboot` command once after staging
  — the ESP reconnects and pulls the update:
  ```bash
  curl -b ck.txt -H "Content-Type: application/json" \
       -d '{"device_id":"esp32-…","command":"reboot"}' \
       http://192.168.1.12:8010/api/command
  ```

## 5. Download on the ESP32-S3 (core of the process)

Flow in `src/network/ota_task.c`; triggered by the protocol callback
`on_ota` (only after SUCCESSFUL signature verification of the `ota_available`
message in the protocol component):

1. **Job copy + own task**: `ota_start()` copies url/version/size/sha256
   from the message (it is gone afterwards) and starts the one-shot
   `ota_run` task — the WebSocket task is NEVER blocked. In addition,
   `power_mgmt_activity_note()` keeps the system in HIGH mode (160 MHz, no
   modem sleep) for the maximum download rate.
2. **HTTPS client with mTLS**: the download uses `esp_https_ota` (advanced
   API) on top of `esp_http_client` with
   - `cert_pem` = own root CA (**CA pinning** — only our server),
   - `client_cert_pem`/`client_key_pem` = device certificate (**the server
     requires a client certificate**, strangers do not get the binary),
   - 30 s timeout. (Unprovisioned = NULL fields → plain-text http fallback
     for development only.)
3. **Streaming into the inactive slot**: `esp_https_ota_begin()` opens the
   connection and automatically selects the INACTIVE app partition
   (`ota_0`/`ota_1`, 7.5 MB each — the running firmware stays untouched).
   Then a loop of `esp_https_ota_perform()` streams the image in
   chunks straight into flash; the progress (`ota_status downloading`,
   percent from `get_image_len_read`/`get_image_size`) goes to the server in
   parallel over the existing WebSocket session. A `dp_read` DURING the
   download keeps working (TX queue architecture).
4. **Completeness**: `esp_https_ota_is_complete_data_received()` — on
   abort/loss: `abort()` (the slot is NOT activated), `ota_status
   failed/download_failed`.
5. **sha256 attestation**: BEFORE activation, `ota_verify_sha256()` reads
   the freshly written slot back in 4 KB blocks and compares it with
   the **server-attested** hash from the signed manifest. Mismatch →
   `abort()` + `ota_status failed/sha256_mismatch`. (Only this step
   turns transport integrity into real authenticity of the FILE.)
6. **RSA signature verification + activation**: `esp_https_ota_finish()`
   verifies the RSA-3072 signature block of the image (bootloader
   configuration `SECURE_SIGNED_APPS_NO_SECURE_BOOT` + `…ON_UPDATE`) and only
   on success writes the new boot slot to the `otadata` partition. An
   unsigned or wrongly signed image ends here as `finish_failed` — the device
   keeps running unchanged.
7. **Reboot**: `ota_status applied` (100 %) is sent, 500 ms wait
   so that the frame leaves the device, then a **clean Wi-Fi teardown**
   (`wlan_com_teardown_for_reboot`: protected deauth + waiting for
   STA_DISCONNECTED — otherwise the AP keeps the 802.11w association and
   refuses the re-login for minutes) and `esp_restart()`.
8. **After boot**: the new slot starts; on reconnect `ota_check` reports
   the new version → `ota_none`. All phases additionally show up
   as events (`EVT_OTA_STARTED/APPLIED/FAILED/
   REJECTED_UNSIGNED`) and structured log records (module `ota`) that the
   server collects via `log_read`.

**Note on datapoints**: if an update increments `DP_CFG_VERSION` (NVS
schema), all RW/NVS datapoints are re-seeded from the network.json defaults
on first boot — back up the runtime configuration beforehand if needed.

## 6. Failure cases (behaviour per phase)

| Phase | Failure | Behaviour |
|---|---|---|
| begin | connection/TLS | `ota_status failed/begin_failed`; device keeps running |
| download | abort/short | `abort()` → slot inactive, `download_failed` |
| sha256 | mismatch | `abort()` → slot inactive, `sha256_mismatch` |
| finish | signature invalid | `finish_failed` + `EVT_OTA_REJECTED_UNSIGNED`; slot inactive |
| any | — | ERROR record in the log ring (flash tier: persisted) |

A failed OTA therefore NEVER leaves a partially active system behind — the
running firmware stays bootable, a new offer comes on the next
connect.

## 7. Security chain (three layers, negative-tested live)

1. **Transport**: wss/https with mTLS (CA pinning + mandatory client
   certificate) — test: without a client certificate the server refuses.
2. **Manifest**: `ota_available` is HMAC-signed (scope=control) and
   attests url+size+**sha256** — a tampered binary fails the
   hash comparison BEFORE activation.
3. **Image**: RSA-3072 signature block, verified by the running app in
   `finish()` — test: unsigned image → `finish_failed`, no slot switch.

## 8. Limits of OTA / USB fallback

- **Not changeable via OTA**: bootloader and **partition table** (which is
  why the logstore partition was a USB milestone). Procedure for that:
  erase `otadata` (region 0xf000/0x2000, so that ota_0 boots) and
  `pio run -e esp32s3 -t upload` — if the new partition lies BEHIND the
  unchanged slots, even the NVS configuration is preserved.
- **USB initial flash/emergency**: `./flash.sh` (builds, checks the embedded
  version, flashes everything). Always call esptool via the full path
  `~/.platformio/packages/tool-esptoolpy/esptool.py`
  (`python -m esptool` does not exist in the penv).

## 9. Quick reference: complete update in 5 commands

```bash
cd fountainer_firmware
echo "4.23.0" > version.txt
pio run -e esp32s3_ota                       # builds + signs (post script)
dd if=.pio/build/esp32s3_ota/firmware.bin bs=1 skip=48 count=32 | tr -d '\0'  # must show 4.23.0!
cp .pio/build/esp32s3_ota/firmware.bin ../fountainer_server/FIRMWARE_UPDATES/fountain-4.23.0.bin
# then send the reboot command via web UI/API -> the device pulls the update on reconnect
```
