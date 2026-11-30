# Measurement Log: Scripting / RAM Headroom

Device: devkit FNT-000002 (`esp32-441bf6cef784`, 192.168.1.101), env `esp32s3_test`.
Measured via the local maintenance access (`local_maintenance_client.py --read …`),
unless noted otherwise with ONE open local WSS session (the measurement
itself) and a running cloud session. Heap values in bytes.

| Date | Build | Step | free (1 sess.) | Min since boot | Largest | Min stack | Log_Next_Seq / uptime | Log_Dropped | Remark |
|---|---|---|---|---|---|---|---|---|---|
| 2026-11-08 | 4.40.2 -Og | M0 baseline | 63 828 | 35 372 | 31 744 | 1 192 | 6 854 / 1 296 s (5.3/s) | 6 008 | log flood, devkit without sensors |
| 2026-11-09 | 4.41.0 -Og | M0b + web UI | 48 228 | 22 772 | 31 744 | 1 192 | 652 / 111 s | — | web UI :80 active, script activated |
| 2026-11-09 | 4.41.0 -Og | M1a after RAM measures 1–5 | 79 696 | 59 220 | 31 744 | 1 196 | 71 / 111 s (0.64/s) | 0 | statics 112.5 -> 82.0 kB; console 128 lines/90 s instead of 15/s; self-test 53/53 |
| 2026-11-09 | 4.41.0 -Os | M1 after RAM measures 1–9 | 116 208 | 95 340 | 62 464 | 1 236 | 93 / 191 s (0.49/s) | 0 | sdkconfig: -Os, WIFI_IRAM_OPT/RX_IRAM_OPT off, RX 6/16, TX 16, IPv6/SoftAP off; .iram0.text 95.1 -> 68.6 kB, .bss+.data 82.0 -> 79.6 kB; web UI functional test 401/403/200/413 ok, cloud session ok; main task stack 3584 -> 8192 (stack overflow in the self-test under -Os, the stack is freed after app_main) |

| 2026-11-09 | 4.42.0 -Os | M2 engine compiled in, arena 48 kB static, script stopped | 65 848 | 39 320 | 31 744 | 1 080 | — | — | statics 79.6 -> 129.1 kB (arena 48 kB); flash 940 kB -> 1 080 kB (Duktape ~140 kB) |
| 2026-11-09 | 4.42.0 -Os | M3 engine active, 235 B script (dp.get, log) | 48 788 | 31 120 | 28 672 | — | — | — | task stack 16 kB; arena used ~3.5 kB (free 45 056 / 49 152), tick max 2 ms |
| 2026-11-09 | 4.42.0 -Os | M4 3.7 kB script, **arena 32 kB / stack 12 kB** (final state) | 69 408 active / 82 816 stopped | 47 984 | 31 744 | 1 232 | — | — | arena used 17.4 kB, peak 21.4 kB (compiling), stack free 6 140 / 12 288, tick max 8 ms; empty heap 3.5 kB |

| 2026-11-09 | 4.44.0 -Os | M7 OTA 4.43.0 → 4.44.0 from the sandbox with the script **active** (pressure_logger.js) | 89 228 (after reboot, script stopped) | 71 344 | 38 912 | — | — | — | sandbox events: offered 11:27:01, downloading, applied 11:27:18 (17 s for 1 077 248 B), reboot, device reports in with 4.44.0 (the trial config rolled back to the lab server as intended, because the OTA reboot came before the 120 s confirmation). Script: engine stopped by the OTA hold, STOPPED after reboot (active flag kept), size/CRC unchanged (NVS stage, partition not yet in the table). Heap free 80.5 → 89.2 kB compared to 4.43.0 (factory PEMs no longer static) |

| 2026-11-09 | 4.44.0 -Os | M6 triple load: cloud (lab server) + local WSS session + web UI polling (2 requests/s, 60 s), script active (4 947 B on the partition) | 72 988 … 73 300 | 52 848 (since boot incl. self-test) | 31 744 | — | — | — | script arena free 27 728 / min 25 748 (4.9 kB script, mostly comments), stack free 6 148, tick max 1 ms; web polling changes the free heap by only ~0.3 kB; after the USB flash (partition table) the 853 B script was migrated from NVS to the partition (size/CRC equal, `max` 16384) |
| 2026-11-09 | 4.44.0 -Os | M8 soak run 60 min: cloud (lab server) + local WSS session (`devtest.py soak`, dp_read every 30 s, set_state every 5 min), script active (4 947 B) | 70 380 … 73 560 | 40 328 | — | — | — | — | 120 measurement points, 0 reconnects, 0 WD reboots, uptime 3 635 s; pump in SENSOR fault (devkit without sensor), set_state On 12x `not_permitted` as expected. The minimum of 40 328 coincided with two REJECTED second local connections (11:42–11:44, LOCAL_SERVER_MAX_CLIENTS 1): the TLS handshake of a connection that is then closed for lack of a slot briefly costs ≈ 20 kB — before/after min 60 764; unrelated to scripting |
| 2026-11-09 | 4.44.0 -Os | M9 pump test DRIVEN BY THE SCRIPT (`examples/scripts/pump_scenarios.js`, 6 414 B, 11 scenarios of the firmware self-test via Fon_Pressure_Manual/_Value + Fon_Pump_Command, 12:58–13:26) | 72 220 | 60 364 | 31 744 | — | — | — | **11 PASS, 0 FAIL** (normal, fault3-dead DRY_RUN t=31, pipebreak CRITICAL_LOW t=26, hand HAND without fault, tank DRY_RUN t=43 [finding], overpressure no start, manual-timed, manual-unlim MAX_RUNTIME t=60, fault1-lowflow MAX_RUNTIME t=60, fault2-drop 3 starts -> TOO_MANY_STARTS t=202, leak 3 starts -> TOO_MANY_STARTS t=423). Script: 1 678 ticks, arena free 16 048 / min 12 832 (peak 19.9 kB on-target; host mock 28.6 kB), stack free 5 872, tick max 88 ms during the run, 318 ms in the final tick (6 NVS writes — flash dominates the tick duration, the exec timeout counts bytecodes). 8 282 pressure writes, 0 crashes; thresholds/config restored exactly to the device values at the end (min 5.0 / max 6.5 / alarm 0.2/9.5 / starts 10 / MaxOn 240). Runs 1+2 (12:41, 12:47) aborted: the Off command restarts the minimum off time (+15 s start delay), and the devkit thresholds were not at default (immediate AUTO start at 3.6 bar) — both taken into account in the script (Scripting.md §11) |

Host reference values (test_script_engine, 64-bit allocator mock): empty heap 3 968 B,
302 B script 2 662 B after loading, 2 390 B after 100 ticks + GC (no leak).
Rule of thumb: arena peak ≈ 3.5 kB + 4.5 × script size → 4 kB script ≈ 22 kB,
32 kB arena with ~10 kB reserve. M5 (10 kB script) is dropped with
SCRIPT_MAX_BYTES 4096 (NVS stage); with the script partition (4.44.0, store up to 16 kB)
the arena remains the limiting factor (≈ 6 kB of source). M7 see table; M6 and the soak run are listed in the table as well.

Interim result for RAM headroom (M0b → M1): free heap **48.2 → 116.2 kB (+68 kB)**, min since
boot 22.8 → 95.3 kB, largest 31.7 → 62.5 kB. Acceptance criterion "≥ +50 kB" met;
OTA from the sandbox (M7) and the 60 min soak run (M8) were completed on 2026-11-09, see table.
