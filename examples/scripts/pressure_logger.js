// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// pressure_logger.js — example script (read-only): logs every minute the
// minimum, maximum and mean of the pressure and the relay on-time.
// Shows dp.get, log and state across ticks. tick() runs 1x/s.

var min = 1e9, max = -1e9, sum = 0, n = 0, relayOn = 0;

// Once at start: log the firmware version.
function init() {
    log('pressure_logger started, fw ' + dp.get('Device_SW_Version'));
}

// 1x/s: update the statistics, print them after 60 samples.
function tick() {
    var p = dp.get('Fon_Current_Pressure');
    if (typeof p === 'number') {
        if (p < min) min = p;
        if (p > max) max = p;
        sum += p; n++;
    }
    if (dp.get('Fon_Relay_Output')) relayOn++;
    if (n >= 60) {
        log('pressure min ' + min.toFixed(2) + ' max ' + max.toFixed(2) +
            ' avg ' + (sum / n).toFixed(2) + ' bar, relay ' + relayOn + ' s');
        min = 1e9; max = -1e9; sum = 0; n = 0; relayOn = 0;
    }
}
