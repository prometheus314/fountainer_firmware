// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// PressureSimulator — the one class of the program: holds client, model,
// tick loop, status line and CSV. main() parses the CLI, calls init()/run()/
// shutdown() and passes SIGINT on as stop().
//
// Tick (default 500 ms): ONE dp_write per tick (Fon_Pressure_Value, every
// 10 ticks additionally Fon_Pressure_Manual=1 as re-assert after reboot/
// reconnect); relay/state/fault/actual pressure come from the framework's
// poller (default 1 s, one bundled dp_read). Together ~3 req/s — below the
// framework's rate budget (4 req/s) and the firmware limit.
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

constexpr const char* kTestDeviceId = "esp32-441bf6cef784";
constexpr const char* kProductionId = "esp32-a1b2c3d4e5f6";
constexpr const char* kProductionHost = "192.168.1.51";

class PressureSimulator {
public:
    // Only stores the options; the destructor calls shutdown().
    explicit PressureSimulator(Options options);
    ~PressureSimulator();
    PressureSimulator(const PressureSimulator&) = delete;
    PressureSimulator& operator=(const PressureSimulator&) = delete;

    // Resolve the scenario, load the config, build the client, safety check,
    // connect, save the override baseline, set the mode, override on.
    [[nodiscard]] Status init();
    // Loop until stop() or --duration; return value = exit code.
    int run();
    // Signal-safe.
    void stop() noexcept { stop_ = true; }
    // Override back (RestoreGuard), pump Off (if a mode was set), disconnect.
    void shutdown();

    // Model parameters / scenario of the run (valid after init()).
    [[nodiscard]] const ModelParams& params() const noexcept { return params_; }
    [[nodiscard]] const Scenario& scenario() const noexcept { return scenario_; }

private:
    struct DeviceView {
        bool relay = false;
        int state = -1;      // Fon_Current_State (0..5), -1 = unknown
        int fault = -1;      // Fon_Fault_Code
        double pressure_bar = 0.0;   // Fon_Current_Pressure (raw value = our setpoint)
        double filtered_bar = 0.0;   // Fon_Pressure_Filtered (EMA of the control loop)
        bool fresh = false;
    };

    // Read the framework config (JSON) without checking the file paths.
    [[nodiscard]] Result<Config> read_config() const;
    // Load the config, check the safety net, build the client incl. TLS/HMAC.
    [[nodiscard]] Status build_client();
    // Set the pump mode according to --auto/--manual-on/--off.
    [[nodiscard]] Status apply_mode();
    // --set-limits: set min/max (and the alarm limits if needed) for the run.
    [[nodiscard]] Status apply_limits();
    // Acknowledge a latched fault if one is pending.
    [[nodiscard]] Status ack_fault();
    // Map the Docker path /certs/... or /secrets/... to the host.
    [[nodiscard]] std::string remap(const std::string& path) const;
    // One tick: compute the model, write the value, status line/CSV.
    void tick(double dt_s);
    // Relay/state/fault/pressure from the poller cache (dry run: own controller).
    [[nodiscard]] DeviceView device_view();
    // Hysteresis controller of the dry run.
    void dry_run_controller(double dt_s, double mbar);
    // Print the status line (force: regardless of the one-second grid).
    void status_line(const DeviceView& view, double mbar, bool force);
    // Write a CSV line if --csv is set.
    void csv_line(const DeviceView& view, double mbar);

    Options opt_;
    Scenario scenario_;
    ModelParams params_;
    std::optional<PressureModel> model_;
    std::unique_ptr<Client> client_;
    std::optional<DatapointRestoreGuard> guard_;          // override points
    std::optional<DatapointRestoreGuard> limits_guard_;   // pressure thresholds (--set-limits)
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
    // Dry-run controller (hysteresis with minimum times)
    bool dry_relay_ = false;
    double dry_since_s_ = 0.0;
    double dry_min_bar_ = 2.0;
    double dry_max_bar_ = 3.5;
    std::string config_dir_;
};

// Plain text for Fon_Current_State / Fon_Fault_Code ("?" = unknown).
[[nodiscard]] std::string_view state_name(int state);
[[nodiscard]] std::string_view fault_name(int fault);

}  // namespace fountainer::sim
