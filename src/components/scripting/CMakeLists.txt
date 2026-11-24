# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Scripting (DOKU/Scripting.md): script store (NVS-blob tier), command/state
# logic behind Script_Command, and the JavaScript engine — vendored Duktape
# 2.7.0 (duktape/, MIT; regenerated only via tools/vendor_duktape.sh) on a
# static multi_heap arena, driven by its own FreeRTOS task (script_runner).
# script_store.c, scripting.c, script_engine.c, js_binding.c, script_chunks.c
# (Base64 + chunk assembler) and script_proto.c (script_put/script_get) are
# host-tested in test/host/scripting/ (the runner is replaced by a mock there).
idf_component_register(
    SRCS "src/script_store.c" "src/scripting.c" "src/script_engine.c"
         "src/js_binding.c" "src/script_arena.c" "src/script_runner.c"
         "src/script_chunks.c" "src/script_proto.c"
         "duktape/duktape.c"
    INCLUDE_DIRS "include" "duktape"
    REQUIRES nvs_flash esp_partition datapoints logging heap esp_timer json
)
# The amalgamation carries helpers (and, without RegExp, error labels) that the
# low-memory profile leaves unused.
set_source_files_properties(duktape/duktape.c PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-but-set-variable;-Wno-unused-variable;-Wno-unused-label")
