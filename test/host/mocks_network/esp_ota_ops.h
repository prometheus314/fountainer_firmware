// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-test mock: next update partition (NULL when the test says so). */
#pragma once
#include "esp_partition.h"

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start);
