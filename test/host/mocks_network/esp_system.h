// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: esp_restart() is recorded and leaves the running mock task
 * (see mock_net.h). */
#pragma once
#include "../mocks/esp_system.h"

void esp_restart(void);
