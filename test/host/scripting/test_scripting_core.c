// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test scripting.c (Kommando-/Zustandslogik) mit echtem script_store.c,
 * echtem datapoints.c (Spiegel in Script_*), In-Memory-NVS und Logging-Stub:
 * Zustandsautomat none/stored/active/stopped/error, Fehlertexte, Datenpunkt-
 * Spiegel, Staging fuer den Protokollpfad, ungueltige Kommandos; Engine-
 * Steuerung ueber den Runner-Mock (Start/Stop/Neustart, Fault-Pfad, OTA-
 * Hold, Autostart-Regel).
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "scripting.h"
#include "datapoints.h"
#include "logging.h"
#include "nvs.h"
#include "script_runner_mock.h"

extern int g_log_emit_calls; extern uint16_t g_log_last_ev; extern char g_log_last_txt[];

static void fresh(void)
{
    nvs_mock_reset();
    runner_mock_reset();
    dp_identity_t id = { 1, "test", "0.0.0", 0 };
    dp_init(&id);
    TCHECK(scripting_init(), "scripting_init");
}

static void suite_states(void)
{
    fresh();
    const char *err = NULL;
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE, "start: NONE");
    TCHECK(DP_REF(Script_State) == 0 && DP_REF(Script_Size) == 0, "DPs leer");

    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && !strcmp(err, "no_script"), "activate ohne Script: no_script");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && DP_REF(Script_State) == 3, "-> ERROR gespiegelt");
    TCHECK(!strcmp(DP_REF(Script_Error), "no_script"), "Script_Error Text");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_ERROR, "Fehler geloggt");

    const char *src = "function tick(){}";
    TCHECK(scripting_save(src, strlen(src), &err), "save");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED && DP_REF(Script_State) == 1, "STORED");
    TCHECK(DP_REF(Script_Size) == strlen(src), "Script_Size");
    TCHECK(DP_REF(Script_CRC) == script_crc32(src, strlen(src)), "Script_CRC");
    TCHECK(DP_REF(Script_Error)[0] == '\0', "Fehlertext geloescht");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_SAVED, "saved geloggt");

    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "activate");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE && DP_REF(Script_State) == 2, "ACTIVE");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err), "stop");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STOPPED && DP_REF(Script_State) == 4, "STOPPED");
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "re-activate");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE, "ACTIVE again");

    /* Neuer Save bei aktivem Script -> wieder STORED (bewusst nicht aktiv). */
    TCHECK(scripting_save("x", 1, &err), "save waehrend aktiv");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED, "nach save: STORED");

    /* Reboot: Zustand aus der Meta. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    runner_mock_reset();                               /* "Reboot": kein Task mehr */
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_STOPPED, "reboot -> STOPPED (aktiv-markiert, kein Autostart)");

    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err), "reset");
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE && DP_REF(Script_Size) == 0, "NONE, DPs leer");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && scripting_state_get() == SCRIPT_STATE_NONE, "stop auf leer bleibt NONE");
}

static void suite_errors(void)
{
    fresh();
    const char *err = NULL;
    TCHECK(!scripting_save("", 0, &err) && !strcmp(err, "empty"), "save leer: empty");
    static char big[SCRIPT_MAX_BYTES + 1];
    memset(big, 'z', sizeof big);
    TCHECK(!scripting_save(big, sizeof big, &err) && !strcmp(err, "too_large"), "save zu gross: too_large");
    TCHECK(DP_REF(Script_State) == 3 && !strcmp(DP_REF(Script_Error), "too_large"), "Fehler gespiegelt");
    TCHECK(!scripting_command(9, &err) && !strcmp(err, "invalid_command"), "cmd 9: invalid_command");
    TCHECK(!scripting_command(0, &err) && !strcmp(err, "invalid_command"), "cmd 0: invalid_command");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "save ohne staging: no_upload");

    g_nvs_mock.fail_next_set = 1;
    TCHECK(!scripting_save("ok", 2, &err) && !strcmp(err, "store_failed"), "NVS-Fehler: store_failed");
    g_nvs_mock.fail_next_set = 0;
}

static void suite_staging(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "var a = 1;";
    TCHECK(scripting_stage(src, strlen(src), &err), "stage");
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE, "stage aendert Zustand nicht");
    TCHECK(scripting_command(SCRIPT_CMD_SAVE, &err), "cmd save aus staging");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STORED && DP_REF(Script_Size) == strlen(src), "gespeichert");
    char buf[32];
    TCHECK(scripting_read(buf, sizeof buf) == (int)strlen(src) && !strcmp(buf, src), "read");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "staging verbraucht");
    static char big[SCRIPT_MAX_BYTES + 1];
    TCHECK(!scripting_stage(big, sizeof big, &err) && !strcmp(err, "too_large"), "stage zu gross");
    TCHECK(scripting_stage(src, strlen(src), &err) && scripting_command(SCRIPT_CMD_RESET, &err), "reset verwirft staging");
    TCHECK(!scripting_command(SCRIPT_CMD_SAVE, &err) && !strcmp(err, "no_upload"), "staging nach reset weg");
}


static bool meta_active(void) { script_meta_t m; script_store_meta_get(&m); return m.active; }

static void suite_engine_control(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "function tick(){}";
    TCHECK(scripting_save(src, strlen(src), &err), "save");
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err), "activate (%s)", err ? err : "ok");
    TCHECK(g_runner_mock.running && g_runner_mock.starts == 1 && !strcmp(g_runner_mock.last_body, src),
           "Runner mit Body gestartet");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ACTIVE && DP_REF(Script_State) == 2, "ACTIVE");

    /* Re-Activate = Neustart. */
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err) && g_runner_mock.starts == 2 && g_runner_mock.stops == 1,
           "re-activate startet neu");

    /* Save waehrend aktiv stoppt die Engine. */
    TCHECK(scripting_save("function tick(){ var a; }", 24, &err), "save waehrend aktiv");
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STORED, "Engine gestoppt, STORED");

    /* Stop loescht das Aktiv-Flag. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && !g_runner_mock.running &&
           scripting_state_get() == SCRIPT_STATE_STOPPED && !meta_active(), "stop: Task weg, Flag aus");

    /* tick()-Fehler: Runner meldet nach seinem Exit -> ERROR, Flag bleibt. */
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    runner_mock_fault("TypeError: undefined not callable");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && DP_REF(Script_State) == 3, "fault -> ERROR");
    TCHECK(!strcmp(DP_REF(Script_Error), "TypeError: undefined not callable"), "Fehlertext gespiegelt");
    TCHECK(meta_active(), "Store-Flag bleibt (Autostart-Entscheidung des Nutzers)");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_FAULT, "FAULT geloggt");
    TCHECK(scripting_command(SCRIPT_CMD_STOP, &err) && scripting_state_get() == SCRIPT_STATE_STOPPED, "stop nach fault");
    /* Spaeter Fault-Report nach STOP wird ignoriert. */
    runner_mock_fault("late");
    TCHECK(scripting_state_get() == SCRIPT_STATE_STOPPED, "spaeter Fault ignoriert");

    /* Ladefehler (Syntax) -> ERROR mit Engine-Text, kein Task. */
    TCHECK(scripting_save("SYNTAX", 6, &err), "save kaputtes Script");
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && err && !strcmp(err, "SyntaxError: mock (line 1)"),
           "activate: Ladefehler durchgereicht (%s)", err ? err : "-");
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && !g_runner_mock.running, "ERROR, nichts laeuft");
    TCHECK(!strcmp(DP_REF(Script_Error), "SyntaxError: mock (line 1)"), "Text in Script_Error");

    /* Reset waehrend aktiv. */
    scripting_save(src, strlen(src), &err);
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);
    TCHECK(scripting_command(SCRIPT_CMD_RESET, &err) && !g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_NONE,
           "reset stoppt + loescht");
}

static void suite_ota_autostart(void)
{
    fresh();
    const char *err = NULL;
    const char *src = "function tick(){}";
    scripting_save(src, strlen(src), &err);
    scripting_command(SCRIPT_CMD_ACTIVATE, &err);

    scripting_ota_hold(true);
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STOPPED && meta_active(),
           "OTA-Hold: Engine aus, STOPPED, Flag bleibt");
    TCHECK(!scripting_command(SCRIPT_CMD_ACTIVATE, &err) && err && !strcmp(err, "ota_running"), "activate waehrend OTA: ota_running");
    scripting_autostart();
    TCHECK(!g_runner_mock.running, "kein Autostart waehrend OTA");
    scripting_ota_hold(false);
    TCHECK(scripting_command(SCRIPT_CMD_ACTIVATE, &err) && g_runner_mock.running, "nach OTA-Freigabe wieder aktivierbar");

    /* Reboot ohne Autostart: ruht in STOPPED. */
    runner_mock_reset();
    DP_REF(Script_Autostart) = 0;
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_STOPPED, "Boot: STOPPED");
    scripting_autostart();
    TCHECK(!g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_STOPPED, "Autostart aus -> bleibt STOPPED");

    /* Reboot mit Autostart. */
    DP_REF(Script_Autostart) = 1;
    scripting_autostart();
    TCHECK(g_runner_mock.running && scripting_state_get() == SCRIPT_STATE_ACTIVE, "Autostart an -> ACTIVE");
    TCHECK(g_log_last_ev == LOG_EVT_SCRIPT_ACTIVATED, "autostart geloggt");

    /* Re-Init bei laufender Engine (Selbsttest-Restore) bleibt ACTIVE. */
    TCHECK(scripting_init() && scripting_state_get() == SCRIPT_STATE_ACTIVE, "re-init bei laufender Engine: ACTIVE");

    /* Autostart mit kaputtem Script -> ERROR, kein Task. */
    runner_mock_reset();
    scripting_save("SYNTAX", 6, &err);
    script_meta_t m; script_store_set_active(true, &m);
    scripting_init();
    scripting_autostart();
    TCHECK(scripting_state_get() == SCRIPT_STATE_ERROR && !g_runner_mock.running, "Autostart Ladefehler -> ERROR");

    /* Autostart ohne Script: nichts passiert. */
    scripting_command(SCRIPT_CMD_RESET, &err);
    scripting_autostart();
    TCHECK(scripting_state_get() == SCRIPT_STATE_NONE && g_runner_mock.starts == 0 + g_runner_mock.starts, "Autostart ohne Script: NONE");
}

int main(void)
{
    suite_states();
    suite_errors();
    suite_staging();
    suite_engine_control();
    suite_ota_autostart();
    return tcheck_summary("test_scripting_core");
}
