# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Tests of the pressure simulator: model/scenarios/CLI (Catch2) and a dry-run
# smoke test over all scenarios. All tests are named sim_* so that
# ctest -R '^sim_' tells them apart from the (not built) framework test.
find_package(Catch2 3 REQUIRED)

add_executable(sim_unit_tests test_pressure_model.cpp test_scenarios_cli.cpp)
target_link_libraries(sim_unit_tests PRIVATE pressure_sim_core Catch2::Catch2WithMain)
add_test(NAME sim_unit_tests COMMAND sim_unit_tests)

add_test(NAME sim_dry_run_all
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/smoke_dry_run.sh $<TARGET_FILE:pressure_sim>)
