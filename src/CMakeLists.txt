# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Melowsyne Unipessoal Lda
# Hauptkomponente: Fountain-Controller, modular aufgebaut (Modularisation.md):
#   main/    Schluesselmodul — app_main, Task-Start + Ueberwachung (Monitor)
#   core/    Querschnitt — debug, data_store, power_mgmt, system (keine
#            Abhaengigkeit nach oben; Entkopplung ueber injizierte Hooks)
#   network/ WLAN, Protokollanbindung, OTA, Provisionierung (network.json, certs)
#   device/  austauschbare Geraeteschicht — HAL, Sensorik, Pumpenlogik, Kommandos
# Hierarchie: main -> {network, device} -> core -> (ESP-IDF/Komponenten).
# src/components/ enthaelt EIGENSTAENDIGE IDF-Komponenten (siehe Projekt-
# CMakeLists EXTRA_COMPONENT_DIRS) — aus dem Glob der Hauptkomponente
# ausschliessen, sonst wuerden deren Quellen doppelt kompiliert/gelinkt.
FILE(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.c)
list(FILTER app_sources EXCLUDE REGEX "/src/components/")

# network.json (Netzwerk-Provisionierung, siehe network_config.c) wird ueber
# platformio.ini eingebettet (board_build.embed_txtfiles) — das IDF-eigene
# EMBED_TXTFILES kollidiert mit dem PlatformIO-Build-Wrapper. Die Fallback-
# Erzeugung aus network.json.example uebernimmt tools/ensure_network_json.py.

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "." "main" "core" "network" "network/local_server" "device" "selftest"
    REQUIRES
        driver
        esp_wifi
        esp_event
        esp_netif
        esp_timer
        nvs_flash
        json
        factory_config
        datapoints
        event_manager
        task_manager
        logging
        pressure_history
        canopen
        watchdog
        clientside_protocol
        scripting
        web_ui
        esp_http_client
        esp_https_server
        esp_https_ota
        app_update
        esp_partition
        mbedtls
)
