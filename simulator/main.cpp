// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// pressure_sim — Einstieg: CLI parsen, Simulator initialisieren, Framework
// starten, Szenario fahren, bis SIGINT/SIGTERM oder --duration.
#include <csignal>
#include <iostream>

#include "pressure_simulator.hpp"

namespace {
fountainer::sim::PressureSimulator* g_sim = nullptr;
// SIGINT/SIGTERM: nur das Stop-Flag setzen, aufgeraeumt wird in main().
void on_signal(int) { if (g_sim) g_sim->stop(); }
}  // namespace

// Exit-Code: 0 ok, 1 Initialisierung fehlgeschlagen, 2 Fehler in der Kommandozeile.
int main(int argc, char** argv)
{
    using namespace fountainer::sim;
    auto parsed = parse_cli(std::vector<std::string>(argv + 1, argv + argc));
    if (!parsed.error.empty()) {
        std::cerr << "pressure_sim: " << parsed.error << "\n\n" << usage();
        return 2;
    }
    if (parsed.options.help) {
        std::cout << usage();
        return 0;
    }
    if (parsed.options.list) {
        std::cout << "Szenarien:\n" << scenario_table();
        return 0;
    }

    PressureSimulator sim(parsed.options);
    g_sim = &sim;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    if (auto status = sim.init(); !status) {
        std::cerr << "pressure_sim: " << status.error().to_string() << '\n';
        return 1;
    }
    const int code = sim.run();
    sim.shutdown();
    g_sim = nullptr;
    return code;
}
