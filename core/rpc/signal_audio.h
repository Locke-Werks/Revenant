// A signal decoder plugin's audio, joined to the receiver's own.
//
// The decoder hands its audio over in bursts, at its own rate and level, some
// time after the air it came from. A listener hears one stream, at the rate
// and channels the receiver has always had. This holds the bursts, brings them
// to the receiver's rate, and decides chunk by chunk which of the two a
// listener hears.
//
// NEVER A CLICK. The two streams are faded against each other over
// kSignalFadeSeconds. The decoder's audio is only let in once enough is held,
// and it is taken out while at least one fade's worth is still there to fade.
//
// THE LEVEL. A plugin's audio is at whatever level the station sent it, and
// the receiver's own at the level its modulation gave. What the listener has
// been hearing sets the level, and the decoder's audio is brought to the same
// mean power, as far as 12 dB either way reaches. A program's first moments
// say little about how loud it is, so it comes in no louder than it was sent,
// and lower if what is held is already too loud. From there it is turned up
// slowly, and down as fast as it is too loud: what is held is looked at before
// it is heard. The gain never takes a peak past full scale. It is lowered
// smoothly over a fade's length before the peak is due, out of what is held
// anyway, so none of this adds delay.
//
// TWO CLOCKS. The station's audio clock and the radio's sample clock differ by
// some parts in a million, so over an hour the held audio would run dry or
// pile up. The resampler's ratio is steered by up to a tenth of a percent to
// hold the depth, which is far below what can be heard as pitch.
//
// THREADS. push, flush and release_hold are the decoder thread's; mix is
// whichever thread the receiver's audio arrives on. The lock between them is
// held only to copy samples and to measure the few tenths of a second about to
// be heard.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <numbers>
#include <span>
#include <vector>

namespace revenant::rpc {

inline constexpr double kSignalFadeSeconds = 0.04;

// How much is held before the decoder's audio comes in. It starts low, because
// it is delay the listener waits through, and grows when a decoder that hands
// over longer bursts runs it dry.
inline constexpr double kSignalDepthSeconds = 0.3;
inline constexpr double kSignalMaxDepthSeconds = 2.0;

// Past this the oldest goes: the receiver's stream is not taking it.
inline constexpr double kSignalHeldSeconds = 4.0;

// How long silence may stand in for a program just chosen. The receiver's own
// audio is another program, and a burst of that between two choices is worse
// than a pause.
inline constexpr double kSignalHoldSeconds = 4.0;

inline constexpr double kSignalMaxGain = 4.0;

// How fast the gain moves, in decibels a second. Up is too slow to be heard as
// a move. Down is a little faster, for a program that is louder than its
// beginning was, and much faster for as long as what is about to be heard is
// kSignalTooLoud times the level it should have. Speech and most music swing
// by less than that around their mean, so they do not pump the gain.
inline constexpr double kSignalUpRate = 0.5;
inline constexpr double kSignalDownRate = 3.0;
inline constexpr double kSignalTooLoudRate = 20.0;
inline constexpr double kSignalTooLoud = 1.6;  // 4 dB

// How much of what is held is measured for that: about as long as the ear
// takes to judge how loud something is.
inline constexpr double kSignalAheadSeconds = 0.4;

inline constexpr double kSignalSteer = 0.001;

// Any rate to any rate, stereo, with a ratio that can be steered while it runs.
// A Kaiser-windowed sinc evaluated from a table, linear between its rows:
// Oppenheim and Schafer, Discrete-Time Signal Processing, section 7.6.
class SignalResampler {
public:
    SignalResampler(double in_rate, double out_rate)
        : step_(in_rate / out_rate),
          scale_(std::min(1.0, out_rate / in_rate)),
          half_(static_cast<std::size_t>(std::ceil(kLobes / scale_))) {
        constexpr double kBeta = 7.86;  // 80 dB
        table_.resize((kPhases + 1) * 2 * half_);
        for (std::size_t phase = 0; phase <= kPhases; ++phase) {
            const double frac = static_cast<double>(phase) / static_cast<double>(kPhases);
            double sum = 0.0;
            for (std::size_t k = 0; k < 2 * half_; ++k) {
                const double t = static_cast<double>(k) - static_cast<double>(half_) + 1.0 - frac;
                const double x = kBand * scale_ * t;
                const double sinc =
                    std::abs(x) < 1e-9 ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
                const double edge = t / static_cast<double>(half_);
                const double window =
                    std::abs(edge) >= 1.0 ? 0.0 : bessel(kBeta * std::sqrt(1.0 - edge * edge));
                row(phase)[k] = static_cast<float>(sinc * window);
                sum += sinc * window;
            }
            // Unit gain at DC for every phase, so no ripple rides on the phase.
            for (std::size_t k = 0; k < 2 * half_; ++k) {
                row(phase)[k] = static_cast<float>(row(phase)[k] / sum);
            }
        }
        reset();
    }

    void reset() {
        held_.assign(2 * (half_ - 1), 0.0F);
        at_ = static_cast<double>(half_ - 1);
    }

    // `in` and `out` are interleaved stereo. `steer` above zero takes the input
    // faster, which leaves less of it held.
    void process(std::span<const float> in, double steer, std::vector<float>& out) {
        held_.insert(held_.end(), in.begin(), in.end());
        const std::size_t frames = held_.size() / 2;
        const double step = step_ * (1.0 + steer);
        while (at_ + static_cast<double>(half_) < static_cast<double>(frames)) {
            const auto whole = static_cast<std::size_t>(at_);
            const double phase = (at_ - static_cast<double>(whole)) * static_cast<double>(kPhases);
            const auto low = std::min(static_cast<std::size_t>(phase), kPhases - 1);
            const auto blend = static_cast<float>(phase - static_cast<double>(low));
            const float* const a = row(low);
            const float* const b = row(low + 1);
            const float* const x = held_.data() + 2 * (whole + 1 - half_);
            float left = 0.0F;
            float right = 0.0F;
            for (std::size_t k = 0; k < 2 * half_; ++k) {
                const float tap = a[k] + blend * (b[k] - a[k]);
                left += tap * x[2 * k];
                right += tap * x[2 * k + 1];
            }
            out.push_back(left);
            out.push_back(right);
            at_ += step;
        }
        const auto whole = static_cast<std::size_t>(at_);
        const std::size_t spent = std::min(whole + 1 - half_, frames);
        held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(2 * spent));
        at_ -= static_cast<double>(spent);
    }

private:
    static constexpr std::size_t kPhases = 256;
    static constexpr double kLobes = 24.0;

    // The passband's share of the lower Nyquist.
    static constexpr double kBand = 0.92;

    [[nodiscard]] static double bessel(double x) {
        double sum = 1.0;
        double term = 1.0;
        for (int k = 1; k < 40; ++k) {
            const double f = x / (2.0 * k);
            term *= f * f;
            sum += term;
        }
        return sum;
    }

    [[nodiscard]] float* row(std::size_t phase) { return table_.data() + phase * 2 * half_; }

    double step_;
    double scale_;
    std::size_t half_;
    std::vector<float> table_;
    std::vector<float> held_;

    // Where the next output falls, in input frames from held_'s front.
    double at_ = 0.0;
};

class SignalAudioMixer {
public:
    SignalAudioMixer(std::uint32_t in_rate, std::uint32_t in_channels, std::uint32_t out_rate)
        : resampler_(in_rate, out_rate),
          in_channels_(in_channels),
          out_rate_(out_rate),
          fade_(std::max<std::size_t>(1, frames(kSignalFadeSeconds))),
          depth_(frames(kSignalDepthSeconds)) {}

    // Decoded audio a person should hear, interleaved, at the rate and
    // channels given to the constructor.
    void push(std::span<const float> pcm) {
        stereo_.clear();
        for (std::size_t i = 0; i + in_channels_ <= pcm.size(); i += in_channels_) {
            stereo_.push_back(pcm[i]);
            stereo_.push_back(in_channels_ > 1 ? pcm[i + 1] : pcm[i]);
        }
        fresh_.clear();
        resampler_.process(stereo_, steer_.load(std::memory_order_relaxed), fresh_);
        if (fresh_.empty()) {
            return;
        }

        double power = 0.0;
        for (const float x : fresh_) {
            power += static_cast<double>(x) * static_cast<double>(x);
        }
        power /= static_cast<double>(fresh_.size());

        const std::scoped_lock held(lock_);
        if (closed_) {
            return;
        }
        average(wet_power_, wet_seconds_, power, fresh_.size() / 2);
        held_.insert(held_.end(), fresh_.begin(), fresh_.end());
        if (depth_held() > frames(kSignalHeldSeconds)) {
            overflow();
        }
    }

    // What is held belongs to a program or a station the listener has left.
    // Enough of it stays to fade out, if it was being heard.
    // `hold` keeps silence rather than the receiver's own audio until the next
    // audio arrives, for a change of program.
    void flush(bool hold) {
        resampler_.reset();
        const std::scoped_lock held(lock_);
        leave();
        wet_power_ = 0.0;
        wet_seconds_ = 0.0;
        fresh_program_ = true;
        if (hold && !closed_) {
            // Only where the decoder was being heard: with the receiver's own
            // audio playing there is no reason to interrupt it.
            if (wet_ > 0.0 || silence_ > 0) {
                silence_ = frames(kSignalHoldSeconds);
            }
        } else {
            silence_ = 0;
        }
    }

    // Any thread. Fades out and takes nothing more, whatever the decoder's
    // thread is still busy with.
    void close() {
        const std::scoped_lock held(lock_);
        closed_ = true;
        silence_ = 0;
        leave();
    }

    // The lock went, so nothing is about to replace the silence.
    void release_hold() {
        const std::scoped_lock held(lock_);
        silence_ = 0;
    }

    // One chunk of the receiver's audio in, the same frames out as they should
    // be heard. True when any of the decoder's audio is in it.
    bool mix(std::span<const float> dry, std::uint32_t channels, bool dry_open,
             std::vector<float>& out) {
        out.assign(dry.begin(), dry.end());
        if (channels == 0) {
            return false;
        }
        const std::size_t count = dry.size() / channels;
        if (count == 0) {
            return false;
        }

        const std::scoped_lock held(lock_);
        if (dry_open) {
            double power = 0.0;
            for (const float x : dry) {
                power += static_cast<double>(x) * static_cast<double>(x);
            }
            average(dry_power_, dry_seconds_, power / static_cast<double>(dry.size()), count);
        }

        const std::size_t have = depth_held();
        if (playing_) {
            if (have < count + fade_) {
                // Nearly dry. The rest of what is held waits for more to join
                // it, and longer than last time.
                begin_end();
                depth_ = std::min(depth_ + depth_ / 2, frames(kSignalMaxDepthSeconds));
            }
        } else if (end_ == 0 && have >= depth_ + count) {
            playing_ = true;
            silence_ = 0;
            start_gain(count);
        }
        if (playing_) {
            set_gain(count);
            steer(have, count);
        }

        const double up = 1.0 / static_cast<double>(fade_);
        bool audible = false;
        for (std::size_t i = 0; i < count; ++i) {
            const bool decoder = playing_ || silence_ > 0;
            dry_ = std::clamp(dry_ + (decoder ? -up : up), 0.0, 1.0);
            if (silence_ > 0) {
                --silence_;
            }
            const bool sounding = playing_ || end_ > 0;
            if (playing_) {
                wet_ = std::min(wet_ + up, 1.0);
            } else if (end_ > 0) {
                wet_ = std::max(wet_ - down_, 0.0);
                --end_;
            } else {
                wet_ = 0.0;
            }
            if (dry_ >= 1.0 && !sounding) {
                continue;
            }

            float left = 0.0F;
            float right = 0.0F;
            if (sounding) {
                gain_ = move_ < 1.0 ? std::max(gain_ * move_, goal_)
                                    : std::min(gain_ * move_, goal_);
                const double gain = gain_ * law(wet_);
                left = level(held_[2 * head_], gain);
                right = level(held_[2 * head_ + 1], gain);
                ++head_;
                audible = true;
            }
            const auto own = static_cast<float>(law(dry_));
            float* const frame = out.data() + i * channels;
            for (std::uint32_t c = 0; c < channels; ++c) {
                frame[c] *= own;
            }
            if (channels == 1) {
                frame[0] += 0.5F * (left + right);
            } else {
                frame[0] += left;
                frame[1] += right;
            }
        }

        if (head_ > 0 && head_ * 4 >= held_.size()) {
            held_.erase(held_.begin(), held_.begin() + static_cast<std::ptrdiff_t>(2 * head_));
            head_ = 0;
        }
        audible_.store(playing_ || end_ > 0, std::memory_order_relaxed);
        return audible;
    }

    [[nodiscard]] bool audible() const { return audible_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t out_rate() const { return out_rate_; }

    // For the tests.
    [[nodiscard]] std::size_t held_frames() const {
        const std::scoped_lock held(lock_);
        return depth_held();
    }

private:
    [[nodiscard]] std::size_t frames(double seconds) const {
        return static_cast<std::size_t>(seconds * static_cast<double>(out_rate_));
    }
    [[nodiscard]] std::size_t depth_held() const { return held_.size() / 2 - head_; }

    // Equal power, for two streams that need not be the same program, and are
    // not aligned when they are.
    [[nodiscard]] static double law(double x) {
        return x >= 1.0 ? 1.0 : std::sin(x * std::numbers::pi / 2.0);
    }
    [[nodiscard]] static float level(float x, double gain) {
        return static_cast<float>(std::clamp(static_cast<double>(x) * gain, -1.0, 1.0));
    }

    // A mean over about three seconds, and over everything so far until then.
    void average(double& mean, double& seconds, double power, std::size_t count) const {
        const double length = static_cast<double>(count) / static_cast<double>(out_rate_);
        seconds = std::min(seconds + length, 3.0);
        mean += (power - mean) * std::min(1.0, length / seconds);
    }

    // Below -60 dBFS either side is a pause and says nothing about level.
    static constexpr double kQuiet = 1e-6;

    // The gain that brings `power` to the level the listener has been hearing.
    [[nodiscard]] double matching(double power) const {
        return std::clamp(std::sqrt(dry_power_ / std::max(power, kQuiet)), 1.0 / kSignalMaxGain,
                          kSignalMaxGain);
    }

    // The most gain that what is about to be heard may have without being
    // plainly too loud.
    [[nodiscard]] double loudest_gain() const {
        const std::size_t ahead = std::min(depth_held(), frames(kSignalAheadSeconds));
        double power = 0.0;
        for (std::size_t i = 2 * head_; i < 2 * (head_ + ahead); ++i) {
            power += static_cast<double>(held_[i]) * static_cast<double>(held_[i]);
        }
        power /= static_cast<double>(std::max<std::size_t>(1, 2 * ahead));
        return std::min(kSignalTooLoud * matching(power), kSignalMaxGain);
    }

    // The most gain that keeps the next `count` frames within full scale. What
    // was sent past full scale is not the gain's to mend, and one broken sample
    // must not turn a program down.
    [[nodiscard]] double peak_gain(std::size_t count) const {
        const std::size_t ahead = std::min(depth_held(), count);
        double peak = 1.0 / kSignalMaxGain;
        for (std::size_t i = 2 * head_; i < 2 * (head_ + ahead); ++i) {
            peak = std::max(peak, std::abs(static_cast<double>(held_[i])));
        }
        return 1.0 / std::min(peak, 1.0);
    }

    // The decoder's audio is still silent here, so the gain may jump. A program
    // that only ran dry for a moment comes back with the gain it had.
    void start_gain(std::size_t count) {
        if (fresh_program_) {
            gain_ = 1.0;
            fresh_program_ = false;
        }
        if (dry_power_ >= kQuiet && wet_power_ >= kQuiet) {
            gain_ = std::min({gain_, matching(wet_power_), loudest_gain()});
        }
        gain_ = std::min(gain_, peak_gain(count + fade_));
        duck_ = 1.0;
    }

    // Where the gain goes over the next `count` frames, and by what factor a
    // frame.
    void set_gain(std::size_t count) {
        // A chunk and a fade: a peak the last chunk did not see is at least a
        // fade away, which is how long the gain takes to get out of its way.
        const double cap = peak_gain(count + fade_);
        double rate = 0.0;
        goal_ = gain_;
        if (dry_power_ >= kQuiet && wet_power_ >= kQuiet) {
            const double want = matching(wet_power_);
            const double most = loudest_gain();
            if (gain_ > most) {
                goal_ = most;
                rate = -kSignalTooLoudRate;
            } else if (gain_ > want) {
                goal_ = want;
                rate = -kSignalDownRate;
            } else {
                goal_ = std::max(gain_, std::min({want, most, cap}));
                rate = kSignalUpRate;
            }
        }
        move_ = std::pow(10.0, rate / 20.0 / static_cast<double>(out_rate_));
        if (gain_ > cap) {
            // Held at its steepest until it is there. Starting the fade over
            // with every chunk would bring the gain down too late.
            duck_ = std::min(duck_, std::pow(cap / gain_, 1.0 / static_cast<double>(fade_)));
            move_ = std::min(move_, duck_);
            goal_ = cap;
        } else {
            duck_ = 1.0;
        }
    }

    void steer(std::size_t have, std::size_t count) {
        // Averaged over about ten seconds, because the depth itself saws up and
        // down with the bursts.
        const double seconds = static_cast<double>(count) / static_cast<double>(out_rate_);
        const double excess = (static_cast<double>(have) - static_cast<double>(depth_)) /
                              static_cast<double>(depth_);
        excess_ += (excess - excess_) * std::min(1.0, seconds / 10.0);
        steer_.store(std::clamp(excess_, -1.0, 1.0) * kSignalSteer, std::memory_order_relaxed);
    }

    // The next frames held are the last of what is playing. While it plays at
    // least a fade is always held, because mix() ends it before that.
    void begin_end() {
        end_ = std::min(depth_held(), fade_);
        down_ = end_ > 0 ? wet_ / static_cast<double>(end_) : 0.0;
        playing_ = false;
    }

    // Drops everything but a fade of what is playing, or the rest of a fade
    // already under way.
    void leave() {
        if (playing_) {
            begin_end();
        }
        held_.resize(2 * (head_ + end_));
    }

    void overflow() {
        if (playing_) {
            leave();
            return;
        }
        // Nobody is taking it, or a fade is still waiting to be played.
        const std::size_t keep = std::min(depth_, depth_held() - end_);
        const auto from = held_.begin() + static_cast<std::ptrdiff_t>(2 * (head_ + end_));
        held_.erase(from, held_.end() - static_cast<std::ptrdiff_t>(2 * keep));
    }

    // The decoder thread's.
    SignalResampler resampler_;
    std::vector<float> stereo_;
    std::vector<float> fresh_;

    const std::uint32_t in_channels_;
    const std::uint32_t out_rate_;
    const std::size_t fade_;

    std::atomic<double> steer_{0.0};
    std::atomic<bool> audible_{false};

    mutable std::mutex lock_;

    // Interleaved stereo at out_rate_, heard from head_ on, in frames.
    std::vector<float> held_;
    std::size_t head_ = 0;

    // The first end_ frames held are a fade out under way, losing down_ each,
    // and what follows them is new.
    std::size_t end_ = 0;
    double down_ = 0.0;
    bool closed_ = false;

    bool playing_ = false;
    std::size_t depth_;
    std::size_t silence_ = 0;

    // Where each fade stands, 0 to 1.
    double wet_ = 0.0;
    double dry_ = 1.0;

    // The gain, where it is going, the factor a frame that takes it there, and
    // the steepest of those for a peak on its way.
    double gain_ = 1.0;
    double goal_ = 1.0;
    double move_ = 1.0;
    double duck_ = 1.0;

    // Nothing of this program has been heard yet.
    bool fresh_program_ = true;

    double wet_power_ = 0.0;
    double wet_seconds_ = 0.0;
    double dry_power_ = 0.0;
    double dry_seconds_ = 0.0;
    double excess_ = 0.0;
};

}  // namespace revenant::rpc
