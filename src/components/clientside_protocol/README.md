# clientside_protocol — ESP32-S3 Client-Framework (Fountain v2.2)

Wiederverwendbare **ESP-IDF-Komponente**: WLAN-WebSocket-Client für das Fountain v2.2
Protokoll mit TLS (CA-Pinning), Bearer-Token, HMAC-Nachrichten-Authentisierung
(scope=`control`), Datenpunkt-Reports und Kommando-Dispatch — als FreeRTOS-Task.

Self-contained: die Anbindung an Anwendung/`data_store`/`command` erfolgt über
**Callbacks**, nicht über harte Abhängigkeiten.

## Module

| Datei | Aufgabe | Host-testbar |
|-------|---------|:------------:|
| `fountain_msgs.{h,c}` *(generiert)* | Message-Layer (Build/Parse, Meta) | ✓ |
| `fp_auth.{h,c}` | kanonischer Körper, HMAC-SHA256 (mbedTLS), sign/verify, Anti-Replay | ✓ |
| `fp_envelope.{h,c}` | Body ↔ vollständige Wire-Nachricht | ✓ |
| `fp_session.{h,c}` | Handshake/Aushandlung, Auth, Dispatch, Antworten | ✓ |
| `fp_ws.{h,c}` | `esp_websocket_client`-Wrapper (wss, CA, Bearer) | ✓ (mit Mocks) |
| `fp_task.c` | FreeRTOS-Task, Timer, `fountain_proto_start()` (API in `fountain_proto.h`) | ✓ (mit Mocks) |

Der Message-Layer wird aus `fountain_proto_schema/schema.py` generiert
(`python3 generate.py`) — nicht von Hand editieren.

## Einbinden (ESP-IDF)

Komponente ins Projekt legen (z.B. als `components/clientside_protocol`). Der
Component-Manager zieht `esp_websocket_client` (siehe `idf_component.yml`).
`json` (cJSON) und `mbedtls` sind Teil von ESP-IDF.

## Verwendung

```c
#include "fountain_proto.h"

static void fill_snapshot(cJSON *dp, const cJSON *names, void *u) {
    cJSON_AddNumberToObject(dp, "Fon_Current_Pressure", aktueller_druck());
    cJSON_AddNumberToObject(dp, "Fon_Current_State", aktueller_state());
    /* ... oder generisch aus data_store: dp_report_full(dp) ... */
}
static void on_command(const cJSON *m, cJSON *res, void *u) {
    /* command auf data_store/command-Modul mappen, dann: */
    cJSON_AddStringToObject(res, "status", "applied");
}
static void on_dp_write(const cJSON *dp, cJSON *res, void *u) {
    /* z.B. dp_write_batch(dp, errors) aufrufen */
    cJSON_AddStringToObject(res, "status", "applied");
}

void app_start_proto(void) {
    static const uint8_t key[32] = { /* aus NVS/eFuse */ };
    static fp_config_t cfg = {
        .server_host = "server.example.com", .server_port = 443, .server_path = "/ws",
        .ca_pem = SERVER_CA_PEM,
        .device_id = "esp32-a1b2c3d4e5f6", .serial = "000001C0C01FA82A",
        .bearer_token = "…", .auth_kid = "1",
        .auth_key = key, .auth_key_len = 32,
        .fw_version = "2.0.0", .hw_rev = "rev-c",
        .heartbeat_s = 30, .report_s = 10,
        .fill_snapshot = fill_snapshot, .on_command = on_command,
        .on_dp_write = on_dp_write,
    };
    fountain_proto_start(&cfg);   /* WLAN muss separat aufgebaut sein */
}
```

Proaktiver Alert: `fountain_proto_alert_send("dry_run", "fault", "Fon_Current_Pressure", 0.05, 0.1, "…")`.

## Anbindung an das bestehende Framework

- **Datenpunkte:** `fill_snapshot` mit `dp_report_full()`/`dp_read_into()` aus
  `datapoint_organisation/datapoints.h` füllen; `on_dp_write` ruft `dp_write_batch()`.
- **Kommandos:** `on_command` mappt auf `command_protocol_map()` + `command_execute()`.
- **WLAN:** über das vorhandene `wlan_com` herstellen; danach `fountain_proto_start()`.

## Auth & Tests

HMAC-Berechnung: `fountain_proto_schema/AUTH-CONTRACT.md` (goldener Vektor). Die
Host-Tests (neun Schritte, auch Negativpfade, Speichermangel und `fp_ws`/`fp_task`
gegen Mocks) laufen mit `test/host/run_host_tests.sh` — siehe `test/host/README.md`.
