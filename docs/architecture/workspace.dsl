// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

workspace "Fountainer Firmware" "C4 model of the ESP32-S3 firmware of the Fountainer device (derived from the code)." {

    model {
        operator = person "Operator" "Monitors and controls the pump through the server; maintains scripts through the local web UI."
        technician = person "Service technician" "On-site diagnostics and maintenance (USB, local maintenance access)."

        server = softwareSystem "Fountainer server" "Device server (cloud): protocol v2.2, telemetry, control, logs, OTA images." "External"
        maintenance = softwareSystem "Maintenance client" "Local session (local_maintenance_client.py) on the same network as the device." "External"

        pump = softwareSystem "Pump" "Well pump, switched by a solid-state relay." "Hardware"
        pressure_sensor = softwareSystem "Pressure sensor" "0.5-4.5 V pressure sensor on the ADS1115 (I2C)." "Hardware"
        canbus = softwareSystem "CANopen master" "Optional CANopen master on the CAN bus (TWAI)." "Hardware"

        device = softwareSystem "Fountainer device" "ESP32-S3 with firmware: pressure-regulated pump control with remote maintenance." {

            fw = container "Firmware application" "Tasks for control, measurement, communication, logging and supervision." "C, ESP-IDF 5.5, FreeRTOS" {
                mainc = component "main" "Boot sequence, wiring (callbacks), task and watchdog tables, 5 s monitor." "src/main"
                taskmgr = component "task_manager" "Periodic tasks from the task table, runtime/stack monitoring." "src/components/task_manager"
                wdog = component "watchdog" "Supervision channels with staged recovery and reboot limiter." "src/components/watchdog"
                events = component "event_manager" "Publish/subscribe bus with its own dispatch task." "src/components/event_manager"
                dps = component "datapoints" "Datapoint catalogue (dp_list.def): RAM storage, validation, NVS persistence." "src/components/datapoints"
                logc = component "logging" "Structured log records: RAM ring, flash tier, repeat suppression." "src/components/logging"
                factory = component "factory_config" "Reads the device identity from the factory partition (fallback: compiled in)." "src/components/factory_config"
                core = component "core" "Reboot path, debug output, power management, data_store." "src/core"

                wlan = component "wlan_com" "Wi-Fi connection with backoff." "src/network"
                netcfg = component "network_config" "Network_* datapoints, backup, trial reboot with rollback." "src/network"
                link = component "link_quality" "Link score from RSSI and error counters, POOR/GOOD." "src/network"
                taskcom = component "task_com" "Binds the protocol to the device: dp_write, commands, log/history responses." "src/network"
                proto = component "clientside_protocol" "Protocol client v2.2: session, HMAC auth, WSS transport, TX queue." "src/components/clientside_protocol"
                local = component "local_server" "Local WSS server :4443 (mTLS) for maintenance sessions." "src/network/local_server"
                ota = component "ota_task" "Download, SHA-256 and signature check, slot switch." "src/network"

                pumptask = component "pump_task" "200 ms control loop: read pressure, state machine, relay." "src/device"
                pumpmgr = component "pump_manager" "Pure state machine: hysteresis, run times, dry run, demand classes." "src/device"
                measure = component "task_measure" "Chip temperature every 5 s." "src/device"
                hal = component "hal" "Board I/O: ADS1115, relay, status LEDs, CAN transceiver." "src/device"
                cmd = component "command" "RPCs: set_state, turn_on_duration, restart, reboot." "src/device"
                canopen = component "canopen" "CANopen slave: TWAI binding (canopen_task) and pure CiA 301 core (co_core)." "src/device, src/components/canopen"
                hist = component "pressure_history" "1 Hz pressure ring for backfilling the server chart." "src/components/pressure_history"
                selftest = component "selftest" "On-target self-test (test image only, FW_SELFTEST)." "src/selftest"
            }

            webui = container "Web UI" "HTTP page :80 with basic auth: edit, activate and reset the script." "C, esp_http_server (web_ui)"
            script = container "Script engine" "User script in JavaScript, own task with static arena and time limit." "C, Duktape 2.7 (scripting)"

            nvs = container "NVS" "Persistent datapoints (configuration, network, backup)." "Flash partition nvs" "Database"
            logstore = container "Flash log" "WARN+ records, survive reboot and power loss." "Flash partition logstore" "Database"
            factorynvs = container "Factory data" "Serial number, device_id, certificate/key, HMAC key (series production)." "Flash partition factory" "Database"
            scriptpart = container "Script storage" "Two slots for the user script." "Flash partition script" "Database"
            otaslots = container "App slots" "A/B firmware slots ota_0/ota_1 with otadata." "Flash partitions" "Database"
        }

        // System context
        operator -> server "Monitors and controls" "Admin web"
        operator -> device "Maintains scripts" "HTTP :80"
        technician -> maintenance "Uses"
        technician -> device "Flashes, reads console" "USB"
        device -> server "Connects, telemetry, logs, OTA" "WSS :8443 (mTLS + HMAC), HTTPS"
        maintenance -> device "Local session" "WSS :4443 (mTLS + HMAC)"
        device -> pump "Switches" "SSR"
        device -> pressure_sensor "Reads" "I2C/ADS1115"
        canbus -> device "Reads/writes datapoints" "CANopen (SDO/PDO)"

        // Container
        fw -> server "Protocol v2.2, OTA download" "WSS :8443, HTTPS"
        maintenance -> fw "Local session" "WSS :4443"
        operator -> webui "Operates" "HTTP :80"
        webui -> script "Save / activate / reset" "Script_Command"
        script -> fw "dp.get / dp.set / log" "Datapoint API"
        script -> scriptpart "Reads/writes script"
        fw -> nvs "Persists datapoints"
        fw -> logstore "Writes WARN+ records"
        fw -> factorynvs "Reads identity at boot"
        fw -> otaslots "Writes update to inactive slot"
        fw -> pump "Switches" "SSR"
        fw -> pressure_sensor "Reads" "I2C"
        canbus -> fw "SDO/PDO" "TWAI"

        // Components: communication & infrastructure
        mainc -> taskmgr "Starts periodic tasks"
        mainc -> wdog "Registers channels"
        taskmgr -> wdog "Heartbeats"
        wlan -> events "Wi-Fi connected/disconnected"
        events -> link "Session edges"
        events -> local "Start/stop with Wi-Fi"
        events -> logc "Events as log records"
        netcfg -> dps "Network_*, Backup_*"
        netcfg -> wlan "Configuration"
        taskcom -> proto "Configuration, callbacks"
        taskcom -> factory "Identity, keys"
        taskcom -> dps "dp_report / dp_write"
        taskcom -> ota "Starts update"
        taskcom -> cmd "Executes commands"
        local -> taskcom "Shared fill callbacks"
        proto -> server "Session, telemetry" "WSS :8443"
        ota -> server "Downloads image" "HTTPS"
        ota -> otaslots "Writes, activates"
        maintenance -> local "Local session" "WSS :4443"
        link -> dps "Net_*"
        dps -> nvs "Persistence"
        logc -> logstore "WARN+"
        factory -> factorynvs "Reads"
        core -> wlan "Clean shutdown before reboot"

        // Components: device logic
        taskmgr -> pumptask "200 ms"
        taskmgr -> measure "5 s"
        taskmgr -> canopen "10 ms"
        pumptask -> pumpmgr "Inputs, decision"
        pumptask -> hal "Read pressure, relay"
        pumptask -> hist "1 sample/s"
        pumptask -> dps "Fon_*"
        pumptask -> events "State, errors"
        measure -> hal "Chip temperature"
        measure -> dps "System_Temperature"
        cmd -> pumptask "set_state, restart"
        cmd -> core "Reboot"
        canopen -> dps "Object dictionary 0x2000+"
        canbus -> canopen "SDO/PDO, NMT" "TWAI"
        hal -> pump "SSR"
        hal -> pressure_sensor "I2C"
        script -> dps "dp.get / dp.set"
        selftest -> pumpmgr "Scenarios"
    }

    views {
        systemContext device "SystemContext" {
            include *
            autolayout lr
            description "The Fountainer device, its users, the server, the maintenance client and the connected hardware."
        }

        container device "Container" {
            include *
            autolayout lr
            description "Runtime building blocks and flash storage areas of the device."
        }

        component fw "Components-Communication" {
            include mainc taskmgr wdog events dps logc factory core wlan netcfg link taskcom proto local ota
            include server maintenance nvs logstore factorynvs otaslots
            autolayout lr
            description "Firmware application, part 1: infrastructure and communication (server, local maintenance access, OTA)."
        }

        component fw "Components-DeviceLogic" {
            include taskmgr pumptask pumpmgr measure hal cmd canopen hist dps events core selftest
            include script webui pump pressure_sensor canbus
            autolayout lr
            description "Firmware application, part 2: control, measurement, commands, CANopen and script engine integration."
        }

        styles {
            element "Person" {
                background #08427b
                color #ffffff
                shape Person
            }
            element "Software System" {
                background #1168bd
                color #ffffff
            }
            element "Container" {
                background #438dd5
                color #ffffff
            }
            element "Component" {
                background #85bbf0
                color #000000
            }
            element "External" {
                background #999999
                color #ffffff
            }
            element "Database" {
                shape Cylinder
            }
            element "Hardware" {
                background #6b6b6b
                color #ffffff
            }
        }
    }
}
