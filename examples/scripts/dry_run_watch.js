// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// dry_run_watch.js — example script (read-only): warns when the relay is
// on but the pressure does not rise for WATCH_S seconds. Adds a freely
// adjustable threshold to the firmware's dry-run detection; the actual
// protection (Fon_Dry_Run_Detect_Time) stays in the firmware.

var WATCH_S  = 20;      // observation window in seconds
var MIN_RISE = 0.05;    // bar the pressure must rise at least within the window

var startP = null, runSince = 0, warned = false;

// 1x/s: check the pressure rise per window while the relay is on.
function tick() {
    var on = dp.get('Fon_Relay_Output');
    var p  = dp.get('Fon_Current_Pressure');
    if (!on || typeof p !== 'number') {
        startP = null; runSince = 0; warned = false;
        return;
    }
    if (startP === null) { startP = p; runSince = 0; return; }
    runSince++;
    if (runSince >= WATCH_S) {
        if (p - startP < MIN_RISE && !warned) {
            log('WARN pressure not rising: ' + startP.toFixed(2) + ' -> ' +
                p.toFixed(2) + ' bar in ' + runSince + ' s');
            warned = true;
        }
        startP = p; runSince = 0;        // next window
    }
}
