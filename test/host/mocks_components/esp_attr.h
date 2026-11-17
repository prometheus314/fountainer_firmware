// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: section attributes are no-ops. An RTC_NOINIT variable is a
 * plain static on the host, so it survives a simulated soft reset (a second
 * init call) exactly like RTC memory does on the target.
 */
#pragma once

#define RTC_NOINIT_ATTR
#define IRAM_ATTR
