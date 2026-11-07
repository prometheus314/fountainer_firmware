// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Szenario-Registry und CLI: Namen eindeutig, jedes Szenario rechnet 300 s
// ohne Ausreisser, Overrides greifen, Fehleingaben werden abgewiesen.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <set>

#include "cli.hpp"
#include "scenarios.hpp"

using namespace fountainer::sim;
using Catch::Approx;

TEST_CASE("alle Grundszenarien und die Zusatzszenarien sind registriert und eindeutig")
{
    std::set<std::string> names;
    for (const auto& s : all_scenarios()) {
        CHECK(names.insert(s.name).second);
        CHECK_FALSE(s.title.empty());
        CHECK_FALSE(s.behaviour.empty());
        CHECK_FALSE(s.expectation.empty());
    }
    for (const char* required : {"normal", "fault1-lowflow", "fault2-periodic-drop", "fault3-dead", "leak", "checkvalve",
                                 "overpressure", "pipebreak", "noisy", "slowrise", "sensor-glitch", "hand", "tank",
                                 "relay-stuck", "fast-cycle"}) {
        INFO(required);
        CHECK(find_scenario(required) != nullptr);
    }
    CHECK(find_scenario("nope") == nullptr);
    CHECK(scenario_table().find("fault2-periodic-drop") != std::string::npos);
}

TEST_CASE("jedes Szenario laeuft 300 s mit Relais-Hysterese ohne NaN und im Band 0..6000 mbar")
{
    for (const auto& s : all_scenarios()) {
        INFO(s.name);
        PressureModel m{s.params, 3};
        bool relay = false;
        double lo = 1e9, hi = -1e9;
        for (int i = 0; i < 300 * 10; i++) {
            const double v = m.step(0.1, relay);
            REQUIRE(std::isfinite(v));
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            if (relay && v >= 3500.0) relay = false;
            else if (!relay && v < 2000.0) relay = true;
        }
        CHECK(lo >= 0.0);
        CHECK(hi <= 6000.0);
        if (s.name == "fault3-dead") CHECK(hi <= 50.0);
        if (s.name == "normal") CHECK(hi == Approx(3500.0).margin(60.0));
    }
}

TEST_CASE("CLI: Pflichtangaben, Flags, Werte mit und ohne '='")
{
    auto r = parse_cli({"--config", "c.json", "--scenario=fault2-periodic-drop", "--period", "20", "--hold=5",
                        "--drop-to", "1200", "--rate", "400", "--auto", "--csv", "out.csv", "--tick-ms", "250",
                        "--duration", "60", "--verbose", "--seed", "9"});
    REQUIRE(r.error.empty());
    CHECK(r.options.config == "c.json");
    CHECK(r.options.scenario == "fault2-periodic-drop");
    CHECK(r.options.period == Approx(20.0));
    CHECK(r.options.hold == Approx(5.0));
    CHECK(r.options.drop_to == Approx(1200.0));
    CHECK(r.options.rate_up == Approx(400.0));
    CHECK(r.options.rate_down == Approx(400.0));
    CHECK(r.options.drop_rate == Approx(400.0));
    CHECK(r.options.mode == PumpMode::Auto);
    CHECK(r.options.csv == "out.csv");
    CHECK(r.options.tick_ms == 250);
    CHECK(r.options.duration_s == Approx(60.0));
    CHECK(r.options.verbose);
    CHECK(r.options.seed == 9);

    CHECK_FALSE(parse_cli({}).error.empty());                                  // --config fehlt
    CHECK(parse_cli({"--dry-run"}).error.empty());
    CHECK(parse_cli({"--list"}).error.empty());
    CHECK(parse_cli({"--help"}).options.help);
    CHECK_FALSE(parse_cli({"--config", "c", "--tick-ms", "100"}).error.empty());   // Rate-Budget
    CHECK_FALSE(parse_cli({"--config", "c", "--bogus"}).error.empty());
    CHECK_FALSE(parse_cli({"--config", "c", "--noise", "abc"}).error.empty());
    CHECK_FALSE(parse_cli({"--config", "c", "--noise"}).error.empty());           // Wert fehlt
    CHECK_FALSE(parse_cli({"--dry-run", "--speed", "0"}).error.empty());
    CHECK(parse_cli({"--config", "c", "--manual-on"}).options.mode == PumpMode::ManualOn);
    CHECK(parse_cli({"--config", "c", "--off"}).options.mode == PumpMode::Off);
    CHECK(parse_cli({"--config", "c", "--force"}).options.force);
    CHECK(parse_cli({"--config", "c", "--ack-fault"}).options.ack_fault);
    auto limits = parse_cli({"--config", "c", "--set-limits", "2.0:3.5"});
    REQUIRE(limits.error.empty());
    REQUIRE(limits.options.limits.has_value());
    CHECK(limits.options.limits->first == Approx(2.0));
    CHECK(limits.options.limits->second == Approx(3.5));
    CHECK_FALSE(parse_cli({"--config", "c", "--set-limits", "3.5:2.0"}).error.empty());
    CHECK_FALSE(parse_cli({"--config", "c", "--set-limits", "2.0"}).error.empty());
    CHECK_FALSE(parse_cli({"--config", "c", "--set-limits", "0:20"}).error.empty());
}

TEST_CASE("Overrides: nur gesetzte Werte ersetzen die Szenario-Defaults, --period trifft das aktive Muster")
{
    const Scenario& f2 = *find_scenario("fault2-periodic-drop");
    Options o;
    o.period = 45.0;
    o.noise = 20.0;
    ModelParams p = apply_overrides(f2.params, o);
    CHECK(p.drop_period_s == Approx(45.0));
    CHECK(p.wave_period_s == Approx(f2.params.wave_period_s));   // keine Welle -> unberuehrt
    CHECK(p.noise_mbar == Approx(20.0));
    CHECK(p.drop_to_mbar == Approx(1500.0));

    const Scenario& f1 = *find_scenario("fault1-lowflow");
    ModelParams w = apply_overrides(f1.params, o);
    CHECK(w.wave_period_s == Approx(45.0));
    CHECK(w.drop_period_s == 0.0);

    Options both;
    both.period = 7.0;
    ModelParams n = apply_overrides(find_scenario("normal")->params, both);
    CHECK(n.wave_period_s == Approx(7.0));
    CHECK(n.drop_period_s == Approx(7.0));   // beides ungenutzt -> beides gesetzt (harmlos)

    Options rates;
    rates.plateau = 4000.0; rates.rate_up = 50.0; rates.coast = 2.0; rates.break_after = 5.0; rates.glitch_period = 3.0;
    ModelParams r = apply_overrides(ModelParams{}, rates);
    CHECK(r.plateau_mbar == Approx(4000.0));
    CHECK(r.rate_up == Approx(50.0));
    CHECK(r.rate_down == Approx(500.0));
    CHECK(r.coast_s == Approx(2.0));
    CHECK(r.break_after_s == Approx(5.0));
    CHECK(r.glitch_period_s == Approx(3.0));
}

namespace {

// Faehrt ein Szenario `seconds` lang mit festem Relaiszustand (Takt 0,1 s).
void run_for(PressureModel& m, double seconds, bool relay)
{
    const int steps = static_cast<int>(std::lround(seconds / 0.1));
    for (int i = 0; i < steps; i++) m.step(0.1, relay);
}

}  // namespace

TEST_CASE("Szenario-Parameter: jedes Szenario traegt genau seine dokumentierte Abweichung")
{
    const ModelParams d;
    CHECK(find_scenario("normal")->params.plateau_mbar == Approx(d.plateau_mbar));
    CHECK(find_scenario("normal")->params.rate_up == Approx(500.0));

    const auto& f1 = find_scenario("fault1-lowflow")->params;
    CHECK(f1.plateau_mbar == Approx(800.0));
    CHECK(f1.rate_up == Approx(10.0));
    CHECK(f1.wave_high_mbar == Approx(1100.0));
    CHECK(f1.rate_down == Approx(100.0));

    const auto& f2 = find_scenario("fault2-periodic-drop")->params;
    CHECK(f2.drop_period_s == Approx(30.0));
    CHECK(f2.drop_to_mbar == Approx(1500.0));
    CHECK(f2.drop_hold_s == Approx(10.0));
    // Abfall + Halten + Rueckweg muessen in eine Periode passen.
    CHECK(2.0 * (f2.plateau_mbar - f2.drop_to_mbar) / f2.drop_rate + f2.drop_hold_s < f2.drop_period_s);

    CHECK(find_scenario("fault3-dead")->params.dead);
    CHECK(find_scenario("leak")->params.rate_down == Approx(20.0));
    CHECK(find_scenario("checkvalve")->params.rate_down == Approx(1750.0));
    CHECK(find_scenario("overpressure")->params.plateau_mbar == Approx(4800.0));
    CHECK(find_scenario("overpressure")->params.coast_s == Approx(3.0));
    CHECK(find_scenario("pipebreak")->params.break_after_s == Approx(20.0));
    CHECK(find_scenario("pipebreak")->params.break_to_mbar == Approx(200.0));
    CHECK(find_scenario("noisy")->params.noise_mbar == Approx(150.0));
    CHECK(find_scenario("slowrise")->params.rate_up == Approx(3.0));
    CHECK(find_scenario("sensor-glitch")->params.glitch_period_s == Approx(15.0));
    CHECK(find_scenario("relay-stuck")->params.relay_stuck);
    CHECK(find_scenario("fast-cycle")->params.rate_up == Approx(3000.0));
    CHECK(find_scenario("fast-cycle")->params.rate_down == Approx(3000.0));

    // Nur fault3-dead ist tot, nur relay-stuck klemmt; Raten und Niveaus sind ueberall sinnvoll.
    for (const auto& s : all_scenarios()) {
        INFO(s.name);
        CHECK(s.params.dead == (s.name == "fault3-dead"));
        CHECK(s.params.relay_stuck == (s.name == "relay-stuck"));
        CHECK(s.params.rate_up > 0.0);
        CHECK(s.params.rate_down > 0.0);
        CHECK(s.params.floor_mbar < s.params.plateau_mbar);
        CHECK(s.params.noise_mbar >= 0.0);
        if (s.params.wave_high_mbar > 0.0) CHECK(s.params.wave_high_mbar > s.params.plateau_mbar);
    }
}

TEST_CASE("Szenario-Verhalten bei Dauer-EIN: Kennphase und Druckniveau je Szenario")
{
    {
        PressureModel m{find_scenario("pipebreak")->params};
        run_for(m, 3460.0 / 500.0 + 19.0, true);
        CHECK(m.phase() == Phase::Plateau);
        run_for(m, 5.0, true);
        CHECK(m.phase() == Phase::Break);
        CHECK(m.output() == Approx(200.0));
    }
    {
        PressureModel m{find_scenario("fault2-periodic-drop")->params};
        run_for(m, 3460.0 / 500.0 + 30.0 + 4.0 + 5.0, true);   // 5 s in der Haltephase
        CHECK(m.phase() == Phase::DropHold);
        CHECK(m.output() == Approx(1500.0));
    }
    {
        PressureModel m{find_scenario("overpressure")->params};
        run_for(m, 5.0, true);
        const double at_off = m.output();
        run_for(m, 2.0, false);
        CHECK(m.phase() == Phase::Coast);
        CHECK(m.output() > at_off);
    }
    {
        PressureModel m{find_scenario("relay-stuck")->params};
        run_for(m, 0.5, true);
        run_for(m, 30.0, false);
        CHECK(m.effective_relay());
        CHECK(m.output() == Approx(4800.0));
    }
    {
        PressureModel m{find_scenario("sensor-glitch")->params};
        run_for(m, 14.5, true);
        CHECK(m.output() == Approx(3500.0));
        run_for(m, 1.0, true);                                  // t = 15,5 s
        CHECK(m.phase() == Phase::Glitch);
        CHECK(m.output() == 0.0);
    }
    for (const char* name : {"hand", "tank", "fault1-lowflow"}) {
        INFO(name);
        const auto& p = find_scenario(name)->params;
        PressureModel m{p};
        run_for(m, (p.plateau_mbar - p.floor_mbar) / p.rate_up + 1.0, true);
        double lo = 1e9, hi = -1e9;
        for (int i = 0; i < 1000; i++) {
            const double v = m.step(0.1, true);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            CHECK(m.phase() == Phase::Wave);
        }
        CHECK(lo == Approx(p.plateau_mbar).margin(2.0));
        CHECK(hi == Approx(p.wave_high_mbar).margin(2.0));
    }
    {
        // leak: nach AUS dauert der Abbau (3500 - 40) / 20 = 173 s.
        PressureModel m{find_scenario("leak")->params};
        run_for(m, 10.0, true);
        run_for(m, 100.0, false);
        CHECK(m.phase() == Phase::RampDown);
        CHECK(m.output() > 40.0);
        run_for(m, 80.0, false);
        CHECK(m.phase() == Phase::Idle);
        CHECK(m.output() == Approx(40.0));
    }
}

TEST_CASE("scenario_table: ein Block je Szenario, Namenszeilen passen zum Filter des Dry-Run-Smoke")
{
    const std::string table = scenario_table();
    std::size_t name_lines = 0, behaviour = 0, expectation = 0, pos = 0;
    while (pos < table.size()) {
        auto end = table.find('\n', pos);
        if (end == std::string::npos) end = table.size();
        const std::string line = table.substr(pos, end - pos);
        pos = end + 1;
        // smoke_dry_run.sh: awk '/^  [a-z]/{print $1}'
        if (line.size() > 2 && line[0] == ' ' && line[1] == ' ' && line[2] >= 'a' && line[2] <= 'z') {
            const std::string name = line.substr(2, line.find(' ', 2) - 2);
            INFO(line);
            CHECK(find_scenario(name) != nullptr);
            name_lines++;
        }
        if (line.find("Verhalten:") != std::string::npos) behaviour++;
        if (line.find("Erwartung:") != std::string::npos) expectation++;
    }
    CHECK(name_lines == all_scenarios().size());
    CHECK(behaviour == all_scenarios().size());
    CHECK(expectation == all_scenarios().size());
}

TEST_CASE("CLI: Zahlen muessen endlich sein und in den Zieltyp passen")
{
    CHECK_FALSE(parse_cli({"--dry-run", "--speed", "nan"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--duration", "inf"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--plateau", "-inf"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--set-limits", "nan:3"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--seed", "-1"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--seed", "4294967296"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--tick-ms", "1e99"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--poll-ms", "-1e99"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--tick-ms", "500ms"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--tick-ms", ""}).error.empty());

    auto ok = parse_cli({"--dry-run", "--seed", "4294967295", "--tick-ms", "1000", "--poll-ms", "250"});
    REQUIRE(ok.error.empty());
    CHECK(ok.options.seed == 4294967295u);
    CHECK(ok.options.tick_ms == 1000);
    CHECK(ok.options.poll_ms == 250);
}

TEST_CASE("CLI: Grenzfaelle der Syntax und der Plausibilitaetspruefung")
{
    // Defaults
    auto d = parse_cli({"--dry-run"});
    REQUIRE(d.error.empty());
    CHECK(d.options.scenario == "normal");
    CHECK(d.options.tick_ms == 500);
    CHECK(d.options.poll_ms == 1000);
    CHECK(d.options.speed == Approx(1.0));
    CHECK(d.options.duration_s == 0.0);
    CHECK(d.options.mode == PumpMode::Keep);
    CHECK(d.options.seed == 1u);
    CHECK(d.options.log_level == "warn");
    CHECK_FALSE(d.options.limits.has_value());
    CHECK_FALSE(d.options.plateau.has_value());

    // Wert mit '=' im Wert, negativer Wert als eigenes Argument, letzter Wert gewinnt.
    auto r = parse_cli({"--dry-run", "--csv=a=b.csv", "--break-to", "-5", "--rate", "400", "--rate-up=50",
                        "--plateau", "1", "--plateau", "2", "--certs-root", "/x", "--secrets-root=/y",
                        "--log-level", "debug", "--speed", "200", "--off", "--auto"});
    REQUIRE(r.error.empty());
    CHECK(r.options.csv == "a=b.csv");
    CHECK(r.options.break_to == Approx(-5.0));
    CHECK(r.options.rate_up == Approx(50.0));
    CHECK(r.options.rate_down == Approx(400.0));
    CHECK(r.options.drop_rate == Approx(400.0));
    CHECK(r.options.plateau == Approx(2.0));
    CHECK(r.options.certs_root == "/x");
    CHECK(r.options.secrets_root == "/y");
    CHECK(r.options.log_level == "debug");
    CHECK(r.options.speed == Approx(200.0));
    CHECK(r.options.mode == PumpMode::Auto);

    // --help/--list umgehen die Plausibilitaetspruefung, -h ist ein Alias.
    CHECK(parse_cli({"-h"}).options.help);
    CHECK(parse_cli({"--help", "--tick-ms", "100"}).error.empty());
    CHECK(parse_cli({"--list"}).options.list);
    CHECK(parse_cli({"--dry-run"}).options.dry_run);

    // Abgewiesen: Flag mit Wert, Positionsargument, zu schneller Polltakt, negative Dauer/Zeitraffer.
    CHECK_FALSE(parse_cli({"--dry-run=1"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "normal"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--poll-ms", "100"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--duration", "-1"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--speed", "-2"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--set-limits", "2.0:11"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--set-limits", "2.0:2.0"}).error.empty());
    CHECK_FALSE(parse_cli({"--dry-run", "--set-limits", "a:b"}).error.empty());
    CHECK(parse_cli({"--dry-run", "--tick-ms", "250"}).error.empty());
    CHECK(parse_cli({"--dry-run", "--set-limits=0.5:10"}).error.empty());

    // Die Fehlermeldung nennt die fragliche Option.
    CHECK(parse_cli({"--dry-run", "--bogus"}).error.find("--bogus") != std::string::npos);
    CHECK(parse_cli({"--dry-run", "--noise"}).error.find("--noise") != std::string::npos);
}

TEST_CASE("usage: nennt jede Option, die der Parser kennt")
{
    const std::string text = usage();
    for (const char* option : {"--config", "--scenario", "--auto", "--manual-on", "--off", "--tick-ms", "--poll-ms",
                               "--duration", "--csv", "--verbose", "--log-level", "--seed", "--certs-root",
                               "--secrets-root", "--force", "--ack-fault", "--set-limits", "--dry-run", "--speed",
                               "--list", "--plateau", "--floor", "--rate-up", "--rate-down", "--rate", "--noise",
                               "--period", "--hold", "--drop-to", "--drop-rate", "--wave-high", "--coast",
                               "--break-after", "--break-to", "--glitch-period", "--glitch-len"}) {
        INFO(option);
        CHECK(text.find(option) != std::string::npos);
        // ... und der Parser akzeptiert sie (Flags ohne, alle anderen mit Wert).
        const bool known = parse_cli({"--list", option}).error.find("unbekannte Option") == std::string::npos;
        CHECK(known);
    }
}

TEST_CASE("Overrides: die uebrigen Felder und --period bei Welle plus Einbruch")
{
    Options o;
    o.floor = 100.0; o.rate_down = 77.0; o.wave_high = 3900.0; o.drop_to = 900.0; o.drop_rate = 250.0;
    o.hold = 3.0; o.break_to = 333.0; o.glitch_len = 0.5; o.noise = 0.0;
    const ModelParams p = apply_overrides(ModelParams{}, o);
    CHECK(p.floor_mbar == Approx(100.0));
    CHECK(p.rate_down == Approx(77.0));
    CHECK(p.wave_high_mbar == Approx(3900.0));
    CHECK(p.drop_to_mbar == Approx(900.0));
    CHECK(p.drop_rate == Approx(250.0));
    CHECK(p.drop_hold_s == Approx(3.0));
    CHECK(p.break_to_mbar == Approx(333.0));
    CHECK(p.glitch_len_s == Approx(0.5));
    CHECK(p.noise_mbar == 0.0);
    // Ungesetzt bleibt Default.
    CHECK(p.plateau_mbar == Approx(3500.0));
    CHECK(p.rate_up == Approx(500.0));
    CHECK(p.coast_s == 0.0);
    CHECK(p.break_after_s == 0.0);
    CHECK(p.glitch_period_s == 0.0);
    CHECK_FALSE(p.dead);

    // Leere Optionen aendern nichts.
    const ModelParams& f2 = find_scenario("fault2-periodic-drop")->params;
    const ModelParams same = apply_overrides(f2, Options{});
    CHECK(same.drop_period_s == Approx(f2.drop_period_s));
    CHECK(same.plateau_mbar == Approx(f2.plateau_mbar));

    // Welle UND Einbruch aktiv: --period setzt beide Perioden.
    ModelParams both = f2;
    both.wave_high_mbar = 3800.0;
    Options period;
    period.period = 12.0;
    const ModelParams q = apply_overrides(both, period);
    CHECK(q.wave_period_s == Approx(12.0));
    CHECK(q.drop_period_s == Approx(12.0));

    // Die Welle kann auch erst durch --wave-high entstehen: dann trifft --period die Welle.
    Options wave;
    wave.wave_high = 3800.0; wave.period = 9.0;
    const ModelParams w = apply_overrides(ModelParams{}, wave);
    CHECK(w.wave_period_s == Approx(9.0));
    CHECK(w.drop_period_s == 0.0);
}
