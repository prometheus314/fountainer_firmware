// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "pressure_simulator.hpp"

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <thread>

#include <fstream>

#include <nlohmann/json.hpp>

#include <fountainer/config.hpp>
#include <fountainer/datapoints/generated.hpp>
#include <fountainer/logging/logger.hpp>

namespace fountainer::sim {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

// Plain text for Fon_Current_State (dp_state_t), "?" for unknown values.
std::string_view state_name(int state)
{
    switch (state) {   // dp_state_t of the firmware (datapoints.h)
    case 0: return "INIT";
    case 1: return "OFF";
    case 2: return "ON";
    case 3: return "AUTO";
    case 4: return "MANUAL";
    case 5: return "FAULT";
    default: return "?";
    }
}

// Plain text for Fon_Fault_Code (pm_fault_t), "?" for unknown values.
std::string_view fault_name(int fault)
{
    switch (fault) {   // pm_fault_t of the firmware (pump_manager.h)
    case 0: return "none";
    case 1: return "SENSOR";
    case 2: return "CRITICAL_LOW";
    case 3: return "MAX_RUNTIME";
    case 4: return "DRY_RUN";
    case 5: return "TOO_MANY_STARTS";
    default: return "?";
    }
}

namespace {

// true if host is an IPv4/IPv6 address instead of a DNS name.
bool is_ip_literal(const std::string& host)
{
    return host.find_first_not_of("0123456789.") == std::string::npos || host.find(':') != std::string::npos;
}

// Format a number with two decimal places.
std::string two(double value)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", value);
    return buf;
}

}  // namespace

// Only takes over the options; everything else happens in init().
PressureSimulator::PressureSimulator(Options options) : opt_(std::move(options)) {}

// Cleans up if shutdown() was not called explicitly (e.g. init() failure).
PressureSimulator::~PressureSimulator()
{
    shutdown();
}

// Maps the config's Docker paths /certs/... and /secrets/... to the host
// (--certs-root/--secrets-root, else environment variable, else relative to the
// config). Existing paths stay unchanged.
std::string PressureSimulator::remap(const std::string& path) const
{
    if (fs::exists(path)) return path;
    auto replace_root = [&](const char* prefix, const std::string& root) -> std::optional<std::string> {
        const std::string p(prefix);
        if (path.rfind(p, 0) != 0) return std::nullopt;
        return root + "/" + path.substr(p.size());
    };
    std::string certs = opt_.certs_root;
    std::string secrets = opt_.secrets_root;
    if (certs.empty()) {
        if (const char* env = std::getenv("FOUNTAINER_CERTS_ROOT")) certs = env;
        else certs = config_dir_ + "/../../DO_NOT_COMMIT/CA";
    }
    if (secrets.empty()) {
        if (const char* env = std::getenv("FOUNTAINER_SECRETS_ROOT")) secrets = env;
        else secrets = config_dir_ + "/../../DO_NOT_COMMIT/production_secrets";
    }
    if (auto r = replace_root("/certs/", certs)) return *r;
    if (auto r = replace_root("/secrets/", secrets)) return *r;
    return path;
}

// Reads the same JSON config as fountainer-cli, but WITHOUT the file
// existence check of load_config(): the Docker paths /certs and /secrets
// are only mapped to the host afterwards via remap().
Result<Config> PressureSimulator::read_config() const
{
    std::ifstream in(opt_.config);
    if (!in) return fail(config_error(ErrorCode::FileNotReadable, "config not readable: " + opt_.config));
    nlohmann::json json = nlohmann::json::parse(in, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        return fail(config_error(ErrorCode::InvalidOption, "config is not a JSON object: " + opt_.config));
    }
    Config config;
    auto seconds = [](const nlohmann::json& o, const char* key, std::chrono::seconds fallback) {
        return o.contains(key) ? std::chrono::seconds(o.at(key).get<long>()) : fallback;
    };
    if (json.contains("device")) {
        const auto& d = json.at("device");
        config.device.host = d.value("host", "");
        config.device.port = static_cast<std::uint16_t>(d.value("port", 4443));
        config.device.path = d.value("path", "/ws");
        config.device.subprotocol = d.value("websocket_subprotocol", "fountain");
    }
    if (json.contains("tls")) {
        const auto& t = json.at("tls");
        config.tls.ca_file = t.value("ca_file", "");
        config.tls.client_cert_file = t.value("client_cert_file", "");
        config.tls.client_key_file = t.value("client_key_file", "");
        config.tls.verify_peer = t.value("verify_peer", true);
        config.tls.use_mtls = t.value("use_mtls", true);
        if (t.contains("verify_hostname")) {
            const auto& raw = t.at("verify_hostname");
            config.tls.verify_hostname = raw.is_boolean() ? (raw.get<bool>() ? "on" : "off") : raw.get<std::string>();
        }
    }
    if (json.contains("connection")) {
        const auto& c = json.at("connection");
        config.connection.auto_reconnect = c.value("auto_reconnect", true);
        config.connection.connect_timeout = seconds(c, "connect_timeout_s", config.connection.connect_timeout);
        config.connection.reconnect_initial = seconds(c, "reconnect_initial_s", config.connection.reconnect_initial);
        config.connection.reconnect_max = seconds(c, "reconnect_max_s", config.connection.reconnect_max);
        config.connection.idle_timeout = seconds(c, "idle_timeout_s", config.connection.idle_timeout);
    }
    if (json.contains("fountain")) {
        const auto& f = json.at("fountain");
        config.fountain.enabled = true;
        config.fountain.device_id = f.value("device_id", "");
        config.fountain.serial = f.value("serial", "");
        config.fountain.kid = f.value("kid", "1");
        config.fountain.hmac_key_file = f.value("hmac_key_file", "");
        config.fountain.handshake_timeout = seconds(f, "handshake_timeout_s", config.fountain.handshake_timeout);
    }
    if (config.device.host.empty()) return fail(config_error(ErrorCode::InvalidEndpoint, "config: device.host missing"));
    if (!config.fountain.enabled) return fail(config_error(ErrorCode::InvalidOption, "config: section fountain missing"));
    return config;
}

// Read the config, check the safety net (never the production pump, without
// --force only the test device), build the client with mTLS, HMAC and timeouts.
Status PressureSimulator::build_client()
{
    config_dir_ = fs::absolute(fs::path(opt_.config)).parent_path().string();
    auto loaded = read_config();
    if (!loaded) return fail(loaded.error());
    const Config& config = *loaded;

    // Safety net: never the production pump, without --force only the test device.
    if (config.device.host == kProductionHost || config.fountain.device_id == kProductionId) {
        return fail(config_error(ErrorCode::InvalidOption,
                                 "abort: the config points at the production pump — the simulator never touches it"));
    }
    if (config.fountain.device_id != kTestDeviceId && !opt_.force) {
        return fail(config_error(ErrorCode::InvalidOption,
                                 "config device '" + config.fountain.device_id + "' is not the test device " + kTestDeviceId +
                                     " (--force overrides)"));
    }

    client_ = std::make_unique<Client>(Endpoint{config.device.host, config.device.port, config.device.path,
                                                config.device.subprotocol});

    EndpointIdentityPolicy policy = EndpointIdentityPolicy::VerifyDnsName;
    if (config.tls.verify_hostname == "off" ||
        (config.tls.verify_hostname == "auto" && is_ip_literal(config.device.host))) {
        policy = EndpointIdentityPolicy::VerifyCertificateChainOnly;
    }
    auto tls = TlsCredentials::mutual_tls(remap(config.tls.ca_file), remap(config.tls.client_cert_file),
                                          remap(config.tls.client_key_file), policy);
    if (!config.tls.verify_peer) tls.set_unsafe_options(UnsafeTlsOptions{.disable_peer_verification = true});
    if (auto status = client_->security().set_tls(std::move(tls)); !status) return status;

    client_->security().set_expected_device_id(config.fountain.device_id);
    auto hmac = HmacCredentials::from_file(config.fountain.kid, remap(config.fountain.hmac_key_file));
    if (!hmac) return fail(hmac.error());
    if (auto status = client_->security().set_hmac(std::move(*hmac)); !status) return status;

    client_->options().connect_timeout = config.connection.connect_timeout;
    client_->options().transport_idle_timeout = config.connection.idle_timeout;
    client_->options().handshake_timeout = config.fountain.handshake_timeout;
    client_->options().reconnect.enabled = true;
    client_->options().reconnect.initial_delay = config.connection.reconnect_initial;
    client_->options().reconnect.max_delay = config.connection.reconnect_max;
    client_->options().default_request_timeout = std::chrono::milliseconds(std::max(1000, opt_.tick_ms * 3));
    return ok();
}

// Set the pump mode according to --auto/--manual-on/--off; remembers the
// change so that shutdown() sets Off again.
Status PressureSimulator::apply_mode()
{
    if (opt_.mode == PumpMode::Keep) return ok();
    const FountainState target = opt_.mode == PumpMode::Auto       ? FountainState::Auto
                                 : opt_.mode == PumpMode::ManualOn ? FountainState::On
                                                                   : FountainState::Off;
    auto result = client_->commands().set_state(target);
    if (!result) return fail(result.error());
    if (!result->applied()) {
        return fail(make_error(ErrorDomain::Protocol, ErrorCode::RemoteRejected,
                               "set_state rejected: " + result->error.value_or("?")));
    }
    mode_changed_ = true;
    return ok();
}

// Keep the firmware's pressure chain consistent: Alert_Low < Min < Max < Alert_High.
Status PressureSimulator::apply_limits()
{
    if (!opt_.limits) return ok();
    const auto [lo, hi] = *opt_.limits;
    auto guard = DatapointRestoreGuard::capture(client_->datapoints(), {"Fon_Min_Pressure", "Fon_Max_Pressure",
                                                                         "Fon_Alert_Low_Pressure", "Fon_Alert_High_Pressure"});
    if (!guard) return fail(guard.error());
    limits_guard_.emplace(std::move(*guard));
    const auto& base = limits_guard_->baseline();
    double alert_low = 0.3, alert_high = 4.5;
    if (auto v = base.get(dp::Fon_Alert_Low_Pressure)) alert_low = *v;
    if (auto v = base.get(dp::Fon_Alert_High_Pressure)) alert_high = *v;

    DatapointWriteSet changes;
    (void)changes.set(dp::Fon_Min_Pressure, static_cast<float>(lo));
    (void)changes.set(dp::Fon_Max_Pressure, static_cast<float>(hi));
    if (alert_low >= lo) (void)changes.set(dp::Fon_Alert_Low_Pressure, static_cast<float>(std::max(0.1, lo - 0.5)));
    if (alert_high <= hi) (void)changes.set(dp::Fon_Alert_High_Pressure, static_cast<float>(hi + 1.0));
    auto result = client_->datapoints().write(changes);
    if (!result) return fail(result.error());
    if (!result->applied()) {
        std::string why;
        for (const auto& e : result->errors) why += " " + e.datapoint + ":" + e.reason;
        return fail(make_error(ErrorDomain::Protocol, ErrorCode::RemoteRejected, "thresholds rejected:" + why));
    }
    dry_min_bar_ = lo;
    dry_max_bar_ = hi;
    std::cout << "Thresholds for the run: min " << two(lo) << " bar, max " << two(hi) << " bar (baseline is restored at the end)\n";
    return ok();
}

// Acknowledge a latched fault (Fon_Fault_Ack=1) if one is pending.
Status PressureSimulator::ack_fault()
{
    auto fault = client_->datapoints().read(dp::Fon_Fault_Code);
    if (!fault) return fail(fault.error());
    if (*fault == 0) return ok();
    std::cout << "Acknowledging latched fault " << fault_name(*fault) << " (Fon_Fault_Ack=1)\n";
    auto result = client_->datapoints().write(dp::Fon_Fault_Ack, std::uint8_t{1});
    if (!result) return fail(result.error());
    if (!result->applied()) return fail(make_error(ErrorDomain::Protocol, ErrorCode::RemoteRejected, "Fon_Fault_Ack rejected"));
    return ok();
}

// See the header: scenario, CSV, (except in the dry run) connection, baseline,
// thresholds, override, settling of the firmware EMA, mode, poller.
Status PressureSimulator::init()
{
    const Scenario* scenario = find_scenario(opt_.scenario);
    if (scenario == nullptr) {
        return fail(config_error(ErrorCode::InvalidOption, "unknown scenario '" + opt_.scenario + "' (--list)"));
    }
    scenario_ = *scenario;
    params_ = apply_overrides(scenario_.params, opt_);
    model_.emplace(params_, opt_.seed);

    if (!opt_.csv.empty()) {
        csv_.open(opt_.csv, std::ios::trunc);
        if (!csv_) return fail(config_error(ErrorCode::FileNotReadable, "CSV not writable: " + opt_.csv));
        csv_ << "t_s,relay,state,fault,p_sim_mbar,p_dev_mbar,phase,p_filtered_mbar\n";
    }

    std::cout << "Scenario " << scenario_.name << " — " << scenario_.title << "\n  " << scenario_.behaviour
              << "\n  Expectation: " << scenario_.expectation << "\n";

    if (opt_.dry_run) {
        std::cout << "Dry run without device (hysteresis controller " << two(dry_min_bar_) << ".." << two(dry_max_bar_)
                  << " bar, time lapse x" << opt_.speed << ")\n";
        return ok();
    }

    log::set_level(opt_.log_level);
    if (auto status = build_client(); !status) return status;

    auto info = client_->connect();
    if (!info) return fail(info.error());
    connected_ = true;
    std::cout << "Connected to " << info->device_id << " (fw " << info->firmware_version << ")\n";

    connection_sub_ = client_->events().on_connection_state([this](const ConnectionStateChange& change) {
        connected_ = change.current == ClientState::Ready;
        if (change.current == ClientState::Ready) reassert_ = true;   // renew the override after a reconnect
        if (change.cause) std::cerr << "[connection] " << to_string(change.current) << ": " << change.cause->to_string() << '\n';
    });
    alert_sub_ = client_->events().on_device_alert([](const DeviceAlert& alert) {
        std::cerr << "[alert] " << alert.code << " " << alert.datapoint << "=" << (alert.value ? two(*alert.value) : "?")
                  << " " << alert.detail << '\n';
    });

    // Firmware thresholds for the status line.
    if (auto limits = client_->datapoints().read(dp::Fon_Min_Pressure, dp::Fon_Max_Pressure)) {
        if (auto v = limits->get(dp::Fon_Min_Pressure)) dry_min_bar_ = *v;
        if (auto v = limits->get(dp::Fon_Max_Pressure)) dry_max_bar_ = *v;
        std::cout << "Firmware thresholds: min " << two(dry_min_bar_) << " bar, max " << two(dry_max_bar_) << " bar\n";
    }

    // Save the baseline of the override points: destructor/shutdown() restores it.
    auto guard = DatapointRestoreGuard::capture(client_->datapoints(), {"Fon_Pressure_Manual", "Fon_Pressure_Value"});
    if (!guard) return fail(guard.error());
    guard_.emplace(std::move(*guard));

    if (auto status = apply_limits(); !status) return status;

    // Enable the override BEFORE acknowledging: otherwise the missing sensor latches again at once.
    {
        DatapointWriteSet on;
        (void)on.set(dp::Fon_Pressure_Manual, true);
        (void)on.set(dp::Fon_Pressure_Value, static_cast<float>(params_.floor_mbar / 1000.0));
        auto result = client_->datapoints().write(on);
        if (!result) return fail(result.error());
        if (!result->applied()) return fail(make_error(ErrorDomain::Protocol, ErrorCode::RemoteRejected, "override rejected"));
        reassert_ = false;
    }
    // The firmware's EMA (Fon_Pressure_Filtered) must have reached the start
    // value before acknowledging/starting: otherwise the firmware sees a
    // drop from the old level (e.g. 3.5 bar from the last run) and latches
    // CRITICAL_LOW as a pipe break.
    {
        const double target = params_.floor_mbar / 1000.0;
        const auto deadline = std::chrono::steady_clock::now() + 25s;
        double filtered = -1.0;
        while (std::chrono::steady_clock::now() < deadline && !stop_) {
            auto value = client_->datapoints().read(dp::Fon_Pressure_Filtered);
            if (value) {
                filtered = *value;
                if (std::fabs(filtered - target) < 0.1) break;
            }
            std::this_thread::sleep_for(500ms);
        }
        if (filtered >= 0.0) std::cout << "Firmware EMA settled: " << two(filtered) << " bar\n";
    }
    if (opt_.ack_fault) {
        if (auto status = ack_fault(); !status) return status;
    }
    if (auto status = apply_mode(); !status) return status;

    client_->polling().every(std::chrono::milliseconds(opt_.poll_ms), dp::Fon_Relay_Output, dp::Fon_Current_State,
                             dp::Fon_Fault_Code, dp::Fon_Current_Pressure, dp::Fon_Pressure_Filtered);
    client_->polling().start();
    return ok();
}

// Current view of the device: in the dry run the built-in controller, else the
// cache of the framework poller.
PressureSimulator::DeviceView PressureSimulator::device_view()
{
    DeviceView view;
    if (opt_.dry_run) {
        view.relay = dry_relay_;
        view.state = dry_relay_ ? 2 : 3;
        view.fault = 0;
        view.pressure_bar = model_ ? model_->output() / 1000.0 : 0.0;
        view.filtered_bar = view.pressure_bar;
        view.fresh = true;
        return view;
    }
    auto& dps = client_->datapoints();
    if (auto relay = dps.cached(dp::Fon_Relay_Output)) {
        view.relay = relay->value;
        view.fresh = relay->quality == DataQuality::Good;
    }
    if (auto state = dps.cached(dp::Fon_Current_State)) view.state = state->value;
    if (auto fault = dps.cached(dp::Fon_Fault_Code)) view.fault = fault->value;
    if (auto pressure = dps.cached(dp::Fon_Current_Pressure)) view.pressure_bar = pressure->value;
    if (auto filtered = dps.cached(dp::Fon_Pressure_Filtered)) view.filtered_bar = filtered->value;
    return view;
}

// Substitute controller for the dry run: switches dry_relay_ by the hysteresis
// dry_min_bar_/dry_max_bar_.
void PressureSimulator::dry_run_controller(double dt_s, double mbar)
{
    // Simple hysteresis with minimum on/off time (30 s like the firmware defaults
    // would be too long for the smoke test; 5 s are enough for plausibility).
    constexpr double kMinOnOff = 5.0;
    dry_since_s_ += dt_s;
    const double bar = mbar / 1000.0;
    if (dry_relay_ && bar >= dry_max_bar_ && dry_since_s_ >= kMinOnOff) {
        dry_relay_ = false;
        dry_since_s_ = 0.0;
    } else if (!dry_relay_ && bar < dry_min_bar_ && dry_since_s_ >= kMinOnOff) {
        dry_relay_ = true;
        dry_since_s_ = 0.0;
    }
}

// One tick: advance the model with the relay state seen last, write the value
// (or feed the dry-run controller), emit status line and CSV.
void PressureSimulator::tick(double dt_s)
{
    ticks_++;
    sim_time_s_ += dt_s;
    DeviceView view = device_view();
    const double mbar = model_->step(dt_s, view.relay);

    if (opt_.dry_run) {
        dry_run_controller(dt_s, mbar);
    } else if (connected_) {
        DatapointWriteSet changes;
        (void)changes.set(dp::Fon_Pressure_Value, static_cast<float>(mbar / 1000.0));
        if (reassert_ || ticks_ % 10 == 1) {
            (void)changes.set(dp::Fon_Pressure_Manual, true);
            reassert_ = false;
        }
        auto result = client_->datapoints().write(changes);
        if (result && result->applied()) {
            writes_ok_++;
        } else {
            writes_failed_++;
            if (result) {
                last_error_ = "rejected";
                for (const auto& e : result->errors) last_error_ += " " + e.datapoint + ":" + e.reason;
            } else {
                last_error_ = result.error().to_string();
            }
            if (result || result.error().code != ErrorCode::Disconnected) std::cerr << "[write] " << last_error_ << '\n';
            if (result && !result->applied()) reassert_ = true;
        }
    }

    status_line(view, mbar, false);
    csv_line(view, mbar);
}

// Status line on stdout: at most one per simulated second, with --verbose
// or force every one.
void PressureSimulator::status_line(const DeviceView& view, double mbar, bool force)
{
    if (!force && !opt_.verbose && sim_time_s_ - last_status_s_ < 1.0) return;
    last_status_s_ = sim_time_s_;
    char buf[256];
    std::snprintf(buf, sizeof buf, "[%8.1f s] relay=%-3s state=%-6s fault=%-15s sim=%6.3f dev=%5.2f ema=%5.2f bar phase=%s%s%s",
                  sim_time_s_, view.relay ? "ON" : "off", std::string(state_name(view.state)).c_str(),
                  std::string(fault_name(view.fault)).c_str(), mbar / 1000.0, view.pressure_bar, view.filtered_bar,
                  std::string(to_string(model_->phase())).c_str(), view.fresh || opt_.dry_run ? "" : " (stale cache)",
                  connected_ || opt_.dry_run ? "" : " [disconnected]");
    std::cout << buf << std::endl;
}

// One CSV line (columns: see the header line in init()); no effect without --csv.
void PressureSimulator::csv_line(const DeviceView& view, double mbar)
{
    if (!csv_) return;
    csv_ << two(sim_time_s_) << ',' << (view.relay ? 1 : 0) << ',' << view.state << ',' << view.fault << ','
         << static_cast<long>(mbar + 0.5) << ',' << static_cast<long>(view.pressure_bar * 1000.0 + 0.5) << ','
         << to_string(model_->phase()) << ',' << static_cast<long>(view.filtered_bar * 1000.0 + 0.5) << '\n';
}

// Tick loop until stop() or --duration. On the device dt is wall time, in the
// dry run the fixed tick (wall time = tick / --speed).
int PressureSimulator::run()
{
    if (!model_) return 2;
    const auto period = std::chrono::milliseconds(opt_.tick_ms);
    const double fixed_dt = opt_.tick_ms / 1000.0;
    auto wall_last = std::chrono::steady_clock::now();
    auto next = wall_last;
    started_ = wall_last;

    while (!stop_) {
        const auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - wall_last).count();
        wall_last = now;
        if (opt_.dry_run) dt = fixed_dt;   // time lapse: model time is the tick, wall time the tick/speed
        tick(dt);

        if (opt_.duration_s > 0.0 && sim_time_s_ >= opt_.duration_s) break;

        if (opt_.dry_run) {
            next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(fixed_dt / opt_.speed));
        } else {
            next += period;
        }
        if (next < std::chrono::steady_clock::now()) next = std::chrono::steady_clock::now();
        std::this_thread::sleep_until(next);
    }

    std::cout << "End after " << two(sim_time_s_) << " s of simulated time, " << ticks_ << " ticks";
    if (!opt_.dry_run) std::cout << ", writes ok=" << writes_ok_ << " failed=" << writes_failed_;
    std::cout << '\n';
    return 0;
}

// Stop poller and subscriptions, pump Off, restore override and thresholds,
// disconnect. Calling it repeatedly is harmless (client_ is empty afterwards).
void PressureSimulator::shutdown()
{
    if (!client_) return;
    std::unique_ptr<Client> client = std::move(client_);
    client->polling().stop();
    connection_sub_.reset();
    alert_sub_.reset();

    // Order: pump off, THEN remove the override (otherwise the sensor fails
    // while the pump runs), the thresholds last.
    if (mode_changed_) {
        auto off = client->commands().set_state(FountainState::Off);
        if (!off || !off->applied()) std::cerr << "[shutdown] pump not set to Off\n";
        else std::cout << "Pump Off\n";
        mode_changed_ = false;
    }
    if (guard_) {
        auto restored = guard_->restore();
        if (!restored) std::cerr << "[shutdown] override NOT reset: " << restored.error().to_string() << '\n';
        else if (!restored->applied()) std::cerr << "[shutdown] override restore rejected\n";
        else std::cout << "Override reset (Fon_Pressure_Manual/Fon_Pressure_Value back to baseline)\n";
        guard_.reset();
    }
    if (limits_guard_) {
        auto restored = limits_guard_->restore();
        if (!restored || !restored->applied()) std::cerr << "[shutdown] pressure thresholds NOT restored\n";
        else std::cout << "Pressure thresholds restored to baseline\n";
        limits_guard_.reset();
    }
    (void)client->disconnect();
}

}  // namespace fountainer::sim
