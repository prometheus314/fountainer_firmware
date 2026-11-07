// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "scenarios.hpp"

#include <sstream>

namespace fountainer::sim {

namespace {

// Baut die Registry: jedes Szenario aendert nur die Parameter, die vom
// Normalbetrieb abweichen.
std::vector<Scenario> build()
{
    std::vector<Scenario> list;
    auto add = [&](std::string name, std::string title, std::string behaviour, std::string expectation,
                   ModelParams p) {
        list.push_back(Scenario{std::move(name), std::move(title), std::move(behaviour), std::move(expectation), p});
    };

    ModelParams normal;
    add("normal", "Normalbetrieb",
        "EIN: Bogen 40 -> 3500 mbar mit 500 mbar/s, dann konstant. AUS: Abbau mit 500 mbar/s auf 40 mbar.",
        "AUTO pendelt sauber zwischen Fon_Min_Pressure und Fon_Max_Pressure, kein Fault. ACHTUNG: das Plateau muss UEBER "
        "Fon_Max_Pressure liegen (die EMA der Firmware erreicht einen exakt gleichen Grenzwert nie) — z. B. --set-limits 2.0:3.3 "
        "oder --plateau 3600.", normal);

    ModelParams f1;
    f1.plateau_mbar = 800.0; f1.rate_up = 10.0; f1.wave_high_mbar = 1100.0; f1.wave_period_s = 10.0; f1.rate_down = 100.0;
    add("fault1-lowflow", "Fehler 1: zu wenig Foerderleistung",
        "EIN: 40 -> 800 mbar mit 10 mbar/s, danach Welle 800..1100 mbar (Periode --period). AUS: 100 mbar/s.",
        "Druck erreicht Fon_Max_Pressure nie: Fon_Max_On_Time -> Fault MAX_RUNTIME (3) oder Dry-Run (4), falls Anstieg < Fon_Dry_Run_Min_Rise in Fon_Dry_Run_Detect_Time.", f1);

    ModelParams f2;
    f2.drop_period_s = 30.0; f2.drop_to_mbar = 1500.0; f2.drop_hold_s = 10.0; f2.drop_rate = 500.0;
    add("fault2-periodic-drop", "Fehler 2: periodischer Druckeinbruch",
        "wie normal; zusaetzlich alle 30 s auf dem Plateau: 3500 -> 1500 mbar mit 500 mbar/s, 10 s halten, zurueck mit 500 mbar/s.",
        "Einbruch unter Fon_Min_Pressure bei laufender Pumpe: Demand-Klassifikation (TANK/HAND/UNKNOWN), kein Fault solange > Fon_Alert_Low_Pressure.", f2);

    ModelParams f3;
    f3.dead = true;
    add("fault3-dead", "Fehler 3: totes System",
        "nur Rauschen 30..50 mbar, Relais ohne jede Wirkung.",
        "Nach dem Start kein Druckanstieg: Fault DRY_RUN (4) nach Fon_Dry_Run_Detect_Time; Pumpe bleibt aus.", f3);

    ModelParams leak;
    leak.rate_down = 20.0;
    add("leak", "Leckage",
        "Anstieg normal; bei AUS faellt der Druck langsam mit 20 mbar/s.",
        "Haeufige Nachstarts; nach Fon_Max_Starts_Per_Hour Fault TOO_MANY_STARTS (5).", leak);

    ModelParams checkvalve;
    checkvalve.rate_down = 1750.0;
    add("checkvalve", "Rueckschlagventil defekt",
        "Anstieg normal; nach AUS faellt der Druck in ~2 s auf 40 mbar.",
        "PRESSURE_DROP -> RECOVERING -> LOCKOUT (Fon_Check_Valve_Timeout), Mindest-Auszeit greift.", checkvalve);

    ModelParams over;
    over.plateau_mbar = 4800.0; over.coast_s = 3.0;
    add("overpressure", "Ueberdruck",
        "Pumpe foerdert bis 4800 mbar und laeuft nach dem Abschalten 3 s nach.",
        "device_alert Ueberdruck (> Fon_Alert_High_Pressure, 0,2 bar Hysterese); kein Neustart oberhalb Fon_Max_Pressure.", over);

    ModelParams pipe;
    pipe.break_after_s = 20.0; pipe.break_to_mbar = 200.0;
    add("pipebreak", "Rohrbruch",
        "20 s nach Erreichen des Plateaus bricht der Druck auf 200 mbar ein und bleibt dort.",
        "Fault CRITICAL_LOW (2) unterhalb Fon_Alert_Low_Pressure bei laufender Pumpe.", pipe);

    ModelParams noisy;
    noisy.noise_mbar = 150.0;
    add("noisy", "Verrauschter Sensor",
        "normal plus gleichverteiltes Rauschen +-150 mbar.",
        "EMA/Stable_Slope filtern; kein Fehlstart, keine Fehlabschaltung.", noisy);

    ModelParams slow;
    slow.rate_up = 3.0;
    add("slowrise", "Trockenlauf / Brunnen leer",
        "Anstieg nur 3 mbar/s.",
        "Fault DRY_RUN (4): Anstieg < Fon_Dry_Run_Min_Rise innerhalb Fon_Dry_Run_Detect_Time.", slow);

    ModelParams glitch;
    glitch.glitch_period_s = 15.0; glitch.glitch_len_s = 1.0; glitch.glitch_value_mbar = 0.0;
    add("sensor-glitch", "Sensoraussetzer",
        "alle 15 s fuer 1 s Wert 0 mbar.",
        "HINWEIS: der Override gilt in der Firmware immer als gueltig und umgeht den Sprungfilter; ein SENSOR-Fault ist so nicht erreichbar. Beobachtbar: kurze Einbrueche, ggf. CRITICAL_LOW bei laufender Pumpe.", glitch);

    ModelParams hand;
    hand.plateau_mbar = 1700.0; hand.wave_high_mbar = 2000.0; hand.wave_period_s = 20.0; hand.rate_down = 300.0;
    add("hand", "Handbewaesserung",
        "Plateau pendelt 1700..2000 mbar (Ventil offen), AUS-Abbau 300 mbar/s.",
        "Demand HAND; nach Fon_Hand_Max_Duration Leckverdacht (LEAK_SUSPECT).", hand);

    ModelParams tank;
    tank.plateau_mbar = 1200.0; tank.wave_high_mbar = 1600.0; tank.wave_period_s = 30.0; tank.rate_down = 300.0;
    add("tank", "Tankfuellung",
        "Plateau pendelt 1200..1600 mbar, AUS-Abbau 300 mbar/s.",
        "Demand TANK; nach Fon_Tank_Max_Duration Leckverdacht.", tank);

    ModelParams stuck;
    stuck.relay_stuck = true; stuck.plateau_mbar = 4800.0;
    add("relay-stuck", "Relais klemmt",
        "ab dem ersten EIN steigt der Druck unabhaengig vom Relais weiter bis 4800 mbar.",
        "Ueberdruck-Alarm; Zustand/Relais-Soll und Druck widersprechen sich (Firmware kann das Relais nicht lesen).", stuck);

    ModelParams fast;
    fast.rate_up = 3000.0; fast.rate_down = 3000.0;
    add("fast-cycle", "Schnelles Pendeln",
        "Anstieg und Abbau mit 3000 mbar/s (Hystereseband in ~0,5 s durchlaufen).",
        "Fon_Min_On_Time/Fon_Min_Off_Time begrenzen die Zykluslaenge; Startzahl-Schutz greift.", fast);

    return list;
}

}  // namespace

const std::vector<Scenario>& all_scenarios()
{
    static const std::vector<Scenario> list = build();
    return list;
}

const Scenario* find_scenario(std::string_view name)
{
    for (const auto& s : all_scenarios()) if (s.name == name) return &s;
    return nullptr;
}

std::string scenario_table()
{
    std::ostringstream out;
    for (const auto& s : all_scenarios()) {
        out << "  " << s.name << std::string(s.name.size() < 22 ? 22 - s.name.size() : 1, ' ') << s.title << "\n"
            << "      Verhalten:  " << s.behaviour << "\n"
            << "      Erwartung:  " << s.expectation << "\n";
    }
    return out.str();
}

}  // namespace fountainer::sim
