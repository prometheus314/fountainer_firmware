// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Kommandozeile des Drucksimulators.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pressure_model.hpp"

namespace fountainer::sim {

enum class PumpMode { Keep, Auto, ManualOn, Off };

struct Options {
    std::string config;                 // Framework-Client-Config (JSON)
    std::string scenario = "normal";
    bool list = false;
    bool help = false;
    bool dry_run = false;               // ohne Geraet: Modell + Hysterese-Regler
    double speed = 1.0;                 // nur dry-run: Zeitraffer
    int tick_ms = 500;                  // Schreibtakt Fon_Pressure_Value
    int poll_ms = 1000;                 // Lesetakt Relais/Zustand/Fault/Druck
    double duration_s = 0.0;            // 0 = endlos
    std::string csv;
    bool verbose = false;
    std::string log_level = "warn";
    PumpMode mode = PumpMode::Keep;
    bool force = false;                 // anderes Geraet als das Devkit zulassen
    bool ack_fault = false;             // gelatchten Fault beim Start quittieren (Fon_Fault_Ack)
    std::optional<std::pair<double, double>> limits;   // Fon_Min/Max_Pressure [bar] fuer den Lauf (Ende: Baseline)
    std::uint32_t seed = 1;
    std::string certs_root;             // ersetzt /certs/... aus der Config
    std::string secrets_root;           // ersetzt /secrets/... aus der Config

    // Modell-Overrides (nur gesetzte Werte ueberschreiben das Szenario)
    std::optional<double> plateau, floor, rate_up, rate_down, noise, period, hold, drop_to, drop_rate,
        wave_high, coast, break_after, break_to, glitch_period, glitch_len;
};

struct ParseResult {
    Options options;
    std::string error;   // leer = ok
};

// Argumente (ohne argv[0]) auswerten; Werte als "--opt wert" oder "--opt=wert".
// Bei Fehleingaben steht der Grund in ParseResult::error.
[[nodiscard]] ParseResult parse_cli(const std::vector<std::string>& args);
// Hilfetext fuer --help und fuer Fehlermeldungen.
[[nodiscard]] std::string usage();

// Szenario-Parameter + CLI-Overrides -> fertige Modellparameter.
[[nodiscard]] ModelParams apply_overrides(ModelParams params, const Options& options);

}  // namespace fountainer::sim
