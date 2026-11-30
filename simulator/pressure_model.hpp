// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
//
// Pure pressure model of the simulator:
// no network dependency, no clock — step(dt, relay) returns the next
// pressure value in mbar. This makes the model testable without a device
// (simulator/test) and the step size of the loop does not matter.
//
// Ramps are "arcs": a smoothstep S-curve with the given MEAN slope
// (duration = |dp| / rate). Every relay change starts a new ramp from the
// current pressure, the curve stays continuous.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace fountainer::sim {

struct ModelParams {
    double floor_mbar = 40.0;        // resting pressure without pump
    double plateau_mbar = 3500.0;    // target level when ON (constant while the SSR is on)
    double rate_up = 500.0;          // mean slope of the rise [mbar/s]
    double rate_down = 500.0;        // mean slope of the decay [mbar/s]
    double noise_mbar = 0.0;         // uniformly distributed noise +- [mbar]

    // Wave on the plateau (fault 1): swings plateau_mbar .. wave_high_mbar.
    double wave_high_mbar = 0.0;     // 0 = no wave
    double wave_period_s = 10.0;

    // Periodic drop (fault 2): every drop_period_s from the plateau to
    // drop_to_mbar (drop_rate), hold drop_hold_s, back at drop_rate.
    double drop_period_s = 0.0;      // 0 = no drop
    double drop_to_mbar = 1500.0;
    double drop_hold_s = 10.0;
    double drop_rate = 500.0;

    // Dead system (fault 3): only a noise band, relay without effect.
    bool dead = false;
    double dead_low_mbar = 30.0;
    double dead_high_mbar = 50.0;

    // Coast: after OFF the pressure follows the ON trajectory for another
    // coast_s (pump coasting / pressure tank) — overpressure despite switch-off.
    double coast_s = 0.0;
    // Relay stuck: from the first ON it stays effective permanently.
    bool relay_stuck = false;
    // Pipe break: after break_after_s on the plateau the pressure falls at
    // break_rate to break_to_mbar and stays there while ON.
    double break_after_s = 0.0;      // 0 = no break
    double break_to_mbar = 200.0;
    double break_rate = 2000.0;
    // Sensor glitch: every glitch_period_s, for glitch_len_s, the value
    // glitch_value_mbar instead of the model.
    double glitch_period_s = 0.0;    // 0 = no glitch
    double glitch_len_s = 1.0;
    double glitch_value_mbar = 0.0;
};

enum class Phase { Idle, RampUp, Plateau, Wave, DropDown, DropHold, DropUp, RampDown, Coast, Break, Dead, Glitch };

// Phase name for status line and CSV.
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
    // Starts at resting pressure; seed determines the noise sequence (0 is
    // replaced because xorshift would get stuck at 0).
    explicit PressureModel(ModelParams params, std::uint32_t seed = 1)
        : params_(params), seed_(seed == 0 ? 0x9E3779B9u : seed), rng_(seed_), p_(params.floor_mbar), out_(params.floor_mbar)
    {
    }

    // Compute one time step; returns the output value incl. noise [mbar].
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
        // Coast: the OFF edge starts the coast timer; until it expires the ON trajectory continues.
        if (!effective && on_ && !coasting_ && params_.coast_s > 0.0) {
            coasting_ = true;
            coast_left_ = params_.coast_s;
        }
        if (coasting_) {
            if (effective) {
                coasting_ = false;   // ON again: normal operation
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

    [[nodiscard]] double clean() const noexcept { return p_; }     // without noise/glitch
    [[nodiscard]] double output() const noexcept { return out_; }  // last output value
    [[nodiscard]] Phase phase() const noexcept { return phase_; }  // phase of the last step
    [[nodiscard]] double time() const noexcept { return t_; }      // model time since start [s]
    [[nodiscard]] double time_on() const noexcept { return on_ ? t_on_ : 0.0; }   // duration of the current ON [s]
    [[nodiscard]] bool effective_relay() const noexcept { return on_; }           // relay incl. coast/stuck
    [[nodiscard]] const ModelParams& params() const noexcept { return params_; }

    // Smoothstep arc: u in [0,1] -> [0,1], mean slope = 1.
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

    // New ramp from the current pressure to `to`; rate <= 0 means a jump.
    void begin_ramp(double to, double rate)
    {
        ramp_.from = p_;
        ramp_.to = to;
        ramp_.elapsed = 0.0;
        ramp_.duration = rate > 0.0 ? std::fabs(to - p_) / rate : 0.0;
        ramp_.active = true;
    }

    // Advance the ramp by dt; returns the pressure and ends it at the target.
    double advance_ramp(double dt)
    {
        ramp_.elapsed += dt;
        if (ramp_.duration <= 0.0 || ramp_.elapsed >= ramp_.duration) {
            ramp_.active = false;
            return ramp_.to;
        }
        return ramp_.from + (ramp_.to - ramp_.from) * smooth(ramp_.elapsed / ramp_.duration);
    }

    // Deviation from the plateau as a function of the plateau time (wave / drop).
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

    // Uniformly distributed random number in [low, high).
    double uniform(double low, double high)
    {
        rng_ ^= rng_ << 13;   // xorshift32: deterministic per seed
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
