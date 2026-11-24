// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * script_proto — the protocol commands `script_put` and `script_get`
 * (DOKU/Scripting.md §10, Protocol_Reference.md). Both ride on the signed
 * `command` message, so cloud and local server share one entry point via
 * task_com_apply_command. script_put assembles the chunks (script_chunks)
 * and stages the complete body for Script_Command 1 (save); script_get
 * hands the stored script out chunk by chunk.
 *
 * Callers: task_com_apply_command, selftest, host tests
 * (test/host/scripting/test_script_proto.c).
 */
#pragma once

#include <stdbool.h>
#include "cJSON.h"

/* Called once from scripting_init (mutex for the assembler state). */
bool script_proto_init(void);

/* Handle `cmd` when it is script_put or script_get: fills result_out
 * ("status" applied/rejected + fields, see the .c header) and returns true.
 * Returns false for every other command (result_out untouched). */
bool script_proto_command(const char *cmd, const cJSON *msg, cJSON *result_out);

/* Drop an open transfer (Script_Command 3 reset, tests). */
void script_proto_abort(void);
