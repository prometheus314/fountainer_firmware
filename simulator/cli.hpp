// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Command line of the pressure simulator.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pressure_model.hpp"

namespace fountainer::sim {

enum class PumpMode { Keep, Auto, ManualOn, Off };

struct Options {
    std::string config;                 // framework client config (JSON)
    std::string scenario = "normal";
    bool list = false;
    bool help = false;
    bool dry_run = false;               // without device: model + hysteresis controller
    double speed = 1.0;                 // dry-run only: time lapse
    int tick_ms = 500;                  // write period of Fon_Pressure_Value
    int poll_ms = 1000;                 // read period of relay/state/fault/pressure
    double duration_s = 0.0;            // 0 = endless
    std::string csv;
    bool verbose = false;
    std::string log_level = "warn";
    PumpMode mode = PumpMode::Keep;
    bool force = false;                 // allow a device other than the test device
    bool ack_fault = false;             // acknowledge a latched fault at start (Fon_Fault_Ack)
    std::optional<std::pair<double, double>> limits;   // Fon_Min/Max_Pressure [bar] for the run (end: baseline)
    std::uint32_t seed = 1;
    std::string certs_root;             // replaces /certs/... from the config
    std::string secrets_root;           // replaces /secrets/... from the config

    // Model overrides (only values that are set override the scenario)
    std::optional<double> plateau, floor, rate_up, rate_down, noise, period, hold, drop_to, drop_rate,
        wave_high, coast, break_after, break_to, glitch_period, glitch_len;
};

struct ParseResult {
    Options options;
    std::string error;   // empty = ok
};

// Parse the arguments (without argv[0]); values as "--opt value" or "--opt=value".
// On bad input the reason is in ParseResult::error.
[[nodiscard]] ParseResult parse_cli(const std::vector<std::string>& args);
// Help text for --help and for error messages.
[[nodiscard]] std::string usage();

// Scenario parameters + CLI overrides -> final model parameters.
[[nodiscard]] ModelParams apply_overrides(ModelParams params, const Options& options);

}  // namespace fountainer::sim
