// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host-Test der Druckszenarien (src/selftest/pump_scenarios.c) gegen die
 * reale Zustandsmaschine pump_manager.c mit Firmware-Defaults. Dieselben
 * Szenarien laufen im On-Target-Selbsttest (FW_SELFTEST). Zusaetzlich
 * werden Randbedingungen des Modells selbst geprueft.
 */
#include <stdio.h>
#include <string.h>
#include "tcheck.h"
#include "pump_scenarios.h"

int main(void)
{
    size_t n = 0;
    const ps_scenario_t *s = ps_scenarios(&n);
    TCHECK(n >= 12, "mindestens 12 Szenarien (%zu)", n);

    for (size_t i = 0; i < n; i++) {
        ps_result_t r; char why[128];
        ps_run(&s[i], &r);
        bool ok = ps_check(&s[i], &r, why, sizeof why);
        TCHECK(ok, "%-22s %-40s starts=%d fault=%d@%.1fs maxrun=%.0fs %s",
               s[i].name, s[i].title, r.cycles, (int)r.fault, r.fault_at_s, r.max_run_s, why);
        TCHECK(r.ticks == (uint32_t)(s[i].duration_s * 1000.0 / PS_TICK_MS) + 1,
               "%s: Tickzahl %u", s[i].name, r.ticks);
    }

    /* Determinismus: zweiter Lauf liefert identisches Ergebnis. */
    ps_result_t a, b;
    ps_run(&s[0], &a); ps_run(&s[0], &b);
    TCHECK(memcmp(&a, &b, sizeof a) == 0, "normal: deterministisch");

    /* Normal: Aus erst nach min_on (30 s), gefiltert >= off_bar. */
    TCHECK(a.max_run_s >= 29.9 && a.max_run_s < 60.0, "normal: Laufzeit %.1f s (min_on 30 s, EMA-Nachlauf)", a.max_run_s);
    TCHECK(a.off_at_bar_min >= 3.5, "normal: Aus bei %.2f bar >= 3.5", a.off_at_bar_min);

    /* Defaults entsprechen dp_list.def. */
    pm_config_t c = ps_default_config();
    TCHECK(c.on_bar == 2.0f && c.off_bar == 3.5f && c.critical_bar == 0.3f, "Defaults Schwellen");
    TCHECK(c.min_on_ms == 30000 && c.min_off_ms == 30000 && c.max_on_ms == 300000, "Defaults Zeiten");
    TCHECK(c.max_starts_per_hour == 10 && c.dry_detect_ms == 30000, "Defaults Starts/Trockenlauf");

    /* Rohrbruch bei DRUCKLOSEM Start darf KEIN CRITICAL_LOW sein (Erstbefuellung). */
    ps_scenario_t fill = s[0];
    fill.name = "first-fill"; fill.initial_mbar = 100; fill.plateau_mbar = 3600;
    ps_result_t rf; char why[128];
    ps_run(&fill, &rf);
    TCHECK(rf.fault == PM_FAULT_NONE && rf.cycles == 1, "Erstbefuellung aus 0.1 bar: kein Fault (%s)",
           ps_check(&fill, &rf, why, sizeof why) ? "ok" : why);

    return tcheck_summary("pump_scenarios");
}
