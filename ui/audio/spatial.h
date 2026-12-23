// Spatial audio: where a receiver sits around the listener's head, and the
// per-stream stage that puts it there.
//
// WHAT IT IS FOR. With the switch on, every heard receiver is placed by its
// absolute frequency across the radio's whole captured span: the low edge
// hard left, the centre ahead, the high edge hard right, for headphones. The
// captured span and not the zoomed view, so zooming does not move a station.
//
// THE MODEL is a rigid spherical head, written from published formulas:
//
//   The time difference is Woodworth's, (a/c)(theta + sin theta) for a source
//   at azimuth theta, a the head's radius and c the speed of sound. R. S.
//   Woodworth, Experimental Psychology, 1938, as given in C. P. Brown and
//   R. O. Duda, "A Structural Model for Binaural Sound Synthesis", IEEE
//   Transactions on Speech and Audio Processing 6(5), 1998, pp. 476-488.
//
//   The head shadow is the one-pole, one-zero filter of that same paper,
//   (1 + j alpha w / 2w0) / (1 + j w / 2w0) with w0 = c/a and
//   alpha(phi) = (1 + m/2) + (1 - m/2) cos(180 phi / phi_min), phi the angle
//   between the source and the ear, m = 0.1 and phi_min = 150 degrees.
//
//   The filter leads at the near ear, so a low tone arrives further apart
//   than Woodworth's 656 us at 90 degrees: 857 us at 300 Hz. The paper counts
//   on that, since a real head's delay grows toward low frequencies too.
//
// TWO THINGS ARE THIS FILE'S AND NOT THE PAPER'S.
//
//   Both ears are divided by the response an ear has to a source dead ahead,
//   which leaves the difference between the ears exactly as the paper has it
//   and makes a receiver at the centre of the span come through flat. The
//   quotient is still one pole and one zero, and its pole no longer depends
//   on the angle. That is what lets one filter serve both ears and lets the
//   angle move without disturbing any filter's state: an ear is a delay and a
//   weighted sum of the stream and one low-passed copy of it.
//
//   The far ear is also turned down by up to kFarEarDb at every frequency. A
//   sphere shadows little under 500 Hz, and decoded voice is 8000 S/s with
//   nothing above 4 kHz, where the filter has most of its effect. A source
//   close to the head does make a level difference at low frequencies
//   (Duda and Martens, "Range dependence of the response of a spherical head
//   model", JASA 104(5), 1998); the figure is chosen and not derived.
//
// The pair is then scaled so the power in the two ears at kLevelReferenceHz
// is what it is dead ahead, so a receiver is not louder for being at an edge.
//
// Qt-free and header-only, so ui/tests drives it with no window and no card.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <numbers>
#include <vector>

namespace revenant::ui {

inline constexpr double kHeadRadiusM = 0.0875;
inline constexpr double kSoundSpeedMps = 343.0;
inline constexpr double kFarEarDb = 6.0;
inline constexpr double kLevelReferenceHz = 1'000.0;

// How far the receivers beside a heard focused one are turned down.
inline constexpr double kFocusDuckDb = 6.0;

// Radians, negative to the left and positive to the right, 0 ahead. Outside
// the span is held at the nearer edge, and a span with no width, which is
// what there is before an engine has described its source, puts everything
// ahead.
[[nodiscard]] inline float span_azimuth(double absolute_hz, double low_hz, double high_hz)
{
    const double width = high_hz - low_hz;
    if (!std::isfinite(absolute_hz) || !std::isfinite(width) || width <= 0.0) {
        return 0.0F;
    }
    const double across = std::clamp((absolute_hz - low_hz) / width, 0.0, 1.0);
    return static_cast<float>((across - 0.5) * std::numbers::pi);
}

// One ear: what it hears is direct * x + smoothed * lowpass(x), delay_s late.
struct EarCue {
    double delay_s = 0.0;
    double direct = 1.0;
    double smoothed = 0.0;
};

struct BinauralCue {
    EarCue left;
    EarCue right;
};

// alpha(phi) above, phi in radians.
[[nodiscard]] inline double head_shadow_alpha(double incidence)
{
    constexpr double kAlphaMin = 0.1;
    constexpr double kThetaMin = 150.0 / 180.0 * std::numbers::pi;
    return (1.0 + kAlphaMin / 2.0) +
           (1.0 - kAlphaMin / 2.0) * std::cos(incidence / kThetaMin * std::numbers::pi);
}

// The corner of the shared low-pass, 2 w0 / alpha(90 degrees), in hertz.
[[nodiscard]] inline double head_shadow_corner_hz()
{
    return 2.0 * (kSoundSpeedMps / kHeadRadiusM) / head_shadow_alpha(0.5 * std::numbers::pi) /
           (2.0 * std::numbers::pi);
}

// The largest delay between the ears, at 90 degrees.
[[nodiscard]] inline double max_interaural_delay_s()
{
    return kHeadRadiusM / kSoundSpeedMps * (0.5 * std::numbers::pi + 1.0);
}

// The cues for a source at `azimuth`. Delays are around zero, half of the
// difference earlier at the near ear and half later at the far one, so the
// placer adds its own fixed delay to both.
[[nodiscard]] inline BinauralCue binaural_cue(double azimuth)
{
    constexpr double kSide = 0.5 * std::numbers::pi;
    const double theta = std::clamp(std::abs(azimuth), 0.0, kSide);
    const double itd = kHeadRadiusM / kSoundSpeedMps * (theta + std::sin(theta));

    const double ahead = head_shadow_alpha(kSide);
    EarCue near_ear;
    EarCue far_ear;
    near_ear.delay_s = -0.5 * itd;
    far_ear.delay_s = 0.5 * itd;
    near_ear.direct = head_shadow_alpha(kSide - theta) / ahead;
    far_ear.direct = head_shadow_alpha(kSide + theta) / ahead;
    near_ear.smoothed = 1.0 - near_ear.direct;
    far_ear.smoothed = 1.0 - far_ear.direct;

    const double far_gain = std::pow(10.0, -kFarEarDb * std::sin(theta) / 20.0);
    far_ear.direct *= far_gain;
    far_ear.smoothed *= far_gain;

    // |direct + smoothed / (1 + jx)|^2 at the reference.
    const double x = kLevelReferenceHz / head_shadow_corner_hz();
    const auto power = [x](const EarCue& ear) {
        const double dc = ear.direct + ear.smoothed;
        return (dc * dc + ear.direct * ear.direct * x * x) / (1.0 + x * x);
    };
    const double level = 1.0 / std::sqrt(0.5 * (power(near_ear) + power(far_ear)));
    for (EarCue* ear : {&near_ear, &far_ear}) {
        ear->direct *= level;
        ear->smoothed *= level;
    }
    return azimuth < 0.0 ? BinauralCue{near_ear, far_ear} : BinauralCue{far_ear, near_ear};
}

// One stream's place. Fed mono at the device's rate, adds a stereo pair.
//
// NOTHING HERE STEPS. The two delays and the four weights glide to where the
// azimuth and the level put them, over kGlideMs, and the delays are
// fractional, so a retune slides the receiver across. A stream that starts
// is put at its place at once, before its first sample, and faded in over
// kFadeMs; one that stops leaves its last output to decay to zero, because
// its audio is gone by the time the mix hears that it stopped.
class SpatialPlacer {
public:
    static constexpr double kGlideMs = 40.0;
    static constexpr double kFadeMs = 5.0;

    void configure(std::uint32_t rate)
    {
        const double fs = static_cast<double>(std::max<std::uint32_t>(rate, 1));
        fs_ = fs;
        // Whole, so a receiver dead ahead is read between no two samples and
        // comes through exactly.
        centre_delay_ = std::ceil(0.5 * max_interaural_delay_s() * fs) + 2.0;
        history_ = static_cast<std::size_t>(2.0 * centre_delay_) + 4;

        // The low-pass by the bilinear transform, prewarped at its corner.
        const double warped = std::tan(std::numbers::pi *
                                       std::min(head_shadow_corner_hz() / fs, 0.45));
        feed_ = static_cast<float>(warped / (1.0 + warped));
        back_ = static_cast<float>((1.0 - warped) / (1.0 + warped));

        glide_ = 1.0 - std::exp(-1000.0 * static_cast<double>(kBlock) / (kGlideMs * fs));
        fade_step_ = static_cast<float>(1000.0 / (kFadeMs * fs));
        tail_decay_ = static_cast<float>(std::exp(-1000.0 / (kFadeMs * fs)));
        running_ = false;
        tail_ = {0.0F, 0.0F};
        last_ = {0.0F, 0.0F};
    }

    [[nodiscard]] bool running() const { return running_; }

    // The delay both ears share, in frames.
    [[nodiscard]] double centre_delay() const { return centre_delay_; }

    // The next process() is a new stream's first: at its place at once, with
    // nothing of the last one behind it but its decaying tail. `faded` false
    // starts at full level, for a stream that was already playing when the
    // switch went on.
    void start(bool faded)
    {
        stop();
        line_.assign(history_, 0.0F);
        smooth_.assign(history_, 0.0F);
        last_in_ = 0.0F;
        last_smooth_ = 0.0F;
        fade_ = faded ? 0.0F : 1.0F;
        snap_ = true;
        running_ = true;
    }

    // The stream has gone.
    void stop()
    {
        if (!running_) {
            return;
        }
        running_ = false;
        for (std::size_t ear = 0; ear < 2; ++ear) {
            tail_[ear] += last_[ear];
            last_[ear] = 0.0F;
        }
    }

    // Silent at once, tail and all.
    void clear()
    {
        running_ = false;
        tail_ = {0.0F, 0.0F};
        last_ = {0.0F, 0.0F};
    }

    // Adds `frames` placed frames of `mono` into the pair at `out`, which has
    // `stride` floats per frame. `weights`, when not null, scales each frame.
    void process(const float* mono, std::size_t frames, float azimuth, float level, float* out,
                 std::size_t stride, const float* weights)
    {
        if (!running_ || frames == 0) {
            return;
        }
        aim(azimuth, level);

        line_.resize(history_ + frames);
        smooth_.resize(history_ + frames);
        for (std::size_t i = 0; i < frames; ++i) {
            // One bad sample would otherwise stay in the recursion for ever.
            const float in = std::isfinite(mono[i]) ? mono[i] : 0.0F;
            float low = feed_ * (in + last_in_) + back_ * last_smooth_;
            // Out of the denormals, which a silent stream decays into.
            low = std::abs(low) < 1e-15F ? 0.0F : low;
            line_[history_ + i] = in;
            smooth_[history_ + i] = low;
            last_in_ = in;
            last_smooth_ = low;
        }

        for (std::size_t done = 0; done < frames;) {
            const std::size_t block = std::min(kBlock, frames - done);
            const double toward =
                block == kBlock
                    ? glide_
                    : 1.0 - std::exp(-1000.0 * static_cast<double>(block) / (kGlideMs * fs_));
            for (std::size_t ear = 0; ear < 2; ++ear) {
                run_ear(ear, done, block, toward, out + done * stride + ear, stride,
                        weights == nullptr ? nullptr : weights + done);
            }
            fade_ = std::min(1.0F, fade_ + fade_step_ * static_cast<float>(block));
            done += block;
        }

        line_.erase(line_.begin(), line_.begin() + static_cast<std::ptrdiff_t>(frames));
        smooth_.erase(smooth_.begin(), smooth_.begin() + static_cast<std::ptrdiff_t>(frames));
    }

    // Adds what is left of a stream that stopped.
    void drain(std::size_t frames, float* out, std::size_t stride, const float* weights)
    {
        for (std::size_t ear = 0; ear < 2; ++ear) {
            float value = tail_[ear];
            if (value == 0.0F) {
                continue;
            }
            for (std::size_t i = 0; i < frames; ++i) {
                out[i * stride + ear] += weights == nullptr ? value : weights[i] * value;
                value *= tail_decay_;
            }
            tail_[ear] = std::abs(value) < 1e-6F ? 0.0F : value;
        }
    }

private:
    // Frames between two readings of the glide, with a straight line between.
    static constexpr std::size_t kBlock = 32;

    struct Ear {
        double delay = 0.0;
        double direct = 0.0;
        double smoothed = 0.0;
    };

    void aim(float azimuth, float level)
    {
        if (!snap_ && azimuth == aimed_azimuth_ && level == aimed_level_) {
            return;
        }
        aimed_azimuth_ = azimuth;
        aimed_level_ = level;
        const BinauralCue cue = binaural_cue(static_cast<double>(azimuth));
        const std::array<EarCue, 2> ears{cue.left, cue.right};
        for (std::size_t ear = 0; ear < 2; ++ear) {
            target_[ear].delay = centre_delay_ + ears[ear].delay_s * fs_;
            target_[ear].direct = ears[ear].direct * static_cast<double>(level);
            target_[ear].smoothed = ears[ear].smoothed * static_cast<double>(level);
        }
        if (snap_) {
            now_ = target_;
            snap_ = false;
        }
    }

    // One step of a glide, landing on the target once it is `close` to it.
    [[nodiscard]] static double approach(double from, double to, double toward, double close)
    {
        const double next = from + (to - from) * toward;
        return std::abs(to - next) < close ? to : next;
    }

    // The four weights that read a signal between samples 1 and 2 of four,
    // `part` of the way: cubic Lagrange interpolation, T. I. Laakso et al.,
    // "Splitting the Unit Delay", IEEE Signal Processing Magazine 13(1), 1996.
    [[nodiscard]] static std::array<float, 4> between(float part)
    {
        const float a = part + 1.0F;
        const float b = part;
        const float c = part - 1.0F;
        const float d = part - 2.0F;
        return {-b * c * d / 6.0F, a * c * d / 2.0F, -a * b * d / 2.0F, a * b * c / 6.0F};
    }

    void run_ear(std::size_t ear, std::size_t done, std::size_t block, double toward, float* out,
                 std::size_t stride, const float* weights)
    {
        const Ear from = now_[ear];
        const Ear& to = target_[ear];
        Ear& now = now_[ear];
        now.delay = approach(from.delay, to.delay, toward, 1e-4);
        now.direct = approach(from.direct, to.direct, toward, 1e-6);
        now.smoothed = approach(from.smoothed, to.smoothed, toward, 1e-6);

        const double per = 1.0 / static_cast<double>(block);
        const double delay_step = (now.delay - from.delay) * per;
        const auto direct_step = static_cast<float>((now.direct - from.direct) * per);
        const auto smoothed_step = static_cast<float>((now.smoothed - from.smoothed) * per);
        auto direct = static_cast<float>(from.direct);
        auto smoothed = static_cast<float>(from.smoothed);
        const bool still = delay_step == 0.0;

        float value = last_[ear];
        const double base = static_cast<double>(history_ + done);
        std::array<float, 4> w{};
        std::size_t lag = 0;
        for (std::size_t i = 0; i < block; ++i) {
            if (i == 0 || !still) {
                const double at = base + static_cast<double>(i) - from.delay -
                                  delay_step * static_cast<double>(i);
                const auto whole = static_cast<std::size_t>(at);
                w = between(static_cast<float>(at - static_cast<double>(whole)));
                lag = whole - 1 - i;
            }
            const float* x = &line_[lag + i];
            const float* s = &smooth_[lag + i];
            const float sum = direct * (w[0] * x[0] + w[1] * x[1] + w[2] * x[2] + w[3] * x[3]) +
                              smoothed * (w[0] * s[0] + w[1] * s[1] + w[2] * s[2] + w[3] * s[3]);
            const float fade = fade_ >= 1.0F
                                   ? 1.0F
                                   : std::min(1.0F, fade_ + fade_step_ * static_cast<float>(i));
            value = fade * sum;
            out[i * stride] += weights == nullptr ? value : weights[i] * value;
            direct += direct_step;
            smoothed += smoothed_step;
        }
        last_[ear] = value;
    }

    double fs_ = 48'000.0;
    double centre_delay_ = 0.0;
    std::size_t history_ = 0;
    float feed_ = 1.0F;
    float back_ = 0.0F;
    double glide_ = 1.0;
    float fade_step_ = 1.0F;
    float tail_decay_ = 0.0F;

    bool running_ = false;
    bool snap_ = true;
    float aimed_azimuth_ = 0.0F;
    float aimed_level_ = 0.0F;
    std::array<Ear, 2> now_{};
    std::array<Ear, 2> target_{};

    // The stream and its low-passed copy, the last history_ frames of each
    // between pulls and the pull's own frames after them during one.
    std::vector<float> line_;
    std::vector<float> smooth_;
    float last_in_ = 0.0F;
    float last_smooth_ = 0.0F;

    float fade_ = 1.0F;
    std::array<float, 2> last_{};
    std::array<float, 2> tail_{};
};

}  // namespace revenant::ui
