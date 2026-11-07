// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// PressureSimulator — die eine Klasse des Programms: haelt Client, Modell,
// Takt, Statuszeile und CSV. main() parst die CLI, ruft init()/run()/
// shutdown() und reicht SIGINT als stop() durch.
//
// Takt (Default 500 ms): je Takt EIN dp_write (Fon_Pressure_Value, alle
// 10 Takte zusaetzlich Fon_Pressure_Manual=1 als Re-Assert nach Reboot/
// Reconnect); Relais/Zustand/Fault/Istdruck kommen ueber den Poller des
// Frameworks (Default 1 s, ein gebuendelter dp_read). Zusammen ~3 req/s —
// unter dem Rate-Budget des Frameworks (4 req/s) und dem Firmware-Limit.
#pragma once

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include <fountainer/client.hpp>
#include <fountainer/config.hpp>
#include <fountainer/datapoints/restore_guard.hpp>

#include "cli.hpp"
#include "pressure_model.hpp"
#include "scenarios.hpp"

namespace fountainer::sim {

constexpr const char* kDevkitId = "esp32-441bf6cef784";
constexpr const char* kProductionId = "esp32-a1b2c3d4e5f6";
constexpr const char* kProductionHost = "192.168.1.51";

class PressureSimulator {
public:
    // Haelt nur die Optionen fest; der Destruktor ruft shutdown().
    explicit PressureSimulator(Options options);
    ~PressureSimulator();
    PressureSimulator(const PressureSimulator&) = delete;
    PressureSimulator& operator=(const PressureSimulator&) = delete;

    // Szenario aufloesen, Config laden, Client bauen, Sicherheitscheck,
    // verbinden, Override-Baseline sichern, Modus setzen, Override an.
    [[nodiscard]] Status init();
    // Schleife bis stop() oder --duration; Rueckgabe = Exit-Code.
    int run();
    // Signalsicher.
    void stop() noexcept { stop_ = true; }
    // Override zurueck (RestoreGuard), Pumpe Off (falls Modus gesetzt), trennen.
    void shutdown();

    // Modellparameter bzw. Szenario des Laufs (gueltig nach init()).
    [[nodiscard]] const ModelParams& params() const noexcept { return params_; }
    [[nodiscard]] const Scenario& scenario() const noexcept { return scenario_; }

private:
    struct DeviceView {
        bool relay = false;
        int state = -1;      // Fon_Current_State (0..5), -1 = unbekannt
        int fault = -1;      // Fon_Fault_Code
        double pressure_bar = 0.0;   // Fon_Current_Pressure (Rohwert = unser Sollwert)
        double filtered_bar = 0.0;   // Fon_Pressure_Filtered (EMA der Regelung)
        bool fresh = false;
    };

    // Framework-Config (JSON) lesen, ohne die Dateipfade zu pruefen.
    [[nodiscard]] Result<Config> read_config() const;
    // Config laden, Sicherheitsnetz pruefen, Client samt TLS/HMAC aufbauen.
    [[nodiscard]] Status build_client();
    // Pumpenmodus laut --auto/--manual-on/--off setzen.
    [[nodiscard]] Status apply_mode();
    // --set-limits: Min/Max (und bei Bedarf die Alarmgrenzen) fuer den Lauf setzen.
    [[nodiscard]] Status apply_limits();
    // Gelatchten Fault quittieren, falls einer ansteht.
    [[nodiscard]] Status ack_fault();
    // Docker-Pfad /certs/... bzw. /secrets/... auf den Host abbilden.
    [[nodiscard]] std::string remap(const std::string& path) const;
    // Ein Takt: Modell rechnen, Wert schreiben, Statuszeile/CSV.
    void tick(double dt_s);
    // Relais/Zustand/Fault/Druck aus dem Poller-Cache (Dry-Run: eigener Regler).
    [[nodiscard]] DeviceView device_view();
    // Hysterese-Regler des Dry-Runs.
    void dry_run_controller(double dt_s, double mbar);
    // Statuszeile ausgeben (force: unabhaengig vom Sekundenraster).
    void status_line(const DeviceView& view, double mbar, bool force);
    // CSV-Zeile schreiben, falls --csv gesetzt ist.
    void csv_line(const DeviceView& view, double mbar);

    Options opt_;
    Scenario scenario_;
    ModelParams params_;
    std::optional<PressureModel> model_;
    std::unique_ptr<Client> client_;
    std::optional<DatapointRestoreGuard> guard_;          // Override-Punkte
    std::optional<DatapointRestoreGuard> limits_guard_;   // Druckschwellen (--set-limits)
    Subscription connection_sub_;
    Subscription alert_sub_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> reassert_{true};
    std::atomic<bool> connected_{false};
    bool mode_changed_ = false;
    std::ofstream csv_;
    std::chrono::steady_clock::time_point started_{};
    double sim_time_s_ = 0.0;
    double last_status_s_ = -1.0;
    std::uint64_t ticks_ = 0;
    std::uint64_t writes_ok_ = 0;
    std::uint64_t writes_failed_ = 0;
    std::string last_error_;
    // Dry-Run-Regler (Hysterese mit Mindestzeiten)
    bool dry_relay_ = false;
    double dry_since_s_ = 0.0;
    double dry_min_bar_ = 2.0;
    double dry_max_bar_ = 3.5;
    std::string config_dir_;
};

// Klartext zu Fon_Current_State bzw. Fon_Fault_Code ("?" = unbekannt).
[[nodiscard]] std::string_view state_name(int state);
[[nodiscard]] std::string_view fault_name(int fault);

}  // namespace fountainer::sim
