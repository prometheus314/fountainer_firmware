# Deployment and Operation

How an image gets onto the device. Versioning and release flow in
detail: [Development.md](Development.md) §4.

## Flashing via USB

For initial commissioning and recovery:

```bash
./flash.sh                 # builds env esp32s3 with version guard, flashes, starts the monitor
pio run -e esp32s3 -t upload --upload-port /dev/ttyUSB0   # flash only
pio device monitor -b 115200
```

Changes to `partitions.csv` (e.g. `logstore`, `factory`, `script`)
are only possible via USB, not via OTA. Pin assignment and calibration:
[Hardware.md](Hardware.md).

## OTA update

```bash
./build.sh --no-hw                               # -> binary/fountain-<version>.bin
./OTA_update.sh binary/fountain-<version>.bin    # copies to ../fountainer_server/FIRMWARE_UPDATES/
```

Flow on the device:

1. **Offer** – after every (re)connect the device sends `ota_check`; the
   server replies `ota_none` or with a signed `ota_available`
   (version, URL, size, SHA-256). A `reboot` command triggers the
   check immediately.
2. **Link gate** – in link state POOR the device declines
   (`link_poor`); the server offers again on the next connect.
3. **Download** – HTTPS with CA pinning and client certificate into the
   inactive slot (`ota_0`/`ota_1`, 7.5 MB each).
4. **Verify before activating** – SHA-256 of the partition against the
   manifest and RSA-3072 signature of the image. Error -> abort, the old
   slot stays active.
5. **Activate** – switch `otadata`, `ota_status: applied`, clean
   Wi-Fi shutdown, restart.

A power loss before step 5 leaves the device on the old slot. An
interrupted download is not resumed but started again.

## Remote network configuration

Write the `Network_*` datapoints and trigger a trial reboot with
`Network_Save = 4`: the new configuration only stays if a server session
is established within 120 s, otherwise there is an automatic rollback
to `Backup_*`. Details: [Robustness.md](Robustness.md).

## Series production

One signed release image for all devices; the per-device identity
(serial number, `device_id = esp32-<wifi-sta-mac>`, certificate,
HMAC key) is stored in the `factory` partition.

```bash
python3 tools/create_devices.py --batch <batch> --mac 02:00:00:00:00:01 --server <server-host>
python3 tools/build_release.py  --env esp32s3_prod
python3 tools/build_device.py   --serial FNT-XXXXXX
python3 tools/flash_device.py   --serial FNT-XXXXXX --port /dev/ttyUSB0
python3 tools/verify_device.py  --serial FNT-XXXXXX --port /dev/ttyUSB0
python3 tools/register_server_devices.py --serial FNT-XXXXXX
```

The device list is in `production/devices.json` (git-ignored, it carries the
bearer tokens; template: `production/devices.example.json`), the secrets are kept
outside the repository. Serial numbers are never reused, existing entries
never overwritten. Without a factory partition the firmware uses a
compiled-in lab identity. PKI: [Certificates.md](Certificates.md).

## Security in operation

| Mechanism | Status |
|---|---|
| WSS with mTLS (CA pinning, device certificate) | active when certificates are embedded or present in the factory partition; otherwise `ws://` (lab) |
| Bearer token on the WebSocket upgrade | active |
| HMAC-SHA256 for control messages, replay protection | active |
| Signed OTA images (RSA-3072, software verification) | active |
| Secure Boot v2, flash encryption | prepared (images in Secure Boot v2 format), eFuses deliberately not burned |

## Local access

- **Maintenance access:** WSS server on port 4443 (mTLS, same CA), same
  protocol as to the server; the counterpart is the maintenance client in the server repo.
- **Web UI:** HTTP on port 80 with basic auth (`Web_User`/`Web_Password`),
  edit and activate the script: [WebUI.md](WebUI.md).
- **CANopen:** optional slave on the CAN bus: [CANopen.md](CANopen.md).
