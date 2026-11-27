// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
// pump_scenarios.js — Pumpentest VOM GERAET AUS (Devkit ohne Pumpe!): faehrt die
// Druckszenarien von src/selftest/pump_scenarios.c ueber Fon_Pressure_Manual/
// _Value, steuert ueber Fon_Pump_Command (4 Manual, 2 Aus, 3 Auto, 1 Ein),
// prueft Fault/Starts/Demand und loggt PASS/FAIL je Szenario. Setzt die
// Schwellen auf die Selbsttest-Defaults (Min 2.0, Max 3.5, Alarm 0.3/4.5 bar)
// und stellt sie am Ende zurueck. Kurzlauf: maxOn 60 s, Startbudget Starts/h + 3. tick() 1x/s,
// Dauer ca. 35 min. Knapp bemessen (32-kB-Arena) — Doku: DOKU/Scripting.md §11.
// Fault 2 CritLow 3 MaxRun 4 DryRun 5 Starts; Demand 2 Hand 3 Tank 5 Bruch.
// Zeile: Name, p0, Plateau (mbar), up (mbar/s), Dauer s, Fault, Starts min/max,
// Fault vor s, Optionen {dead, brk:[ab s, auf, rate], tap:[ab, mit, ohne, s],
// drop:[Periode, auf, rate], leak:[rate, Boden], man, off (s), maxOn, bud}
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
var fault, fAt, cyc, rs, mr, om, dm;   // Ergebnis: Fault, Zeit, Starts, Laufstart, max. Lauf, min. AUTO-Aus, Demand-Bits

// x um hoechstens v auf g zu
function toward(x, g, v) { return x < g ? Math.min(x + v, g) : Math.max(x - v, g); }
function check() {               // Grund kurz: fault/erwartet, t, starts, demand, AUTO-Aus bar, Lauf s
    if (fault !== s[5]) return 'fault ' + fault + '/' + s[5] + ' t=' + fAt;
    if (s[8] && fAt > s[8]) return 'fault t=' + fAt + ' >' + s[8];
    if (cyc < s[6] || cyc > s[7]) return 'starts ' + cyc + '/' + s[6] + '..' + s[7];
    if (o.dem && !(dm & (1 << o.dem))) return 'demand ' + o.dem;
    if (om < 3.499) return 'aus ' + om.toFixed(2);
    if (mr > (o.maxOn || B[5]) + 1.5) return 'lauf ' + mr;
    return '';
}
// Szenario werten und loggen
function fin(why) {
    if (why) fail++; else pass++;
    log((why ? 'FAIL ' : 'PASS ') + s[0] + ': ' + (why || cyc + ' starts, fault ' + fault + ' t=' + fAt + '/' + t));
    if (fault) offAt = now();      // Kurzlauf-Konfig bleibt bis zum Ende (maxOn/bud-Szenarien stehen am Schluss)
    ph = 1;
}
// Start: Konfig umstellen
function init() {
    for (var k = 0; k < 6; k++) {      // Schwellen auf die Selbsttest-Defaults, Basis merken
        B[k] = dp.get(K[k]);
        if (V[k]) dp.set(K[k], V[k]);
    }
    log('pump_scenarios start');
    ph = 1;
}
function run() {                 // Druckmodell (prev = Relais des letzten Ticks) + Beobachtung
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
// Ablauf je Szenario, 1x/s
function tick() {
    var f;
    switch (ph) {
    case 1:                        // Vorbereitung: Manual, Override, Startdruck
        if (++i >= S.length) { ph = 6; return; }
        s = S[i]; o = s[9] || {}; p = s[1]; w = 0;
        dp.set('Fon_Pump_Command', 4);
        dp.set('Fon_Pressure_Manual', true);
        dp.set('Fon_Pressure_Value', p / 1000);
        ph = 3; return;
    case 3:                        // Aus (nur wenn Relais an: Aus setzt die Min-Aus-Zeit neu), 15 s Filter einschwingen, Fault quittieren
        if (++w === 1) { if (dp.get('Fon_Relay_Output')) { dp.set('Fon_Pump_Command', 2); offAt = now(); } return; }
        if (w < 15) return;
        if (dp.get('Fon_Fault_Code')) dp.set('Fon_Fault_Ack', 1);
        ph = 4; return;
    case 4:                        // Min-Aus-Zeit seit letztem Aus abwarten, Kurzlauf-Konfig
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
    case 6:                        // Abschluss: Konfig + Sensor zurueck
        dp.set('Fon_Pump_Command', 2);
        dp.set('Fon_Pressure_Manual', false);
        var R = [2, 1, 0, 3, 4, 5];        // Reihenfolge wegen Kreuzpruefung Alarm > Max > Min > Alarm-Low
        for (var k = 0; k < 6; k++) dp.set(K[R[k]], B[R[k]]);
        log('pump_scenarios ENDE: ' + pass + ' PASS, ' + fail + ' FAIL');
        ph = 7; return;
    }
}
