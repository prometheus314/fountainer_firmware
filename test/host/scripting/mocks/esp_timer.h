// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test-Mock (scripting): steuerbare Uhr, die bei JEDEM Ablesen um
 * g_mock_time_step_us weiterlaeuft — damit laesst sich der Exec-Timeout der
 * Engine (Duktape fragt die Uhr aus dem Interrupt-Zaehler heraus ab) mit
 * einer Endlosschleife provozieren. Schritt 0 = stehende Uhr. */
#pragma once
#include <stdint.h>
extern int64_t g_mock_time_us;
extern int64_t g_mock_time_step_us;
int64_t esp_timer_get_time(void);
