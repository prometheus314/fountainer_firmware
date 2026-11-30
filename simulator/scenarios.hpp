// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Scenario registry of the pressure simulator: each scenario is a
// parameter set of the model plus the expected firmware reaction.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pressure_model.hpp"

namespace fountainer::sim {

struct Scenario {
    std::string name;
    std::string title;         // short description (scenario name)
    std::string behaviour;     // what the simulator does
    std::string expectation;   // what the firmware should do in response
    ModelParams params;
};

// All scenarios in fixed order (built once, immutable afterwards).
[[nodiscard]] const std::vector<Scenario>& all_scenarios();
// Scenario by exact name; nullptr if there is none.
[[nodiscard]] const Scenario* find_scenario(std::string_view name);
// Multi-line overview (name, title, behaviour, expectation).
[[nodiscard]] std::string scenario_table();   // for --list

}  // namespace fountainer::sim
