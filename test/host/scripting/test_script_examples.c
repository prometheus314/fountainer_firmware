// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host test: every example script (examples/scripts/, paths via argv)
 * must load in the real Duktape engine, survive 300 ticks on a changing
 * pressure/relay profile without an exception or timeout, and stay inside
 * the arena. A script that fails names the file and the engine's error.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tcheck.h"
#include "script_engine.h"
#include "script_arena.h"
#include "scripting.h"
#include "datapoints.h"
#include "nvs.h"
#include "esp_timer.h"

extern int g_log_emit_calls;
static char g_err[SCRIPT_ENGINE_ERR_MAX];

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    *len = fread(b, 1, (size_t)n, f); b[*len] = '\0';
    fclose(f);
    return b;
}

static void run_example(const char *path)
{
    size_t len = 0;
    char *src = read_file(path, &len);
    TCHECK(src != NULL, "%s lesbar", path);
    if (!src) return;
    TCHECK(len > 0 && len <= SCRIPT_MAX_BYTES, "%s: %zu B <= %u", path, len, SCRIPT_MAX_BYTES);

    nvs_mock_reset();
    dp_identity_t id = { 1, "test", "4.43.0", 0 };
    dp_init(&id);
    g_mock_time_step_us = 0;
    script_engine_destroy();
    TCHECK(script_arena_reset() && script_engine_create(g_err, sizeof g_err), "%s: engine (%s)", path, g_err);
    TCHECK(script_engine_load(src, len, g_err, sizeof g_err), "%s: load: %s", path, g_err);

    /* Profil: 3 Pumpenlaeufe (60 s, 200 s, 1000 s Relais an), Druck steigt
     * bei laufender Pumpe, faellt sonst; dazwischen ein Lauf ohne Druckanstieg. */
    int logs0 = g_log_emit_calls, fails = 0;
    float p = 2.0f;
    for (int t = 0; t < 1500 && fails == 0; t++) {
        bool on = (t >= 10 && t < 70) || (t >= 100 && t < 300) || (t >= 320 && t < 350) || (t >= 400 && t < 1400);
        bool stuck = (t >= 320 && t < 350);              /* Trockenlauf-Profil */
        if (on && !stuck) p += 0.01f; else if (!on) p -= 0.004f;
        if (p < 1.5f) p = 1.5f;
        if (p > 3.6f) p = 3.6f;
        DP_REF(Fon_Current_Pressure) = p;
        DP_REF(Fon_Relay_Output) = on;
        if (!script_engine_tick(NULL, g_err, sizeof g_err)) {
            fails++;
            TCHECK(false, "%s: tick %d: %s", path, t, g_err);
        }
    }
    size_t fr = 0, minfr = 0; script_arena_info(&fr, &minfr, NULL);
    TCHECK(fails == 0, "%s: 1500 Ticks fehlerfrei", path);
    TCHECK(minfr > 4096, "%s: Arena-Reserve min %zu B", path, minfr);
    printf("   %-40s %4zu B  logs %3d  arena used %5zu B (peak %5zu B)\n",
           strrchr(path, '/') ? strrchr(path, '/') + 1 : path, len, g_log_emit_calls - logs0,
           SCRIPTING_ARENA_BYTES - fr, SCRIPTING_ARENA_BYTES - minfr);
    script_engine_destroy();
    free(src);
}

int main(int argc, char **argv)
{
    TCHECK(argc > 1, "mindestens ein Beispielscript uebergeben");
    for (int i = 1; i < argc; i++) run_example(argv[i]);
    return tcheck_summary("test_script_examples");
}
