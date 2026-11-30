// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "scenarios.hpp"

#include <sstream>

namespace fountainer::sim {

namespace {

// Builds the registry: each scenario changes only the parameters that
// deviate from normal operation.
std::vector<Scenario> build()
{
    std::vector<Scenario> list;
    auto add = [&](std::string name, std::string title, std::string behaviour, std::string expectation,
                   ModelParams p) {
        list.push_back(Scenario{std::move(name), std::move(title), std::move(behaviour), std::move(expectation), p});
    };

    ModelParams normal;
    add("normal", "Normal operation",
        "ON: arc 40 -> 3500 mbar at 500 mbar/s, then constant. OFF: decay at 500 mbar/s down to 40 mbar.",
        "AUTO cycles cleanly between Fon_Min_Pressure and Fon_Max_Pressure, no fault. NOTE: the plateau must be ABOVE "
        "Fon_Max_Pressure (the firmware's EMA never reaches an exactly equal limit) — e.g. --set-limits 2.0:3.3 "
        "or --plateau 3600.", normal);

    ModelParams f1;
    f1.plateau_mbar = 800.0; f1.rate_up = 10.0; f1.wave_high_mbar = 1100.0; f1.wave_period_s = 10.0; f1.rate_down = 100.0;
    add("fault1-lowflow", "Fault 1: insufficient delivery rate",
        "ON: 40 -> 800 mbar at 10 mbar/s, then wave 800..1100 mbar (period --period). OFF: 100 mbar/s.",
        "Pressure never reaches Fon_Max_Pressure: Fon_Max_On_Time -> fault MAX_RUNTIME (3) or dry run (4) if the rise is < Fon_Dry_Run_Min_Rise within Fon_Dry_Run_Detect_Time.", f1);

    ModelParams f2;
    f2.drop_period_s = 30.0; f2.drop_to_mbar = 1500.0; f2.drop_hold_s = 10.0; f2.drop_rate = 500.0;
    add("fault2-periodic-drop", "Fault 2: periodic pressure drop",
        "like normal; in addition every 30 s on the plateau: 3500 -> 1500 mbar at 500 mbar/s, hold 10 s, back at 500 mbar/s.",
        "Drop below Fon_Min_Pressure while the pump runs: demand classification (TANK/HAND/UNKNOWN), no fault as long as > Fon_Alert_Low_Pressure.", f2);

    ModelParams f3;
    f3.dead = true;
    add("fault3-dead", "Fault 3: dead system",
        "only noise 30..50 mbar, relay without any effect.",
        "No pressure rise after the start: fault DRY_RUN (4) after Fon_Dry_Run_Detect_Time; the pump stays off.", f3);

    ModelParams leak;
    leak.rate_down = 20.0;
    add("leak", "Leak",
        "normal rise; when OFF the pressure falls slowly at 20 mbar/s.",
        "Frequent restarts; after Fon_Max_Starts_Per_Hour fault TOO_MANY_STARTS (5).", leak);

    ModelParams checkvalve;
    checkvalve.rate_down = 1750.0;
    add("checkvalve", "Check valve defective",
        "normal rise; after OFF the pressure falls to 40 mbar in ~2 s.",
        "PRESSURE_DROP -> RECOVERING -> LOCKOUT (Fon_Check_Valve_Timeout), the minimum off time applies.", checkvalve);

    ModelParams over;
    over.plateau_mbar = 4800.0; over.coast_s = 3.0;
    add("overpressure", "Overpressure",
        "the pump delivers up to 4800 mbar and coasts for 3 s after switch-off.",
        "device_alert overpressure (> Fon_Alert_High_Pressure, 0.2 bar hysteresis); no restart above Fon_Max_Pressure.", over);

    ModelParams pipe;
    pipe.break_after_s = 20.0; pipe.break_to_mbar = 200.0;
    add("pipebreak", "Pipe break",
        "20 s after reaching the plateau the pressure collapses to 200 mbar and stays there.",
        "Fault CRITICAL_LOW (2) below Fon_Alert_Low_Pressure while the pump runs.", pipe);

    ModelParams noisy;
    noisy.noise_mbar = 150.0;
    add("noisy", "Noisy sensor",
        "normal plus uniformly distributed noise +-150 mbar.",
        "EMA/Stable_Slope filter it; no false start, no false switch-off.", noisy);

    ModelParams slow;
    slow.rate_up = 3.0;
    add("slowrise", "Dry run / well empty",
        "rise of only 3 mbar/s.",
        "Fault DRY_RUN (4): rise < Fon_Dry_Run_Min_Rise within Fon_Dry_Run_Detect_Time.", slow);

    ModelParams glitch;
    glitch.glitch_period_s = 15.0; glitch.glitch_len_s = 1.0; glitch.glitch_value_mbar = 0.0;
    add("sensor-glitch", "Sensor dropouts",
        "every 15 s the value 0 mbar for 1 s.",
        "NOTE: the firmware always treats the override as valid and bypasses the jump filter; a SENSOR fault cannot be reached this way. Observable: short drops, possibly CRITICAL_LOW while the pump runs.", glitch);

    ModelParams hand;
    hand.plateau_mbar = 1700.0; hand.wave_high_mbar = 2000.0; hand.wave_period_s = 20.0; hand.rate_down = 300.0;
    add("hand", "Hand watering",
        "plateau swings 1700..2000 mbar (valve open), OFF decay 300 mbar/s.",
        "Demand HAND; after Fon_Hand_Max_Duration leak suspicion (LEAK_SUSPECT).", hand);

    ModelParams tank;
    tank.plateau_mbar = 1200.0; tank.wave_high_mbar = 1600.0; tank.wave_period_s = 30.0; tank.rate_down = 300.0;
    add("tank", "Tank filling",
        "plateau swings 1200..1600 mbar, OFF decay 300 mbar/s.",
        "Demand TANK; after Fon_Tank_Max_Duration leak suspicion.", tank);

    ModelParams stuck;
    stuck.relay_stuck = true; stuck.plateau_mbar = 4800.0;
    add("relay-stuck", "Relay stuck",
        "from the first ON the pressure keeps rising to 4800 mbar regardless of the relay.",
        "Overpressure alarm; state/relay setpoint and pressure contradict each other (the firmware cannot read the relay).", stuck);

    ModelParams fast;
    fast.rate_up = 3000.0; fast.rate_down = 3000.0;
    add("fast-cycle", "Fast cycling",
        "rise and decay at 3000 mbar/s (hysteresis band crossed in ~0.5 s).",
        "Fon_Min_On_Time/Fon_Min_Off_Time limit the cycle length; the start count protection applies.", fast);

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
            << "      Behaviour:    " << s.behaviour << "\n"
            << "      Expectation:  " << s.expectation << "\n";
    }
    return out.str();
}

}  // namespace fountainer::sim
