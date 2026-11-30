// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// pressure_sim — entry point: parse the CLI, initialise the simulator, start
// the framework, run the scenario until SIGINT/SIGTERM or --duration.
#include <csignal>
#include <iostream>

#include "pressure_simulator.hpp"

namespace {
fountainer::sim::PressureSimulator* g_sim = nullptr;
// SIGINT/SIGTERM: only set the stop flag, cleanup happens in main().
void on_signal(int) { if (g_sim) g_sim->stop(); }
}  // namespace

// Exit code: 0 ok, 1 initialisation failed, 2 command line error.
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
        std::cout << "Scenarios:\n" << scenario_table();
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
