// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Reines Druckmodell des Simulators:
// keine Netzabhaengigkeit, keine Uhr — step(dt, relais) liefert den
// naechsten Druckwert in mbar. Dadurch ist das Modell ohne Geraet testbar
// (simulator/test) und die Schrittweite der Schleife ist unerheblich.
//
// Rampen sind "Boegen": eine Smoothstep-S-Kurve mit der angegebenen
// MITTLEREN Steigung (Dauer = |dp| / rate). Jeder Relaiswechsel startet eine
// neue Rampe vom aktuellen Druck aus, der Verlauf bleibt stetig.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace fountainer::sim {

struct ModelParams {
    double floor_mbar = 40.0;        // Ruhedruck ohne Pumpe
    double plateau_mbar = 3500.0;    // Zielniveau bei EIN (konstant waehrend SSR an)
    double rate_up = 500.0;          // mittlere Steigung Anstieg [mbar/s]
    double rate_down = 500.0;        // mittlere Steigung Abbau [mbar/s]
    double noise_mbar = 0.0;         // gleichverteiltes Rauschen +- [mbar]

    // Welle auf dem Plateau (Fehler 1): pendelt plateau_mbar .. wave_high_mbar.
    double wave_high_mbar = 0.0;     // 0 = keine Welle
    double wave_period_s = 10.0;

    // Periodischer Einbruch (Fehler 2): alle drop_period_s vom Plateau auf
    // drop_to_mbar (drop_rate), drop_hold_s halten, mit drop_rate zurueck.
    double drop_period_s = 0.0;      // 0 = kein Einbruch
    double drop_to_mbar = 1500.0;
    double drop_hold_s = 10.0;
    double drop_rate = 500.0;

    // Totes System (Fehler 3): nur Rauschband, Relais ohne Wirkung.
    bool dead = false;
    double dead_low_mbar = 30.0;
    double dead_high_mbar = 50.0;

    // Nachlauf: nach AUS folgt der Druck noch coast_s der EIN-Trajektorie
    // (Pumpe laeuft nach / Druckspeicher) — Ueberdruck trotz Abschaltung.
    double coast_s = 0.0;
    // Relais klemmt: ab dem ersten EIN wirkt es dauerhaft.
    bool relay_stuck = false;
    // Rohrbruch: nach break_after_s auf dem Plateau faellt der Druck mit
    // break_rate auf break_to_mbar und bleibt dort, solange EIN.
    double break_after_s = 0.0;      // 0 = kein Bruch
    double break_to_mbar = 200.0;
    double break_rate = 2000.0;
    // Sensor-Glitch: alle glitch_period_s fuer glitch_len_s der Wert
    // glitch_value_mbar statt des Modells.
    double glitch_period_s = 0.0;    // 0 = kein Glitch
    double glitch_len_s = 1.0;
    double glitch_value_mbar = 0.0;
};

enum class Phase { Idle, RampUp, Plateau, Wave, DropDown, DropHold, DropUp, RampDown, Coast, Break, Dead, Glitch };

// Phasenname fuer Statuszeile und CSV.
constexpr std::string_view to_string(Phase phase)
{
    switch (phase) {
    case Phase::Idle:     return "idle";
    case Phase::RampUp:   return "ramp_up";
    case Phase::Plateau:  return "plateau";
    case Phase::Wave:     return "wave";
    case Phase::DropDown: return "drop_down";
    case Phase::DropHold: return "drop_hold";
    case Phase::DropUp:   return "drop_up";
    case Phase::RampDown: return "ramp_down";
    case Phase::Coast:    return "coast";
    case Phase::Break:    return "break";
    case Phase::Dead:     return "dead";
    case Phase::Glitch:   return "glitch";
    }
    return "?";
}

class PressureModel {
public:
    // Startet im Ruhedruck; seed bestimmt die Rauschfolge (0 wird ersetzt, weil
    // xorshift mit 0 stehen bliebe).
    explicit PressureModel(ModelParams params, std::uint32_t seed = 1)
        : params_(params), seed_(seed == 0 ? 0x9E3779B9u : seed), rng_(seed_), p_(params.floor_mbar), out_(params.floor_mbar)
    {
    }

    // Einen Zeitschritt rechnen; Rueckgabe: Ausgangswert inkl. Rauschen [mbar].
    double step(double dt_s, bool relay_on)
    {
        if (dt_s < 0.0) dt_s = 0.0;
        t_ += dt_s;

        if (params_.dead) {
            p_ = out_ = uniform(params_.dead_low_mbar, params_.dead_high_mbar);
            phase_ = Phase::Dead;
            return out_;
        }

        bool effective = relay_on;
        if (params_.relay_stuck) {
            if (relay_on) stuck_latched_ = true;
            effective = relay_on || stuck_latched_;
        }
        // Nachlauf: AUS-Flanke startet den Coast-Timer, solange laeuft die EIN-Trajektorie weiter.
        if (!effective && on_ && !coasting_ && params_.coast_s > 0.0) {
            coasting_ = true;
            coast_left_ = params_.coast_s;
        }
        if (coasting_) {
            if (effective) {
                coasting_ = false;   // wieder EIN: normaler Betrieb
            } else if (coast_left_ > 0.0) {
                coast_left_ -= dt_s;
                effective = true;
            } else {
                coasting_ = false;
            }
        }

        if (effective != on_) {
            on_ = effective;
            if (on_) {
                t_on_ = 0.0;
                t_plateau_ = -1.0;
                broken_ = false;
                begin_ramp(params_.plateau_mbar, params_.rate_up);
            } else {
                begin_ramp(params_.floor_mbar, params_.rate_down);
            }
        }
        if (on_) t_on_ += dt_s;

        if (ramp_.active) {
            p_ = advance_ramp(dt_s);
            phase_ = broken_ ? Phase::Break : on_ ? (coasting_ ? Phase::Coast : Phase::RampUp) : Phase::RampDown;
            if (!ramp_.active && on_ && !broken_) t_plateau_ = 0.0;
        } else if (on_) {
            if (t_plateau_ >= 0.0) t_plateau_ += dt_s;
            if (broken_) {
                phase_ = Phase::Break;
            } else if (params_.break_after_s > 0.0 && t_plateau_ >= params_.break_after_s) {
                broken_ = true;
                begin_ramp(params_.break_to_mbar, params_.break_rate);
                p_ = advance_ramp(0.0);
                phase_ = Phase::Break;
            } else {
                p_ = params_.plateau_mbar + modulation(t_plateau_, phase_);
                if (coasting_) phase_ = Phase::Coast;
            }
        } else {
            phase_ = Phase::Idle;
        }

        out_ = p_;
        if (params_.noise_mbar > 0.0) out_ += uniform(-params_.noise_mbar, params_.noise_mbar);
        if (params_.glitch_period_s > 0.0 && std::fmod(t_, params_.glitch_period_s) < params_.glitch_len_s) {
            out_ = params_.glitch_value_mbar;
            phase_ = Phase::Glitch;
        }
        out_ = std::max(0.0, out_);
        return out_;
    }

    [[nodiscard]] double clean() const noexcept { return p_; }     // ohne Rauschen/Glitch
    [[nodiscard]] double output() const noexcept { return out_; }  // letzter Ausgangswert
    [[nodiscard]] Phase phase() const noexcept { return phase_; }  // Phase des letzten Schritts
    [[nodiscard]] double time() const noexcept { return t_; }      // Modellzeit seit Start [s]
    [[nodiscard]] double time_on() const noexcept { return on_ ? t_on_ : 0.0; }   // Dauer des laufenden EIN [s]
    [[nodiscard]] bool effective_relay() const noexcept { return on_; }           // Relais inkl. Nachlauf/Klemmen
    [[nodiscard]] const ModelParams& params() const noexcept { return params_; }

    // Smoothstep-Bogen: u in [0,1] -> [0,1], Mittelwert der Steigung = 1.
    static double smooth(double u)
    {
        u = std::clamp(u, 0.0, 1.0);
        return u * u * (3.0 - 2.0 * u);
    }

private:
    struct Ramp {
        double from = 0.0, to = 0.0, duration = 0.0, elapsed = 0.0;
        bool active = false;
    };

    // Neue Rampe vom aktuellen Druck nach `to`; rate <= 0 bedeutet Sprung.
    void begin_ramp(double to, double rate)
    {
        ramp_.from = p_;
        ramp_.to = to;
        ramp_.elapsed = 0.0;
        ramp_.duration = rate > 0.0 ? std::fabs(to - p_) / rate : 0.0;
        ramp_.active = true;
    }

    // Rampe um dt weiterfahren; liefert den Druck und beendet sie am Ziel.
    double advance_ramp(double dt)
    {
        ramp_.elapsed += dt;
        if (ramp_.duration <= 0.0 || ramp_.elapsed >= ramp_.duration) {
            ramp_.active = false;
            return ramp_.to;
        }
        return ramp_.from + (ramp_.to - ramp_.from) * smooth(ramp_.elapsed / ramp_.duration);
    }

    // Abweichung vom Plateau als Funktion der Plateauzeit (Welle / Einbruch).
    double modulation(double t, Phase& phase) const
    {
        phase = Phase::Plateau;
        double offset = 0.0;
        if (params_.wave_high_mbar > params_.plateau_mbar && params_.wave_period_s > 0.0) {
            const double amp = params_.wave_high_mbar - params_.plateau_mbar;
            offset += amp * (0.5 - 0.5 * std::cos(2.0 * M_PI * t / params_.wave_period_s));
            phase = Phase::Wave;
        }
        if (params_.drop_period_s > 0.0 && t >= params_.drop_period_s) {
            const double depth = params_.plateau_mbar - params_.drop_to_mbar;
            const double down = params_.drop_rate > 0.0 ? std::fabs(depth) / params_.drop_rate : 0.0;
            const double tc = std::fmod(t, params_.drop_period_s);
            if (tc < down) {
                offset -= depth * smooth(tc / down);
                phase = Phase::DropDown;
            } else if (tc < down + params_.drop_hold_s) {
                offset -= depth;
                phase = Phase::DropHold;
            } else if (tc < 2.0 * down + params_.drop_hold_s) {
                offset -= depth * (1.0 - smooth((tc - down - params_.drop_hold_s) / down));
                phase = Phase::DropUp;
            }
        }
        return offset;
    }

    // Gleichverteilte Zufallszahl in [low, high).
    double uniform(double low, double high)
    {
        rng_ ^= rng_ << 13;   // xorshift32: deterministisch je Seed
        rng_ ^= rng_ >> 17;
        rng_ ^= rng_ << 5;
        const double u = static_cast<double>(rng_) / 4294967296.0;
        return low + (high - low) * u;
    }

    ModelParams params_;
    std::uint32_t seed_;
    std::uint32_t rng_;
    double p_;
    double out_;
    double t_ = 0.0;
    double t_on_ = 0.0;
    double t_plateau_ = -1.0;
    bool on_ = false;
    bool stuck_latched_ = false;
    bool coasting_ = false;
    double coast_left_ = 0.0;
    bool broken_ = false;
    Ramp ramp_;
    Phase phase_ = Phase::Idle;
};

}  // namespace fountainer::sim
