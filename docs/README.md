# docs — Fountainer Firmware

Index of the project documentation. The firmware version is in
[`../version.txt`](../version.txt); documents state their review date where
it matters.

## Getting started

| Document | Content |
|---|---|
| [INSTALL.md](INSTALL.md) | Toolchain, dependencies, secret placeholders, building, out-of-tree build |
| [DEPLOYMENT.md](DEPLOYMENT.md) | Flashing via USB, OTA flow, remote network configuration, series production, security status |
| [TESTS.md](TESTS.md) | Host tests, on-target self-test, pressure simulator, what runs automatically and when |
| [ORIENTATION.md](ORIENTATION.md) | Directory structure, tasks, entry points, typical changes |
| [architecture/](architecture/) | C4 model (`workspace.dsl`) and rendered diagrams (`images/`) |

## Reference

| Document | Content |
|---|---|
| [Protocol_Reference.md](Protocol_Reference.md) | Fountain v2.2: envelope, messages, session flow, HMAC details. |
| [Datapoints.md](Datapoints.md) | X-macro datapoint engine, report triggers, atomic writes, complete catalogue with NVS ids. |
| [Robustness.md](Robustness.md) | Watchdog cascade, link score and Wi-Fi backoff, trial reboot, power management, logging. |
| [Development.md](Development.md) | Build scripts, versioning and the stale-build trap, release flow, host tests, conventions. |
| [Hardware.md](Hardware.md) | Pin assignment, pressure sensor and calibration, relay, status LEDs, CAN, flash layout. |
| [Scripting.md](Scripting.md) | JavaScript scripting: Duktape, JS API, script store, `Script_Command`, tests, vendoring. |
| [WebUI.md](WebUI.md) | Local HTTP page (port 80): basic auth, lockout, HTTP API, tests. |
| [CANopen.md](CANopen.md) | CANopen slave: object dictionary (datapoints from 0x2000), PDOs, EMCY; EDS in [canopen/](canopen/). |

## Project documents

| Document | Content |
|---|---|
| [Project_Overview.md](Project_Overview.md) | Overall overview: purpose, architecture, features, build/deploy workflow, outlook. |
| [Certificates.md](Certificates.md) | PKI (CA, server, devices, OTA signature), issuing and rotating. |
| [Hardening_Tests_2026-07-10.md](Hardening_Tests_2026-07-10.md) | Fault injection on the real device: Wi-Fi loss, power loss during update, tampered image. |
| [Scripting_Measurements.md](Scripting_Measurements.md) | Memory and load measurements for scripting. |

## Further sources in the repository

- [`design/`](design/) – historical design documents; code comments
  refer to them.
- [`../test/host/README.md`](../test/host/README.md) – host tests in detail.
- [`../simulator/README.md`](../simulator/README.md) – pressure simulator.
- [`../src/components/clientside_protocol/README.md`](../src/components/clientside_protocol/README.md) – protocol component.
