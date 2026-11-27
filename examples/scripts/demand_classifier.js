// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// demand_classifier.js — Beispielscript mit dp.set: ordnet jedem Pumpenlauf
// nach seiner Dauer eine Klasse zu und schreibt sie in Fon_Event_Label
// (2 = Handentnahme, 3 = Tankfuellung, 0 = unbekannt). Der Punkt ist VOLATILE,
// das Schreiben kostet keinen Flash-Zyklus. Fon_Event_Label wird von der
// Firmware bei Aenderung geloggt.

var HAND_MAX_S = 120;   // bis 2 min: Handentnahme
var TANK_MAX_S = 900;   // bis 15 min: Tankfuellung

var runS = 0, wasOn = false;

// Laufdauer in Sekunden -> Label (2 Hand, 3 Tank, 0 unbekannt).
function classify(seconds) {
    if (seconds <= HAND_MAX_S) return 2;
    if (seconds <= TANK_MAX_S) return 3;
    return 0;
}

// 1x/s: Laufzeit zaehlen, am Laufende das Label schreiben.
function tick() {
    var on = !!dp.get('Fon_Relay_Output');
    if (on) runS++;
    if (wasOn && !on) {                       // Lauf beendet
        var label = classify(runS);
        if (dp.set('Fon_Event_Label', label))
            log('Lauf ' + runS + ' s -> Label ' + label);
        runS = 0;
    }
    wasOn = on;
}
