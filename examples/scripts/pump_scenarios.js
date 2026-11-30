// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// pump_scenarios.js — pump test RUN FROM THE DEVICE (device WITHOUT a pump connected!): runs
// the pressure scenarios of src/selftest/pump_scenarios.c via Fon_Pressure_Manual/
// _Value, controls via Fon_Pump_Command (4 manual, 2 off, 3 auto, 1 on),
// checks fault/starts/demand and logs PASS/FAIL per scenario. Sets the
// thresholds to the self-test defaults (min 2.0, max 3.5, alarm 0.3/4.5 bar)
// and restores them at the end. Short run: maxOn 60 s, start budget starts/h + 3.
// tick() 1x/s, takes ~35 min. Tight fit (32 kB arena) — docs/Scripting.md §11.
// Fault 2 CritLow 3 MaxRun 4 DryRun 5 Starts; demand 2 hand 3 tank 5 break.
// Row: name, p0, plateau (mbar), up (mbar/s), duration s, fault, starts min/max,
// fault before s, options {dead, brk:[from s, to, rate], tap:[from, on, off, s],
// drop:[period, to, rate], leak:[rate, floor], man, off (s), maxOn, bud}
var S = [
 ['normal',        40,  3600, 500, 120, 0, 1, 1, 0],
 ['fault3-dead',   40,    40,   0,  60, 4, 1, 1, 34, {dead:1}],
 ['pipebreak',   3600,  3600, 500,  60, 2, 1, 1, 42, {dem:5, brk:[20,100,2000]}],
 ['hand',        3600,  3600, 500, 200, 0, 1, 1, 0,  {dem:2, tap:[5,1850,900,60]}],
 ['tank',        3600,  3600, 500, 100, 4, 1, 1, 52, {dem:3, tap:[5,1400,500,60]}],
 ['overpressure',4800,  4800, 500,  90, 0, 0, 0, 0],
 ['manual-timed',  40,  3600, 500, 100, 0, 1, 1, 0,  {man:1, off:60}],
 ['manual-unlim',  40,  3600, 500, 100, 3, 1, 1, 64, {man:1, maxOn:60}],
 ['fault1-lowflow',40,   800,  10, 100, 3, 1, 1, 64, {maxOn:60}],
 ['fault2-drop',   40,  3600, 500, 400, 5, 3, 3, 0,  {drop:[30,1500,500], bud:3}],
 ['leak',        3600,  3600, 500, 500, 5, 3, 3, 0,  {leak:[20,40], bud:3}]
];
var i = -1, ph = 0, w = 0, t = 0, s, o, p, prev, lastOff, dropUntil, offAt = -1e9;
var pass = 0, fail = 0, K = ['Fon_Min_Pressure', 'Fon_Max_Pressure', 'Fon_Alert_High_Pressure',
    'Fon_Alert_Low_Pressure', 'Fon_Max_Starts_Per_Hour', 'Fon_Max_On_Time'], V = [2, 3.5, 4.5, 0.3, 16, 0], B = [];
var fault, fAt, cyc, rs, mr, om, dm;   // result: fault, time, starts, run start, max run, min AUTO off, demand bits

// x towards g by at most v
function toward(x, g, v) { return x < g ? Math.min(x + v, g) : Math.max(x - v, g); }
function check() {               // short reason: fault/expected, t, starts, demand, AUTO off bar, run s
    if (fault !== s[5]) return 'fault ' + fault + '/' + s[5] + ' t=' + fAt;
    if (s[8] && fAt > s[8]) return 'fault t=' + fAt + ' >' + s[8];
    if (cyc < s[6] || cyc > s[7]) return 'starts ' + cyc + '/' + s[6] + '..' + s[7];
    if (o.dem && !(dm & (1 << o.dem))) return 'demand ' + o.dem;
    if (om < 3.499) return 'off ' + om.toFixed(2);
    if (mr > (o.maxOn || B[5]) + 1.5) return 'run ' + mr;
    return '';
}
// Evaluate and log the scenario
function fin(why) {
    if (why) fail++; else pass++;
    log((why ? 'FAIL ' : 'PASS ') + s[0] + ': ' + (why || cyc + ' starts, fault ' + fault + ' t=' + fAt + '/' + t));
    if (fault) offAt = now();      // short-run config stays until the end (maxOn/bud scenarios come last)
    ph = 1;
}
// Start: switch the config
function init() {
    for (var k = 0; k < 6; k++) {      // thresholds to the self-test defaults, remember the base
        B[k] = dp.get(K[k]);
        if (V[k]) dp.set(K[k], V[k]);
    }
    log('pump_scenarios start');
    ph = 1;
}
function run() {                 // pressure model (prev = relay of the last tick) + observation
    if (o.dead) { }
    else if (o.brk && t >= o.brk[0]) p = toward(p, o.brk[1], o.brk[2]);
    else if (o.tap && t >= o.tap[0] && t < o.tap[0] + o.tap[3])
        p = toward(p, prev ? o.tap[1] : o.tap[2], prev ? s[3] : 300);
    else if (t < dropUntil) p = toward(p, o.drop[1], o.drop[2]);
    else if (prev) p = toward(p, s[2], s[3]);
    else if (o.leak) p = toward(p, o.leak[1], o.leak[0]);
    if (o.drop && !prev && lastOff > -1e8 && t - lastOff >= o.drop[0] && t >= dropUntil) {
        dropUntil = t + (o.drop[1] < p ? (p - o.drop[1]) / o.drop[2] : 0) + 2;
        lastOff = t;
    }
    dp.set('Fon_Pressure_Value', p / 1000);
    if (o.off && t === o.off) dp.set('Fon_Pump_Command', 2);

    var f = dp.get('Fon_Fault_Code'), relay = dp.get('Fon_Relay_Output');
    if (relay && !prev) { cyc++; rs = t; }
    if (!relay && prev) {
        mr = Math.max(mr, t - rs); lastOff = t; offAt = now();
        if (!f && !o.man) om = Math.min(om, dp.get('Fon_Pressure_Filtered'));
    }
    dm |= 1 << dp.get('Fon_Demand_State');
    if (f && !fault) { fault = f; fAt = t; }
    prev = relay; t++;
    if (t >= s[4] || (fault && t - fAt >= 3)) fin(check());
}
// Sequence per scenario, 1x/s
function tick() {
    var f;
    switch (ph) {
    case 1:                        // preparation: manual, override, start pressure
        if (++i >= S.length) { ph = 6; return; }
        s = S[i]; o = s[9] || {}; p = s[1]; w = 0;
        dp.set('Fon_Pump_Command', 4);
        dp.set('Fon_Pressure_Manual', true);
        dp.set('Fon_Pressure_Value', p / 1000);
        ph = 3; return;
    case 3:                        // off (only if relay on: off restarts the min off time), let the filter settle 15 s, ack fault
        if (++w === 1) { if (dp.get('Fon_Relay_Output')) { dp.set('Fon_Pump_Command', 2); offAt = now(); } return; }
        if (w < 15) return;
        if (dp.get('Fon_Fault_Code')) dp.set('Fon_Fault_Ack', 1);
        ph = 4; return;
    case 4:                        // wait out the min off time since the last off, short-run config
        f = dp.get('Fon_Fault_Code');
        if (f) { fault = f; fin('ack ' + f); return; }
        if (now() - offAt < 31000) return;
        if (o.maxOn) dp.set('Fon_Max_On_Time', o.maxOn);
        if (o.bud) {
            var b = dp.get('Fon_Starts_Per_Hour'), lim = Math.min(16, b + o.bud);
            dp.set('Fon_Max_Starts_Per_Hour', lim);
            s[6] = s[7] = lim - b;
        }
        dp.set('Fon_Pump_Command', o.man ? 1 : 3);
        t = 0; prev = false; lastOff = -1e9; dropUntil = -1;
        fault = 0; fAt = -1; cyc = 0; rs = 0; mr = 0; om = 99; dm = 0;
        ph = 5; return;
    case 5: run(); return;
    case 6:                        // wrap-up: restore config + sensor
        dp.set('Fon_Pump_Command', 2);
        dp.set('Fon_Pressure_Manual', false);
        var R = [2, 1, 0, 3, 4, 5];        // order because of the cross-check alarm > max > min > alarm low
        for (var k = 0; k < 6; k++) dp.set(K[R[k]], B[R[k]]);
        log('pump_scenarios END: ' + pass + ' PASS, ' + fail + ' FAIL');
        ph = 7; return;
    }
}
