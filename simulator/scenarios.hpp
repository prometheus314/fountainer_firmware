// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Szenario-Registry des Drucksimulators: jedes Szenario ist eine
// Parametrierung des Modells plus die erwartete Firmware-Reaktion.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pressure_model.hpp"

namespace fountainer::sim {

struct Scenario {
    std::string name;
    std::string title;         // Kurzbeschreibung (Szenario-Name)
    std::string behaviour;     // was der Simulator tut
    std::string expectation;   // was die Firmware daraufhin tun sollte
    ModelParams params;
};

// Alle Szenarien in fester Reihenfolge (einmal aufgebaut, danach unveraenderlich).
[[nodiscard]] const std::vector<Scenario>& all_scenarios();
// Szenario nach exaktem Namen; nullptr, wenn es keines gibt.
[[nodiscard]] const Scenario* find_scenario(std::string_view name);
// Mehrzeilige Uebersicht (Name, Titel, Verhalten, Erwartung).
[[nodiscard]] std::string scenario_table();   // fuer --list

}  // namespace fountainer::sim
