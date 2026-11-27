// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// dry_run_watch.js — Beispielscript (nur lesend): warnt, wenn das Relais
// laeuft, der Druck aber WATCH_S Sekunden lang nicht steigt. Ergaenzt die
// Trockenlauf-Erkennung der Firmware um eine frei einstellbare Schwelle; der
// eigentliche Schutz (Fon_Dry_Run_Detect_Time) bleibt in der Firmware.

var WATCH_S  = 20;      // Beobachtungsfenster in Sekunden
var MIN_RISE = 0.05;    // bar, die der Druck im Fenster mindestens steigen muss

var startP = null, runSince = 0, warned = false;

// 1x/s: Druckanstieg je Fenster pruefen, solange das Relais an ist.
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
            log('WARN Druck steigt nicht: ' + startP.toFixed(2) + ' -> ' +
                p.toFixed(2) + ' bar in ' + runSince + ' s');
            warned = true;
        }
        startP = p; runSince = 0;        // naechstes Fenster
    }
}
