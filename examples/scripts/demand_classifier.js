// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// demand_classifier.js — example script with dp.set: assigns each pump run
// a class by its duration and writes it to Fon_Event_Label
// (2 = hand tap, 3 = tank filling, 0 = unknown). The point is VOLATILE,
// writing it costs no flash cycle. The firmware logs Fon_Event_Label
// on change.

var HAND_MAX_S = 120;   // up to 2 min: hand tap
var TANK_MAX_S = 900;   // up to 15 min: tank filling

var runS = 0, wasOn = false;

// Run duration in seconds -> label (2 hand, 3 tank, 0 unknown).
function classify(seconds) {
    if (seconds <= HAND_MAX_S) return 2;
    if (seconds <= TANK_MAX_S) return 3;
    return 0;
}

// 1x/s: count the run time, write the label when the run ends.
function tick() {
    var on = !!dp.get('Fon_Relay_Output');
    if (on) runS++;
    if (wasOn && !on) {                       // run finished
        var label = classify(runS);
        if (dp.set('Fon_Event_Label', label))
            log('run ' + runS + ' s -> label ' + label);
        runS = 0;
    }
    wasOn = on;
}
