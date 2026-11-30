// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * web_ui — plain-HTTP maintenance page on the device (docs/WebUI.md).
 *
 * http://<device-ip>/  — heading, textarea with the script, three buttons
 * (Speichern / Aktivieren / Zuruecksetzen) and a status line. Every request
 * passes the Basic-Auth gate fed by Web_User/Web_Password; the buttons map
 * onto the Script_Command datapoint, so the protocol can trigger the same
 * actions. Runs on a SECOND esp_http_server instance (the 4443 instance is
 * mTLS-only and unreachable for browsers); the server lives in httpd's own
 * task (prio 3, 6 KB stack).
 *
 * Life cycle: web_ui_init() once at boot; the instance starts/stops with
 * WLAN (EVT_WLAN_CONNECTED/DISCONNECTED) and Web_Enabled (EVT_DP_WRITTEN).
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "script_store.h"   /* SCRIPT_MAX_BYTES */

#define WEB_UI_PORT        80
#define WEB_UI_CTRL_PORT   32770      /* 32768 = cloud default, 32769 = local_server */
#define WEB_UI_TASK_STACK  6144
#define WEB_UI_TASK_PRIO   3
#define WEB_UI_MAX_BODY    SCRIPT_MAX_BYTES

/* One-time setup; `wlan_up` is the current link state (main knows it). */
esp_err_t web_ui_init(bool wlan_up);
