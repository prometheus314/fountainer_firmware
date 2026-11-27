// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda

workspace "Fountainer Firmware" "C4-Modell der ESP32-S3-Firmware des Fountainer-Geraets (aus dem Code abgeleitet)." {

    model {
        betreiber = person "Betreiber" "Ueberwacht und steuert die Pumpe ueber den Server; pflegt Scripte ueber die lokale Web-UI."
        techniker = person "Servicetechniker" "Diagnose und Wartung vor Ort (USB, lokaler Wartungszugang)."

        server = softwareSystem "Fountainer-Server" "Geraeteserver (Cloud): Protokoll v2.2, Telemetrie, Steuerung, Logs, OTA-Images." "Extern"
        wartung = softwareSystem "Wartungsclient" "Lokale Session (local_maintenance_client.py) im selben Netz wie das Geraet." "Extern"

        pumpe = softwareSystem "Pumpe" "Brunnenpumpe, geschaltet ueber ein Solid-State-Relais." "Hardware"
        drucksensor = softwareSystem "Drucksensor" "0,5-4,5-V-Drucksensor am ADS1115 (I2C)." "Hardware"
        klima = softwareSystem "Klimasensor AM2302" "Umgebungstemperatur und -feuchte (1-Wire)." "Hardware"
        canbus = softwareSystem "CANopen-Master" "Optionaler CANopen-Master am CAN-Bus (TWAI)." "Hardware"

        geraet = softwareSystem "Fountainer-Geraet" "ESP32-S3 mit Firmware: druckgeregelte Pumpensteuerung mit Fernwartung." {

            fw = container "Firmware-Anwendung" "Tasks fuer Regelung, Messung, Kommunikation, Logging und Ueberwachung." "C, ESP-IDF 5.5, FreeRTOS" {
                mainc = component "main" "Bootsequenz, Verdrahtung (Callbacks), Task- und Watchdog-Tabellen, 5-s-Monitor." "src/main"
                taskmgr = component "task_manager" "Periodische Tasks aus der Task-Tabelle, Laufzeit-/Stack-Ueberwachung." "src/components/task_manager"
                wdog = component "watchdog" "Ueberwachungskanaele mit gestufter Erholung und Reboot-Bremse." "src/components/watchdog"
                events = component "event_manager" "Publish/Subscribe-Bus mit eigener Dispatch-Task." "src/components/event_manager"
                dps = component "datapoints" "Datenpunkt-Katalog (dp_list.def): RAM-Speicher, Validierung, NVS-Persistenz." "src/components/datapoints"
                logc = component "logging" "Strukturierte Log-Records: RAM-Ring, Flash-Stufe, Wiederholungs-Unterdrueckung." "src/components/logging"
                factory = component "factory_config" "Liest die Geraeteidentitaet aus der factory-Partition (Fallback: einkompiliert)." "src/components/factory_config"
                core = component "core" "Reboot-Pfad, Debug-Ausgabe, Power-Management, data_store." "src/core"

                wlan = component "wlan_com" "WLAN-Verbindung mit Backoff." "src/network"
                netcfg = component "network_config" "Network_*-Datenpunkte, Backup, Trial-Reboot mit Rollback." "src/network"
                link = component "link_quality" "Link-Score aus RSSI und Fehlerzaehlern, POOR/GOOD." "src/network"
                taskcom = component "task_com" "Bindet das Protokoll an Geraet: dp_write, Kommandos, Log-/Historien-Antworten." "src/network"
                proto = component "clientside_protocol" "Protokoll-Client v2.2: Session, HMAC-Auth, WSS-Transport, TX-Queue." "src/components/clientside_protocol"
                local = component "local_server" "Lokaler WSS-Server :4443 (mTLS) fuer Wartungssessions." "src/network/local_server"
                ota = component "ota_task" "Download, SHA-256- und Signaturpruefung, Slot-Umschaltung." "src/network"

                pumptask = component "pump_task" "200-ms-Regelschleife: Druck lesen, Zustandsautomat, Relais." "src/device"
                pumpmgr = component "pump_manager" "Reiner Zustandsautomat: Hysterese, Laufzeiten, Trockenlauf, Bedarfsklassen." "src/device"
                measure = component "task_measure" "Klimamessung im 5-s-Takt." "src/device"
                hal = component "hal" "Board-I/O: ADS1115, Relais, Status-LEDs, AM2302-Treiber." "src/device"
                cmd = component "command" "RPCs: set_state, turn_on_duration, restart, reboot." "src/device"
                canopen = component "canopen" "CANopen-Slave: TWAI-Bindung (canopen_task) und reiner CiA-301-Kern (co_core)." "src/device, src/components/canopen"
                hist = component "pressure_history" "1-Hz-Druckring fuer das Nachladen der Server-Grafik." "src/components/pressure_history"
                selftest = component "selftest" "On-Target-Selbsttest (nur Test-Image, FW_SELFTEST)." "src/selftest"
            }

            webui = container "Web-UI" "HTTP-Seite :80 mit Basic-Auth: Script bearbeiten, aktivieren, zuruecksetzen." "C, esp_http_server (web_ui)"
            script = container "Script-Engine" "Benutzer-Script in JavaScript, eigene Task mit statischer Arena und Zeitlimit." "C, Duktape 2.7 (scripting)"

            nvs = container "NVS" "Persistente Datenpunkte (Konfiguration, Netzwerk, Backup)." "Flash-Partition nvs" "Datenbank"
            logstore = container "Flash-Log" "WARN+-Records, ueberstehen Reboot und Stromausfall." "Flash-Partition logstore" "Datenbank"
            factorynvs = container "Factory-Daten" "Seriennummer, device_id, Zertifikat/Key, HMAC-Key (Serienfertigung)." "Flash-Partition factory" "Datenbank"
            scriptpart = container "Script-Speicher" "Zwei Slots fuer das Benutzer-Script." "Flash-Partition script" "Datenbank"
            otaslots = container "App-Slots" "A/B-Firmware-Slots ota_0/ota_1 mit otadata." "Flash-Partitionen" "Datenbank"
        }

        // Systemkontext
        betreiber -> server "Ueberwacht und steuert" "Admin-Web"
        betreiber -> geraet "Pflegt Scripte" "HTTP :80"
        techniker -> wartung "Benutzt"
        techniker -> geraet "Flasht, liest Konsole" "USB"
        geraet -> server "Verbindet sich, Telemetrie, Logs, OTA" "WSS :8443 (mTLS + HMAC), HTTPS"
        wartung -> geraet "Lokale Session" "WSS :4443 (mTLS + HMAC)"
        geraet -> pumpe "Schaltet" "SSR"
        geraet -> drucksensor "Liest" "I2C/ADS1115"
        geraet -> klima "Liest" "1-Wire"
        canbus -> geraet "Liest/schreibt Datenpunkte" "CANopen (SDO/PDO)"

        // Container
        fw -> server "Protokoll v2.2, OTA-Download" "WSS :8443, HTTPS"
        wartung -> fw "Lokale Session" "WSS :4443"
        betreiber -> webui "Bedient" "HTTP :80"
        webui -> script "Speichern / Aktivieren / Zuruecksetzen" "Script_Command"
        script -> fw "dp.get / dp.set / log" "Datenpunkt-API"
        script -> scriptpart "Liest/schreibt Script"
        fw -> nvs "Persistiert Datenpunkte"
        fw -> logstore "Schreibt WARN+-Records"
        fw -> factorynvs "Liest Identitaet beim Boot"
        fw -> otaslots "Schreibt Update in inaktiven Slot"
        fw -> pumpe "Schaltet" "SSR"
        fw -> drucksensor "Liest" "I2C"
        fw -> klima "Liest" "1-Wire"
        canbus -> fw "SDO/PDO" "TWAI"

        // Komponenten: Kommunikation & Infrastruktur
        mainc -> taskmgr "Startet periodische Tasks"
        mainc -> wdog "Registriert Kanaele"
        taskmgr -> wdog "Heartbeats"
        wlan -> events "WLAN verbunden/getrennt"
        events -> link "Session-Flanken"
        events -> local "Start/Stop bei WLAN"
        events -> logc "Events als Log-Records"
        netcfg -> dps "Network_*, Backup_*"
        netcfg -> wlan "Konfiguration"
        taskcom -> proto "Konfiguration, Callbacks"
        taskcom -> factory "Identitaet, Keys"
        taskcom -> dps "dp_report / dp_write"
        taskcom -> ota "Startet Update"
        taskcom -> cmd "Fuehrt Kommandos aus"
        local -> taskcom "Gemeinsame Fuell-Callbacks"
        proto -> server "Session, Telemetrie" "WSS :8443"
        ota -> server "Laedt Image" "HTTPS"
        ota -> otaslots "Schreibt, aktiviert"
        wartung -> local "Lokale Session" "WSS :4443"
        link -> dps "Net_*"
        dps -> nvs "Persistenz"
        logc -> logstore "WARN+"
        factory -> factorynvs "Liest"
        core -> wlan "Sauberer Abbau vor Reboot"

        // Komponenten: Geraetelogik
        taskmgr -> pumptask "200 ms"
        taskmgr -> measure "5 s"
        taskmgr -> canopen "10 ms"
        pumptask -> pumpmgr "Eingaben, Entscheidung"
        pumptask -> hal "Druck lesen, Relais"
        pumptask -> hist "1 Sample/s"
        pumptask -> dps "Fon_*"
        pumptask -> events "Zustand, Fehler"
        measure -> hal "AM2302"
        measure -> dps "Ambient_*"
        cmd -> pumptask "set_state, restart"
        cmd -> core "Reboot"
        canopen -> dps "Objektverzeichnis 0x2000+"
        canbus -> canopen "SDO/PDO, NMT" "TWAI"
        hal -> pumpe "SSR"
        hal -> drucksensor "I2C"
        hal -> klima "1-Wire"
        script -> dps "dp.get / dp.set"
        selftest -> pumpmgr "Szenarien"
    }

    views {
        systemContext geraet "Systemkontext" {
            include *
            autolayout lr
            description "Das Fountainer-Geraet, seine Nutzer, der Server, der Wartungsclient und die angeschlossene Hardware."
        }

        container geraet "Container" {
            include *
            autolayout lr
            description "Laufzeitbausteine und Flash-Speicherbereiche des Geraets."
        }

        component fw "Komponenten-Kommunikation" {
            include mainc taskmgr wdog events dps logc factory core wlan netcfg link taskcom proto local ota
            include server wartung nvs logstore factorynvs otaslots
            autolayout lr
            description "Firmware-Anwendung, Teil 1: Infrastruktur und Kommunikation (Server, lokaler Wartungszugang, OTA)."
        }

        component fw "Komponenten-Geraetelogik" {
            include taskmgr pumptask pumpmgr measure hal cmd canopen hist dps events core selftest
            include script webui pumpe drucksensor klima canbus
            autolayout lr
            description "Firmware-Anwendung, Teil 2: Regelung, Messung, Kommandos, CANopen und Anbindung der Script-Engine."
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
            element "Extern" {
                background #999999
                color #ffffff
            }
            element "Datenbank" {
                shape Cylinder
            }
            element "Hardware" {
                background #6b6b6b
                color #ffffff
            }
        }
    }
}
