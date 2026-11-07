# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
#
# Drucksimulator: Linux-CLI auf der Public
# API des fountainer_client_framework, steuert das Devkit ueber WLAN mit den
# Override-Datenpunkten Fon_Pressure_Manual/Fon_Pressure_Value.
#
#   cmake -S . -B ~/.cache/fountainer_build/simulator -G Ninja
#   cmake --build ~/.cache/fountainer_build/simulator
#   ctest --test-dir ~/.cache/fountainer_build/simulator -R '^sim_'
#
# Das Framework kommt als Unterprojekt (EXCLUDE_FROM_ALL: nur die Bibliotheken).
cmake_minimum_required(VERSION 3.20)
project(fountainer_pressure_sim LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(FOUNTAINER_FRAMEWORK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../fountainer_client_framework"
    CACHE PATH "Quellordner des fountainer_client_framework")
set(FOUNTAINER_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${FOUNTAINER_FRAMEWORK_DIR} framework EXCLUDE_FROM_ALL)

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)

add_library(pressure_sim_core STATIC scenarios.cpp cli.cpp pressure_simulator.cpp)
target_include_directories(pressure_sim_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pressure_sim_core PUBLIC fountainer::client)

add_executable(pressure_sim main.cpp)
target_link_libraries(pressure_sim PRIVATE pressure_sim_core)

option(SIM_BUILD_TESTS "Simulator-Tests bauen" ON)
if(SIM_BUILD_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()
