// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// pressure_logger.js — Beispielscript (nur lesend): protokolliert jede Minute
// Minimum, Maximum und Mittelwert des Drucks sowie die Relais-Einschaltzeit.
// Zeigt dp.get, log und Zustand ueber Ticks hinweg. tick() laeuft 1x/s.

var min = 1e9, max = -1e9, sum = 0, n = 0, relayOn = 0;

// Einmal beim Start: Firmware-Version loggen.
function init() {
    log('pressure_logger gestartet, fw ' + dp.get('Device_SW_Version'));
}

// 1x/s: Statistik fortschreiben, nach 60 Messwerten ausgeben.
function tick() {
    var p = dp.get('Fon_Current_Pressure');
    if (typeof p === 'number') {
        if (p < min) min = p;
        if (p > max) max = p;
        sum += p; n++;
    }
    if (dp.get('Fon_Relay_Output')) relayOn++;
    if (n >= 60) {
        log('Druck min ' + min.toFixed(2) + ' max ' + max.toFixed(2) +
            ' avg ' + (sum / n).toFixed(2) + ' bar, Relais ' + relayOn + ' s');
        min = 1e9; max = -1e9; sum = 0; n = 0; relayOn = 0;
    }
}
