// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Modelltests: die Kurven der Grundszenarien (Normal, Fehler 1..3)
// und die Zusatzmechanismen (Nachlauf, Relais klemmt, Rohrbruch, Glitch,
// Rauschen) — rein rechnerisch, ohne Geraet.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include "pressure_model.hpp"

using namespace fountainer::sim;
using Catch::Approx;

namespace {

constexpr double kDt = 0.05;

// Faehrt das Modell `seconds` lang mit festem Relaiszustand; liefert alle Werte.
std::vector<double> drive(PressureModel& m, double seconds, bool relay)
{
    std::vector<double> out;
    const int steps = static_cast<int>(std::lround(seconds / kDt));
    out.reserve(static_cast<std::size_t>(steps));
    for (int i = 0; i < steps; i++) out.push_back(m.step(kDt, relay));
    return out;
}

// true, wenn die Folge (bis auf Rundung) monoton steigt bzw. faellt.
bool monotonic(const std::vector<double>& v, bool increasing)
{
    for (std::size_t i = 1; i < v.size(); i++) {
        if (increasing ? v[i] < v[i - 1] - 1e-9 : v[i] > v[i - 1] + 1e-9) return false;
    }
    return true;
}

}  // namespace

TEST_CASE("normal: S-Bogen 40 -> 3500 mbar mit 500 mbar/s mittlerer Steigung, dann konstant")
{
    PressureModel m{ModelParams{}};
    CHECK(m.output() == Approx(40.0));
    CHECK(m.phase() == Phase::Idle);

    const double rise = 3460.0 / 500.0;   // 6.92 s
    auto up = drive(m, rise, true);
    CHECK(monotonic(up, true));
    CHECK(up.back() == Approx(3500.0).margin(1.0));
    // Halbzeit = halber Hub (Smoothstep ist punktsymmetrisch).
    const double mid = up[up.size() / 2];
    CHECK(mid == Approx(40.0 + 3460.0 / 2.0).margin(60.0));
    // Steigung maximal 1,5 x Mittelwert (Smoothstep-Spitze).
    for (std::size_t i = 1; i < up.size(); i++) CHECK((up[i] - up[i - 1]) / kDt <= 500.0 * 1.5 + 1.0);
    CHECK(m.phase() == Phase::RampUp);

    auto hold = drive(m, 20.0, true);
    for (double p : hold) CHECK(p == Approx(3500.0));
    CHECK(m.phase() == Phase::Plateau);
    CHECK(m.time_on() == Approx(rise + 20.0).margin(kDt));
}

TEST_CASE("normal: Abbau mit 500 mbar/s bis auf den Ruhedruck, nie darunter")
{
    PressureModel m{ModelParams{}};
    drive(m, 30.0, true);
    auto down = drive(m, 3460.0 / 500.0, false);
    CHECK(monotonic(down, false));
    CHECK(down.back() == Approx(40.0).margin(1.0));
    CHECK(m.phase() == Phase::RampDown);
    auto rest = drive(m, 5.0, false);
    for (double p : rest) CHECK(p == Approx(40.0));
    CHECK(m.phase() == Phase::Idle);
    CHECK(m.time_on() == 0.0);
}

TEST_CASE("relaiswechsel mitten in der Rampe bleibt stetig")
{
    PressureModel m{ModelParams{}};
    auto a = drive(m, 3.0, true);
    const double before = a.back();
    const double next = m.step(kDt, false);
    CHECK(std::fabs(next - before) <= 500.0 * 1.5 * kDt + 1.0);
    auto b = drive(m, 1.0, false);
    CHECK(monotonic(b, false));
    // Wieder EIN: neue Rampe vom aktuellen Wert, Ziel wieder 3500.
    auto c = drive(m, 10.0, true);
    CHECK(monotonic(c, true));
    CHECK(c.back() == Approx(3500.0));
}

TEST_CASE("fehler 1: 10 mbar/s bis 800, dann Welle 800..1100 mit Periode 10 s, Abbau 100 mbar/s")
{
    ModelParams p;
    p.plateau_mbar = 800.0; p.rate_up = 10.0; p.wave_high_mbar = 1100.0; p.wave_period_s = 10.0; p.rate_down = 100.0;
    PressureModel m{p};
    auto up = drive(m, 76.0, true);
    CHECK(monotonic(up, true));
    CHECK(up.back() == Approx(800.0).margin(1.0));
    // Welle: nach 5 s Plateau Maximum, nach 10 s Minimum.
    drive(m, 5.0, true);
    CHECK(m.output() == Approx(1100.0).margin(2.0));
    CHECK(m.phase() == Phase::Wave);
    drive(m, 5.0, true);
    CHECK(m.output() == Approx(800.0).margin(2.0));
    auto wave = drive(m, 30.0, true);
    for (double v : wave) {
        CHECK(v >= 799.0);
        CHECK(v <= 1101.0);
    }
    // Abbau mit 100 mbar/s: von ~800..1100 dauert bis 40 mbar 7,6..10,6 s.
    auto down = drive(m, 12.0, false);
    CHECK(monotonic(down, false));
    CHECK(down.back() == Approx(40.0).margin(1.0));
}

TEST_CASE("fehler 2: alle 30 s Einbruch 3500 -> 1500 mit 500 mbar/s, 10 s halten, zurueck")
{
    ModelParams p;
    p.drop_period_s = 30.0; p.drop_to_mbar = 1500.0; p.drop_hold_s = 10.0; p.drop_rate = 500.0;
    PressureModel m{p};
    drive(m, 3460.0 / 500.0, true);   // Plateau erreicht
    drive(m, 29.0, true);
    CHECK(m.output() == Approx(3500.0));
    CHECK(m.phase() == Phase::Plateau);
    drive(m, 1.0 + 2.0, true);        // t_plateau = 32: mitten im Abfall
    CHECK(m.phase() == Phase::DropDown);
    CHECK(m.output() == Approx(2500.0).margin(60.0));   // Schrittraster verschiebt t_plateau um < 1 Takt
    drive(m, 2.0, true);              // 34: unten
    CHECK(m.output() == Approx(1500.0).margin(2.0));
    drive(m, 5.0, true);              // 39: halten
    CHECK(m.phase() == Phase::DropHold);
    CHECK(m.output() == Approx(1500.0));
    drive(m, 7.0, true);              // 46: wieder hoch
    CHECK(m.phase() == Phase::DropUp);
    drive(m, 2.0, true);              // 48: oben
    CHECK(m.output() == Approx(3500.0).margin(2.0));
    drive(m, 10.0, true);             // 58: Plateau
    CHECK(m.phase() == Phase::Plateau);
    drive(m, 4.0, true);              // 62: zweiter Einbruch laeuft
    CHECK(m.phase() == Phase::DropDown);
}

TEST_CASE("fehler 3: totes System rauscht nur 30..50 mbar, Relais wirkungslos")
{
    ModelParams p;
    p.dead = true;
    PressureModel m{p, 7};
    auto on = drive(m, 60.0, true);
    auto off = drive(m, 10.0, false);
    for (double v : on) { CHECK(v >= 30.0); CHECK(v <= 50.0); }
    for (double v : off) { CHECK(v >= 30.0); CHECK(v <= 50.0); }
    CHECK(m.phase() == Phase::Dead);
    double lo = 1e9, hi = -1e9;
    for (double v : on) { lo = std::min(lo, v); hi = std::max(hi, v); }
    CHECK(hi - lo > 10.0);   // es rauscht wirklich
}

TEST_CASE("rauschen: begrenzt, deterministisch je Seed, nie negativ")
{
    ModelParams p;
    p.noise_mbar = 150.0;
    PressureModel a{p, 42}, b{p, 42}, c{p, 43};
    auto va = drive(a, 20.0, true), vb = drive(b, 20.0, true), vc = drive(c, 20.0, true);
    CHECK(va == vb);
    CHECK(va != vc);
    for (std::size_t i = 0; i < va.size(); i++) {
        CHECK(va[i] >= 0.0);
        CHECK(std::fabs(va[i] - a.clean()) <= 150.0 + 3500.0);   // grob: Rauschen bleibt im Band
    }
    // Am Plateau: Band 3350..3650.
    drive(a, 10.0, true);
    auto plateau = drive(a, 10.0, true);
    for (double v : plateau) { CHECK(v >= 3350.0); CHECK(v <= 3650.0); }
}

TEST_CASE("nachlauf: Druck steigt nach AUS noch coast_s weiter")
{
    ModelParams p;
    p.plateau_mbar = 4800.0; p.coast_s = 3.0;
    PressureModel m{p};
    drive(m, 4.0, true);
    const double at_off = m.output();
    auto coast = drive(m, 2.5, false);
    CHECK(monotonic(coast, true));
    CHECK(coast.back() > at_off + 500.0);
    CHECK(m.phase() == Phase::Coast);
    auto down = drive(m, 3.0, false);
    CHECK(down.back() < coast.back());
    CHECK(m.phase() == Phase::RampDown);
}

TEST_CASE("relais klemmt: ab dem ersten EIN steigt der Druck unabhaengig vom Relais")
{
    ModelParams p;
    p.relay_stuck = true; p.plateau_mbar = 4800.0;
    PressureModel m{p};
    auto before = drive(m, 2.0, false);
    for (double v : before) CHECK(v == Approx(40.0));
    drive(m, 1.0, true);
    auto after = drive(m, 15.0, false);
    CHECK(monotonic(after, true));
    CHECK(after.back() == Approx(4800.0).margin(1.0));
    CHECK(m.effective_relay());
}

TEST_CASE("rohrbruch: nach break_after_s Plateau faellt der Druck auf break_to und bleibt")
{
    ModelParams p;
    p.break_after_s = 20.0; p.break_to_mbar = 200.0; p.break_rate = 2000.0;
    PressureModel m{p};
    drive(m, 3460.0 / 500.0 + 19.5, true);
    CHECK(m.output() == Approx(3500.0));
    drive(m, 0.5 + 2.0, true);
    CHECK(m.output() == Approx(200.0).margin(1.0));
    CHECK(m.phase() == Phase::Break);
    auto hold = drive(m, 10.0, true);
    for (double v : hold) CHECK(v == Approx(200.0));
    // AUS -> Abbau auf Ruhedruck, naechstes EIN beginnt wieder normal.
    drive(m, 2.0, false);
    CHECK(m.output() == Approx(40.0).margin(1.0));
    drive(m, 10.0, true);
    CHECK(m.output() == Approx(3500.0));
}

TEST_CASE("glitch: alle 15 s fuer 1 s der Glitch-Wert, sonst das Modell")
{
    ModelParams p;
    p.glitch_period_s = 15.0; p.glitch_len_s = 1.0; p.glitch_value_mbar = 0.0;
    PressureModel m{p};
    auto first = drive(m, 0.9, true);
    for (double v : first) CHECK(v == 0.0);
    CHECK(m.phase() == Phase::Glitch);
    drive(m, 14.0, true);
    CHECK(m.output() > 3000.0);
    CHECK(m.clean() == m.output());
    drive(m, 0.5, true);   // t = 15.4
    CHECK(m.output() == 0.0);
    CHECK(m.clean() > 3000.0);
}

TEST_CASE("sonderfaelle: dt 0 und negativ aendern nichts, rate 0 springt sofort")
{
    PressureModel m{ModelParams{}};
    CHECK(m.step(0.0, false) == Approx(40.0));
    CHECK(m.step(-1.0, false) == Approx(40.0));
    ModelParams p;
    p.rate_up = 0.0;
    PressureModel j{p};
    CHECK(j.step(0.01, true) == Approx(3500.0));
    CHECK(PressureModel::smooth(0.5) == Approx(0.5));
    CHECK(PressureModel::smooth(-1.0) == 0.0);
    CHECK(PressureModel::smooth(2.0) == 1.0);
    CHECK(to_string(Phase::DropHold) == "drop_hold");
}

TEST_CASE("nachlauf: dauert genau coast_s, erneutes EIN bricht ihn ohne neue Rampe ab")
{
    ModelParams p;
    p.plateau_mbar = 4800.0; p.coast_s = 3.0;
    PressureModel m{p};
    drive(m, 4.0, true);
    // 3 s Nachlauf: das Modell bleibt wirksam EIN, danach beginnt der Abbau
    // (das Ende faellt wegen der Rundung des Restzeit-Zaehlers auf den naechsten
    // oder uebernaechsten Takt).
    drive(m, 3.0, false);
    CHECK(m.effective_relay());
    CHECK(m.phase() == Phase::Coast);
    m.step(kDt, false);
    const double top = m.output();
    m.step(kDt, false);
    CHECK_FALSE(m.effective_relay());
    CHECK(m.phase() == Phase::RampDown);
    CHECK(m.output() <= top);
    CHECK(m.time_on() == 0.0);

    // Wieder EIN mitten im Nachlauf: die laufende Anstiegsrampe geht nahtlos weiter.
    PressureModel n{p};
    PressureModel ref{p};
    drive(n, 4.0, true);
    drive(ref, 4.0, true);
    drive(n, 1.0, false);
    drive(ref, 1.0, true);
    CHECK(n.phase() == Phase::Coast);
    auto a = drive(n, 6.0, true);
    auto b = drive(ref, 6.0, true);
    CHECK(a == b);
    CHECK(n.phase() == Phase::Plateau);
    CHECK(n.time_on() == Approx(ref.time_on()));
}

TEST_CASE("nachlauf auf dem Plateau: Phase Coast, Wert bleibt, danach Abbau")
{
    ModelParams p;
    p.coast_s = 2.0;
    PressureModel m{p};
    drive(m, 10.0, true);
    CHECK(m.phase() == Phase::Plateau);
    auto coast = drive(m, 2.0, false);
    for (double v : coast) CHECK(v == Approx(3500.0));
    CHECK(m.phase() == Phase::Coast);
    auto down = drive(m, 8.0, false);
    CHECK(monotonic(down, false));
    CHECK(down.back() == Approx(40.0));
    CHECK(m.phase() == Phase::Idle);
}

TEST_CASE("relais klemmt: ohne jedes EIN bleibt das Modell im Ruhedruck, ohne relay_stuck wirkt AUS")
{
    ModelParams p;
    p.relay_stuck = true;
    PressureModel stuck{p};
    drive(stuck, 20.0, false);
    CHECK(stuck.output() == Approx(40.0));
    CHECK_FALSE(stuck.effective_relay());
    CHECK(stuck.phase() == Phase::Idle);

    PressureModel normal{ModelParams{}};
    drive(normal, 10.0, true);
    drive(normal, 10.0, false);
    CHECK_FALSE(normal.effective_relay());
    CHECK(normal.output() == Approx(40.0));
}

TEST_CASE("rohrbruch: AUS waehrend des Einbruchs fuehrt stetig auf den Ruhedruck, Bruch-Timer startet neu")
{
    ModelParams p;
    p.break_after_s = 5.0; p.break_to_mbar = 200.0; p.break_rate = 1000.0;
    PressureModel m{p};
    drive(m, 3460.0 / 500.0 + 5.0, true);
    drive(m, 1.0, true);                       // mitten im Einbruch (3,3 s lang)
    CHECK(m.phase() == Phase::Break);
    const double mid = m.output();
    CHECK(mid < 3500.0);
    CHECK(mid > 200.0);
    auto down = drive(m, 10.0, false);
    CHECK(monotonic(down, false));
    CHECK(down.front() <= mid);
    CHECK(down.back() == Approx(40.0));
    // Naechster Lauf: wieder break_after_s auf dem Plateau, bevor es erneut bricht.
    drive(m, 3460.0 / 500.0 + 4.5, true);
    CHECK(m.phase() == Phase::Plateau);
    CHECK(m.output() == Approx(3500.0));
    drive(m, 5.0, true);
    CHECK(m.phase() == Phase::Break);
    CHECK(m.output() == Approx(200.0));
}

TEST_CASE("einbruch mit drop_rate 0 springt, Welle mit Periode 0 ist abgeschaltet")
{
    ModelParams p;
    p.drop_period_s = 20.0; p.drop_to_mbar = 1000.0; p.drop_hold_s = 5.0; p.drop_rate = 0.0;
    PressureModel m{p};
    drive(m, 3460.0 / 500.0, true);
    drive(m, 19.0, true);
    CHECK(m.output() == Approx(3500.0));
    drive(m, 3.0, true);                       // Plateauzeit 22 s: im Haltefenster
    CHECK(std::isfinite(m.output()));
    CHECK(m.output() == Approx(1000.0));
    CHECK(m.phase() == Phase::DropHold);
    drive(m, 5.0, true);                       // 27 s: Haltezeit vorbei, sofort zurueck
    CHECK(m.output() == Approx(3500.0));
    CHECK(m.phase() == Phase::Plateau);

    ModelParams w;
    w.wave_high_mbar = 3800.0; w.wave_period_s = 0.0;
    PressureModel flat{w};
    auto v = drive(flat, 30.0, true);
    for (double x : v) CHECK(std::isfinite(x));
    CHECK(flat.output() == Approx(3500.0));
    CHECK(flat.phase() == Phase::Plateau);
}

TEST_CASE("welle und einbruch ueberlagern sich, Ausgang bleibt endlich und nicht negativ")
{
    ModelParams p;
    p.plateau_mbar = 1000.0; p.wave_high_mbar = 1300.0; p.wave_period_s = 8.0;
    p.drop_period_s = 25.0; p.drop_to_mbar = 100.0; p.drop_hold_s = 4.0; p.drop_rate = 300.0;
    PressureModel m{p};
    auto v = drive(m, 200.0, true);
    double lo = 1e9, hi = -1e9;
    for (double x : v) {
        REQUIRE(std::isfinite(x));
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    }
    CHECK(lo >= 40.0 - 1e-9);          // nie unter Ruhedruck bzw. Einbruchziel
    CHECK(lo <= 400.5);                // Einbruch (100) plus Wellenanteil (hoechstens 300)
    CHECK(hi <= 1300.0 + 1e-9);
    CHECK(hi >= 1290.0);
}

TEST_CASE("ausgang wird auf 0 begrenzt: negativer Glitch-Wert und Rauschen um den Nullpunkt")
{
    ModelParams g;
    g.glitch_period_s = 5.0; g.glitch_len_s = 1.0; g.glitch_value_mbar = -500.0;
    PressureModel m{g};
    auto v = drive(m, 12.0, true);
    for (double x : v) CHECK(x >= 0.0);
    CHECK(v.front() == 0.0);

    ModelParams n;
    n.floor_mbar = 0.0; n.noise_mbar = 200.0;
    PressureModel z{n, 5};
    auto idle = drive(z, 30.0, false);
    bool clipped = false;
    for (double x : idle) {
        CHECK(x >= 0.0);
        CHECK(x <= 200.0);
        if (x == 0.0) clipped = true;
    }
    CHECK(clipped);
    CHECK(z.clean() == 0.0);           // clean() ist der Modellwert ohne Rauschen
}

TEST_CASE("seed 0 liefert trotzdem Rauschen und ist reproduzierbar")
{
    ModelParams p;
    p.noise_mbar = 100.0;
    PressureModel a{p, 0}, b{p, 0};
    auto va = drive(a, 5.0, false), vb = drive(b, 5.0, false);
    CHECK(va == vb);
    double lo = 1e9, hi = -1e9;
    for (double v : va) { lo = std::min(lo, v); hi = std::max(hi, v); }
    CHECK(hi - lo > 50.0);
}

TEST_CASE("zeitbasis: time() summiert dt, negatives dt zaehlt nicht, time_on() nur bei EIN")
{
    PressureModel m{ModelParams{}};
    CHECK(m.time() == 0.0);
    m.step(0.25, false);
    m.step(-3.0, false);
    m.step(0.75, false);
    CHECK(m.time() == Approx(1.0));
    CHECK(m.time_on() == 0.0);
    m.step(0.5, true);
    m.step(0.5, true);
    CHECK(m.time() == Approx(2.0));
    CHECK(m.time_on() == Approx(1.0));
    CHECK(m.params().plateau_mbar == Approx(3500.0));
    m.step(0.5, false);
    CHECK(m.time_on() == 0.0);
    // Zweites EIN zaehlt wieder von vorn.
    m.step(0.5, true);
    CHECK(m.time_on() == Approx(0.5));
}

TEST_CASE("schrittweite ist unerheblich: grober und feiner Takt treffen dieselbe Kurve")
{
    PressureModel fine{ModelParams{}}, coarse{ModelParams{}};
    for (int i = 0; i < 300; i++) fine.step(0.01, true);    // 3 s
    for (int i = 0; i < 6; i++) coarse.step(0.5, true);     // 3 s
    CHECK(fine.output() == Approx(coarse.output()).margin(1e-6));
    for (int i = 0; i < 1000; i++) fine.step(0.01, true);
    for (int i = 0; i < 20; i++) coarse.step(0.5, true);
    CHECK(fine.output() == Approx(3500.0));
    CHECK(coarse.output() == Approx(3500.0));
}

TEST_CASE("to_string: jede Phase hat einen eigenen Namen")
{
    const Phase all[] = {Phase::Idle, Phase::RampUp, Phase::Plateau, Phase::Wave, Phase::DropDown, Phase::DropHold,
                         Phase::DropUp, Phase::RampDown, Phase::Coast, Phase::Break, Phase::Dead, Phase::Glitch};
    std::vector<std::string_view> names;
    for (Phase phase : all) {
        const auto name = to_string(phase);
        CHECK_FALSE(name.empty());
        CHECK(name != "?");
        for (auto other : names) CHECK(other != name);
        names.push_back(name);
    }
}
