#include "core/decode/fsk.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

namespace revenant::decode {

namespace {

// Running sums over a boxcar drift as rounding accumulates in the add and the
// subtract. Rebuilding the sum from the ring this often bounds the drift to
// what a few hundred windows can gather, which in double precision is far
// below anything a float output can show, while costing one extra pass per
// that many windows.
constexpr std::uint64_t kResumEveryWindows = 256;

// exp(-j * 2*pi * f * n / rate), with the phase reduced in integers so it is
// exact at any n. Both factors are below rate after reduction, so the
// product is below rate^2, which fits in 64 bits for any rate this engine
// accepts.
std::complex<double> mixer(Hertz frequency, SampleRate rate, std::uint64_t n) {
    const auto r = static_cast<std::uint64_t>(rate);
    const auto f = static_cast<std::uint64_t>(frequency) % r;
    const std::uint64_t cycle = (f * (n % r)) % r;
    const double angle =
        -2.0 * std::numbers::pi * static_cast<double>(cycle) / static_cast<double>(rate);
    return {std::cos(angle), std::sin(angle)};
}

std::size_t window_for(SampleRate rate, double symbol_rate) {
    const double samples = static_cast<double>(rate) / symbol_rate;
    return std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(samples)));
}

}  // namespace

// ---------------------------------------------------------------------------
// ToneDiscriminator
// ---------------------------------------------------------------------------

Expected<ToneDiscriminator> ToneDiscriminator::create(const ToneDiscriminatorConfig& config) {
    if (config.rate <= 0) {
        return fail("a tone discriminator needs a positive sample rate");
    }
    if (!(config.symbol_rate > 0.0) ||
        config.symbol_rate * 2.0 > static_cast<double>(config.rate)) {
        return fail("a tone discriminator needs a bit rate between zero and half the sample rate");
    }
    if (config.mark_hz <= 0 || config.space_hz <= 0 || config.mark_hz * 2 >= config.rate ||
        config.space_hz * 2 >= config.rate) {
        return fail("both tones must lie between zero and half the sample rate");
    }
    if (config.mark_hz == config.space_hz) {
        return fail("mark and space must be different frequencies");
    }

    ToneDiscriminator d;
    d.rate_ = config.rate;
    d.mark_hz_ = config.mark_hz;
    d.space_hz_ = config.space_hz;
    d.window_ = window_for(config.rate, config.symbol_rate);
    d.reset();
    return d;
}

void ToneDiscriminator::reset() {
    mark_ring_.assign(window_, {});
    space_ring_.assign(window_, {});
    mark_sum_ = {};
    space_sum_ = {};
    ring_pos_ = 0;
    count_ = 0;
}

void ToneDiscriminator::process(ConstRealSpan in, std::vector<float>& soft) {
    soft.reserve(soft.size() + in.size());
    const std::uint64_t resum_period = static_cast<std::uint64_t>(window_) * kResumEveryWindows;

    for (const float sample : in) {
        const double x = static_cast<double>(sample);
        const std::complex<double> m = x * mixer(mark_hz_, rate_, count_);
        const std::complex<double> s = x * mixer(space_hz_, rate_, count_);

        mark_sum_ += m - mark_ring_[ring_pos_];
        space_sum_ += s - space_ring_[ring_pos_];
        mark_ring_[ring_pos_] = m;
        space_ring_[ring_pos_] = s;
        ring_pos_ = (ring_pos_ + 1 == window_) ? 0 : ring_pos_ + 1;
        ++count_;

        if (count_ % resum_period == 0) {
            mark_sum_ = {};
            space_sum_ = {};
            for (std::size_t i = 0; i < window_; ++i) {
                mark_sum_ += mark_ring_[i];
                space_sum_ += space_ring_[i];
            }
        }

        const double pm = std::norm(mark_sum_);
        const double ps = std::norm(space_sum_);
        const double total = pm + ps;
        soft.push_back(total > 0.0 ? static_cast<float>((pm - ps) / total) : 0.0F);
    }
}

// ---------------------------------------------------------------------------
// LevelDiscriminator
// ---------------------------------------------------------------------------

Expected<LevelDiscriminator> LevelDiscriminator::create(const LevelDiscriminatorConfig& config) {
    if (config.rate <= 0) {
        return fail("a level discriminator needs a positive sample rate");
    }
    if (!(config.symbol_rate > 0.0) ||
        config.symbol_rate * 2.0 > static_cast<double>(config.rate)) {
        return fail("a level discriminator needs a bit rate between zero and half the sample rate");
    }
    if (!(config.tracking_bits >= 1.0)) {
        return fail("the level tracker needs at least one bit to average over");
    }
    if (!(config.click_limit_levels == 0.0 || config.click_limit_levels > 1.0)) {
        return fail("the level discriminator's limit must be zero, for none, or above one level");
    }

    LevelDiscriminator d;
    d.limit_levels_ = config.click_limit_levels;
    d.window_ = window_for(config.rate, config.symbol_rate);
    d.alpha_ = config.symbol_rate / (config.tracking_bits * static_cast<double>(config.rate));
    d.settle_samples_ = static_cast<std::uint64_t>(std::ceil(1.0 / d.alpha_));
    d.reset();
    return d;
}

void LevelDiscriminator::reset() {
    ring_.assign(window_, 0.0);
    sum_ = 0.0;
    heard_ring_.assign(window_, 0.0);
    heard_sum_ = 0.0;
    ring_pos_ = 0;
    count_ = 0;
    mean_ = 0.0;
    level_ = 0.0;
    primed_ = false;
}

void LevelDiscriminator::process(ConstRealSpan in, std::vector<float>& soft) {
    soft.reserve(soft.size() + in.size());
    const std::uint64_t resum_period = static_cast<std::uint64_t>(window_) * kResumEveryWindows;
    const double scale = 1.0 / static_cast<double>(window_);

    for (const float sample : in) {
        const double heard = static_cast<double>(sample);
        double x = heard;
        // Only once the trackers have had their own time constant to settle:
        // the level starts from the first sample's share of an empty boxcar,
        // and a limit drawn from it would hold the level down while it grew.
        if (limit_levels_ > 0.0 && count_ >= settle_samples_ && level_ > 0.0) {
            const double reach = limit_levels_ * level_;
            x = std::clamp(x, mean_ - reach, mean_ + reach);
        }
        sum_ += x - ring_[ring_pos_];
        ring_[ring_pos_] = x;
        heard_sum_ += heard - heard_ring_[ring_pos_];
        heard_ring_[ring_pos_] = heard;
        ring_pos_ = (ring_pos_ + 1 == window_) ? 0 : ring_pos_ + 1;
        ++count_;
        if (count_ % resum_period == 0) {
            sum_ = std::accumulate(ring_.begin(), ring_.end(), 0.0);
            heard_sum_ = std::accumulate(heard_ring_.begin(), heard_ring_.end(), 0.0);
        }

        // The trackers follow the input as it came. Fed from the limited sum
        // they would shrink on noise, whose average over a bit is far below
        // two levels, and the limit with them, until nothing passed.
        const double tracked = heard_sum_ * scale;
        if (!primed_) {
            // Start the level tracker from the first magnitude rather than
            // from zero, so the first bits out are scaled rather than
            // divided by nothing.
            level_ = std::abs(tracked);
            primed_ = true;
        }
        mean_ += alpha_ * (tracked - mean_);
        level_ += alpha_ * (std::abs(tracked - mean_) - level_);
        const double centred = sum_ * scale - mean_;
        soft.push_back(level_ > 0.0 ? static_cast<float>(centred / level_) : 0.0F);
    }
}

// ---------------------------------------------------------------------------
// BitClock
// ---------------------------------------------------------------------------

Expected<BitClock> BitClock::create(const BitClockConfig& config) {
    if (config.rate <= 0) {
        return fail("a bit clock needs a positive sample rate");
    }
    if (!(config.symbol_rate > 0.0) ||
        config.symbol_rate * 2.0 > static_cast<double>(config.rate)) {
        return fail("a bit clock needs a bit rate between zero and half the sample rate");
    }
    if (!(config.phase_gain > 0.0 && config.phase_gain <= 1.0) ||
        !(config.frequency_gain >= 0.0 && config.frequency_gain <= 1.0) ||
        !(config.max_rate_error >= 0.0 && config.max_rate_error < 0.5)) {
        return fail("bit clock gains must lie in (0, 1] and the rate bound in [0, 0.5)");
    }
    if (!(config.hang_up_bits >= 1.0) || !(config.hang_up_ratio > 1.0)) {
        return fail("the hang-up detector needs at least one bit to average and a ratio above one");
    }

    BitClock c;
    c.config_ = config;
    c.nominal_step_ = config.symbol_rate / static_cast<double>(config.rate);
    c.level_alpha_ = 1.0 / config.hang_up_bits;
    c.reset();
    return c;
}

void BitClock::reset() {
    step_ = nominal_step_;
    phase_ = 0.0;
    emitted_ = false;
    previous_ = 0.0F;
    have_previous_ = false;
    index_ = 0;
    last_centre_ = 0.0;
    have_last_centre_ = false;
    boundary_ = 0.0;
    have_boundary_ = false;
    centre_level_ = 0.0;
    boundary_level_ = 0.0;
    tau_level_ = 0.0;
    level_bits_ = 0;
    hang_ups_ = 0;
}

void BitClock::process(ConstRealSpan soft, std::vector<SoftBit>& out) {
    const double low = nominal_step_ * (1.0 - config_.max_rate_error);
    const double high = nominal_step_ * (1.0 + config_.max_rate_error);

    for (const float s : soft) {
        const double before = phase_;
        phase_ += step_;
        const auto at = [&](double target) {
            const double u = std::clamp((target - before) / step_, 0.0, 1.0);
            return std::pair{
                static_cast<double>(previous_) + u * static_cast<double>(s - previous_), u};
        };

        if (have_previous_ && !emitted_ && phase_ >= 0.5) {
            const auto [centre, u] = at(0.5);
            SoftBit bit;
            bit.value = static_cast<float>(centre);
            bit.position = (u < 0.5) ? index_ - 1 : index_;
            out.push_back(bit);
            emitted_ = true;

            if (have_last_centre_ && have_boundary_) {
                // Gardner: on a ramp from -1 to +1 over one bit, a boundary
                // reading taken tau bits after the crossing reads 2*tau, and
                // the change across it is 2, so the product is 4*tau. Late
                // reads positive, and a late loop is behind, so the phase
                // goes forward.
                const double tau = std::clamp((centre - last_centre_) * boundary_ / 4.0, -0.5, 0.5);
                tau_level_ += level_alpha_ * (tau - tau_level_);
                phase_ += config_.phase_gain * tau;
                step_ = std::clamp(step_ + config_.frequency_gain * tau * nominal_step_, low, high);
            }
            last_centre_ = centre;
            have_last_centre_ = true;

            if (have_boundary_) {
                centre_level_ += level_alpha_ * (std::abs(centre) - centre_level_);
                boundary_level_ += level_alpha_ * (std::abs(boundary_) - boundary_level_);
                ++level_bits_;
                if (static_cast<double>(level_bits_) >= config_.hang_up_bits &&
                    boundary_level_ > config_.hang_up_ratio * centre_level_) {
                    // Half a bit the way the loop was already leaving, which
                    // is away from the boundary it sits beside, so the bit it
                    // has been reading stays the bit it reads and none is
                    // lost or read twice. The two readings trade places, so
                    // their averages do too, and the Gardner error is not
                    // taken across the move.
                    phase_ += tau_level_ >= 0.0 ? 0.5 : -0.5;
                    tau_level_ = 0.0;
                    std::swap(centre_level_, boundary_level_);
                    level_bits_ = 0;
                    have_last_centre_ = false;
                    ++hang_ups_;
                }
            }
            have_boundary_ = false;
        }

        if (phase_ >= 1.0) {
            if (have_previous_) {
                boundary_ = at(1.0).first;
                have_boundary_ = true;
            }
            phase_ -= 1.0;
            emitted_ = false;
        }

        previous_ = s;
        have_previous_ = true;
        ++index_;
    }
}

}  // namespace revenant::decode
