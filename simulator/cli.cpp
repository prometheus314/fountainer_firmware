// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
#include "cli.hpp"

#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>

namespace fountainer::sim {

std::string usage()
{
    return
        "pressure_sim — pressure simulator for the Fountainer firmware (override Fon_Pressure_Manual/_Value)\n"
        "\n"
        "  pressure_sim --config <client.json> [--scenario <name>] [options]\n"
        "  pressure_sim --dry-run [--scenario <name>] [--speed 50] [--duration 120] [--csv run.csv]\n"
        "  pressure_sim --list\n"
        "\n"
        "General:\n"
        "  --config PATH        framework client config (e.g. config/client.esp32-441bf6cef784.json)\n"
        "  --scenario NAME      scenario (default normal; --list shows all)\n"
        "  --auto | --manual-on | --off   set the pump mode at start (at the end: Off)\n"
        "  --tick-ms N          write period of Fon_Pressure_Value (default 500, min 250)\n"
        "  --poll-ms N          read period of relay/state/fault/pressure (default 1000)\n"
        "  --duration S         run time in seconds (0 = endless, Ctrl-C quits)\n"
        "  --csv PATH           record the time series\n"
        "  --verbose            status line per tick instead of per second\n"
        "  --log-level L        framework log trace|debug|info|warn|error (default warn)\n"
        "  --seed N             deterministic noise\n"
        "  --certs-root DIR     root for /certs/... from the config (default ../../DO_NOT_COMMIT/CA relative to the config)\n"
        "  --secrets-root DIR   root for /secrets/... (default ../../DO_NOT_COMMIT/production_secrets)\n"
        "  --force              allow a device other than the test device (never the production pump)\n"
        "  --ack-fault          acknowledge a latched fault at start (Fon_Fault_Ack=1)\n"
        "  --set-limits MIN:MAX set Fon_Min_Pressure/Fon_Max_Pressure in bar for the run (e.g. 2.0:3.5);\n"
        "                       alarm limits are moved along if needed, everything back to baseline at the end\n"
        "  --dry-run            no device: model against a hysteresis controller, --speed as time lapse\n"
        "\n"
        "Model overrides (mbar, mbar/s or s):\n"
        "  --plateau --floor --rate-up --rate-down --rate (both + drop) --noise\n"
        "  --period (wave/drop) --hold --drop-to --drop-rate --wave-high\n"
        "  --coast --break-after --break-to --glitch-period --glitch-len\n";
}

ParseResult parse_cli(const std::vector<std::string>& args)
{
    ParseResult result;
    Options& o = result.options;

    std::map<std::string, std::function<void(const std::string&)>> with_value;
    std::map<std::string, std::function<void()>> flags;

    // Number from the whole text; leftovers ("12x"), inf and nan are errors.
    auto number = [](const std::string& text) {
        std::size_t used = 0;
        const double value = std::stod(text, &used);
        if (used != text.size() || !std::isfinite(value)) throw std::invalid_argument("not a number: " + text);
        return value;
    };
    // Integer options: the value must fit the target type (converting a
    // double outside the value range would be undefined).
    auto integer = [number](const std::string& text, double low, double high) {
        const double value = number(text);
        if (value < low || value > high) throw std::invalid_argument("out of range: " + text);
        return value;
    };
    constexpr double kIntMin = std::numeric_limits<int>::min(), kIntMax = std::numeric_limits<int>::max();
    auto opt = [&](const char* name, std::optional<double>& target) {
        with_value[name] = [&target, number](const std::string& v) { target = number(v); };
    };

    with_value["--config"] = [&](const std::string& v) { o.config = v; };
    with_value["--scenario"] = [&](const std::string& v) { o.scenario = v; };
    with_value["--speed"] = [&](const std::string& v) { o.speed = number(v); };
    with_value["--tick-ms"] = [&](const std::string& v) { o.tick_ms = static_cast<int>(integer(v, kIntMin, kIntMax)); };
    with_value["--poll-ms"] = [&](const std::string& v) { o.poll_ms = static_cast<int>(integer(v, kIntMin, kIntMax)); };
    with_value["--duration"] = [&](const std::string& v) { o.duration_s = number(v); };
    with_value["--csv"] = [&](const std::string& v) { o.csv = v; };
    with_value["--log-level"] = [&](const std::string& v) { o.log_level = v; };
    with_value["--seed"] = [&](const std::string& v) { o.seed = static_cast<std::uint32_t>(integer(v, 0.0, 4294967295.0)); };
    with_value["--certs-root"] = [&](const std::string& v) { o.certs_root = v; };
    with_value["--secrets-root"] = [&](const std::string& v) { o.secrets_root = v; };
    with_value["--rate"] = [&](const std::string& v) { o.rate_up = o.rate_down = o.drop_rate = number(v); };
    with_value["--set-limits"] = [&](const std::string& v) {
        const auto colon = v.find(':');
        if (colon == std::string::npos) throw std::invalid_argument("--set-limits expects MIN:MAX, e.g. 2.0:3.5");
        const double lo = number(v.substr(0, colon)), hi = number(v.substr(colon + 1));
        if (!(lo > 0.0 && hi > lo && hi <= 10.0)) throw std::invalid_argument("--set-limits: 0 < MIN < MAX <= 10 bar");
        o.limits = std::make_pair(lo, hi);
    };
    opt("--plateau", o.plateau); opt("--floor", o.floor); opt("--rate-up", o.rate_up);
    opt("--rate-down", o.rate_down); opt("--noise", o.noise); opt("--period", o.period);
    opt("--hold", o.hold); opt("--drop-to", o.drop_to); opt("--drop-rate", o.drop_rate);
    opt("--wave-high", o.wave_high); opt("--coast", o.coast); opt("--break-after", o.break_after);
    opt("--break-to", o.break_to); opt("--glitch-period", o.glitch_period); opt("--glitch-len", o.glitch_len);

    flags["--list"] = [&] { o.list = true; };
    flags["--help"] = [&] { o.help = true; };
    flags["-h"] = [&] { o.help = true; };
    flags["--dry-run"] = [&] { o.dry_run = true; };
    flags["--verbose"] = [&] { o.verbose = true; };
    flags["--force"] = [&] { o.force = true; };
    flags["--ack-fault"] = [&] { o.ack_fault = true; };
    flags["--auto"] = [&] { o.mode = PumpMode::Auto; };
    flags["--manual-on"] = [&] { o.mode = PumpMode::ManualOn; };
    flags["--off"] = [&] { o.mode = PumpMode::Off; };

    try {
        for (std::size_t i = 0; i < args.size(); i++) {
            std::string key = args[i];
            std::optional<std::string> inline_value;
            if (const auto eq = key.find('='); eq != std::string::npos && key.rfind("--", 0) == 0) {
                inline_value = key.substr(eq + 1);
                key = key.substr(0, eq);
            }
            if (const auto f = flags.find(key); f != flags.end() && !inline_value) {
                f->second();
                continue;
            }
            const auto w = with_value.find(key);
            if (w == with_value.end()) {
                result.error = "unknown option: " + args[i];
                return result;
            }
            if (!inline_value) {
                if (i + 1 >= args.size()) {
                    result.error = key + " needs a value";
                    return result;
                }
                inline_value = args[++i];
            }
            w->second(*inline_value);
        }
    } catch (const std::exception& e) {
        result.error = std::string("invalid value: ") + e.what();
        return result;
    }

    if (o.help || o.list) return result;
    if (!o.dry_run && o.config.empty()) result.error = "--config missing (or --dry-run / --list)";
    else if (o.tick_ms < 250) result.error = "--tick-ms < 250 exceeds the framework's rate budget (4 req/s)";
    else if (o.poll_ms < 250) result.error = "--poll-ms must be >= 250";
    else if (o.speed <= 0.0) result.error = "--speed must be > 0";
    else if (o.duration_s < 0.0) result.error = "--duration must be >= 0";
    return result;
}

ModelParams apply_overrides(ModelParams p, const Options& o)
{
    if (o.plateau) p.plateau_mbar = *o.plateau;
    if (o.floor) p.floor_mbar = *o.floor;
    if (o.rate_up) p.rate_up = *o.rate_up;
    if (o.rate_down) p.rate_down = *o.rate_down;
    if (o.noise) p.noise_mbar = *o.noise;
    if (o.wave_high) p.wave_high_mbar = *o.wave_high;
    if (o.drop_to) p.drop_to_mbar = *o.drop_to;
    if (o.drop_rate) p.drop_rate = *o.drop_rate;
    if (o.hold) p.drop_hold_s = *o.hold;
    if (o.coast) p.coast_s = *o.coast;
    if (o.break_after) p.break_after_s = *o.break_after;
    if (o.break_to) p.break_to_mbar = *o.break_to;
    if (o.glitch_period) p.glitch_period_s = *o.glitch_period;
    if (o.glitch_len) p.glitch_len_s = *o.glitch_len;
    if (o.period) {
        // --period applies to what the scenario uses; with neither, to both.
        const bool wave = p.wave_high_mbar > p.plateau_mbar;
        const bool drop = p.drop_period_s > 0.0;
        if (wave || !drop) p.wave_period_s = *o.period;
        if (drop || !wave) p.drop_period_s = *o.period;
    }
    return p;
}

}  // namespace fountainer::sim
