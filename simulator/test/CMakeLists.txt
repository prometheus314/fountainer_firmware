# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Tests des Drucksimulators: Modell/Szenarien/CLI (Catch2) und ein Dry-Run-
# Smoke ueber alle Szenarien. Alle Tests heissen sim_*, damit ctest -R '^sim_'
# sie vom (nicht gebauten) Framework-Test unterscheidet.
find_package(Catch2 3 REQUIRED)

add_executable(sim_unit_tests test_pressure_model.cpp test_scenarios_cli.cpp)
target_link_libraries(sim_unit_tests PRIVATE pressure_sim_core Catch2::Catch2WithMain)
add_test(NAME sim_unit_tests COMMAND sim_unit_tests)

add_test(NAME sim_dry_run_all
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_dry_run.sh $<TARGET_FILE:pressure_sim>)
