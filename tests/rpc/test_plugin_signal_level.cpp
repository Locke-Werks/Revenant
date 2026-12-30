// core/rpc/signal_audio.h: how loud a signal decoder plugin's audio is when it
// takes the place of the receiver's own.
//
// The numbers here are a listener's and not the mixer's:
//
//   0.4 s   about how long the ear takes to judge how loud something is, and
//           the length of EBU Tech 3341's momentary loudness.
//   10 dB   heard as twice as loud. Past the first 0.4 s nobody should be left
//           with that.
//   1 s     about when a hand starts for the volume control. By then a sound
//           may be plainly louder than it should be, 6 dB, and no more.
//   3 s     Tech 3341's short-term loudness. By then the level should be
//           settled: within 3 dB, less than programs differ among themselves.
//   1 dB    about the least change in level that is noticed at all.
//
// The right level is the receiver's own mean power, as far as 12 dB of gain
// either way reaches it, which is what the header promises.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numbers>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/rpc/signal_audio.h"

using revenant::rpc::SignalAudioMixer;

namespace {

constexpr std::uint32_t kRate = 48'000;
constexpr std::size_t kChunk = 330;  // about what a 16384-sample block makes
constexpr double kOwnHz = 400.0;
constexpr double kDecoderHz = 1000.0;

// What the decoder sends, as an rms level over the seconds since its program
// began.
using Program = std::function<double(double)>;

double db(double ratio) {
    return 20.0 * std::log10(ratio);
}

double right_level(double own, double sent) {
    return std::clamp(own, sent / 4.0, sent * 4.0);
}

// `before` until `at`, then `after`. Over 10 ms, so that the program has no
// click of its own.
double change(double t, double at, double before, double after) {
    const double x = std::clamp((t - at) / 0.01, 0.0, 1.0);
    return before + (after - before) * 0.5 * (1.0 - std::cos(std::numbers::pi * x));
}

class Listener {
public:
    explicit Listener(double own) : own_(own) { listen(3.0); }

    SignalAudioMixer mixer{kRate, 2, kRate};

    // A program from its beginning, handed over in bursts of a tenth of a
    // second. What is measured afterwards is this program.
    void play(const Program& program, double seconds) {
        began_ = 0;
        std::size_t sent = 0;
        const auto bursts = static_cast<std::size_t>(std::lround(seconds * 10.0));
        for (std::size_t burst = 0; burst < bursts; ++burst) {
            std::vector<float> pcm;
            for (std::size_t i = 0; i < kRate / 10; ++i, ++sent) {
                const double t = static_cast<double>(sent) / kRate;
                const auto x = static_cast<float>(program(t) * std::numbers::sqrt2 *
                                                  std::sin(2.0 * std::numbers::pi * kDecoderHz * t));
                pcm.push_back(x);
                pcm.push_back(x);
            }
            mixer.push(pcm);
            listen(0.1);
        }
        REQUIRE(began_ > 0);
        REQUIRE(audible_);
    }

    void listen(double seconds) {
        std::vector<float> own(2 * kChunk);
        std::vector<float> out;
        owed_ += seconds * kRate;
        for (; owed_ >= static_cast<double>(kChunk); owed_ -= static_cast<double>(kChunk)) {
            for (std::size_t i = 0; i < kChunk; ++i) {
                const auto x = static_cast<float>(
                    own_ * std::numbers::sqrt2 *
                    std::sin(2.0 * std::numbers::pi * kOwnHz * static_cast<double>(own_at_++) /
                             kRate));
                own[2 * i] = x;
                own[2 * i + 1] = x;
            }
            const bool audible = mixer.mix(own, 2, true, out);
            if (audible && !audible_) {
                began_ = heard_.size();
            }
            audible_ = audible;
            for (std::size_t i = 0; i < kChunk; ++i) {
                heard_.push_back(out[2 * i]);
            }
        }
    }

    // Seconds of the program that have been heard.
    [[nodiscard]] double length() const {
        return static_cast<double>(heard_.size() - began_) / kRate;
    }

    // The rms level of a tenth of a second, from `t` into the program.
    [[nodiscard]] double level(double t) const {
        const std::size_t from = index(t);
        const std::size_t count = kRate / 10;
        REQUIRE(from + count <= heard_.size());
        double power = 0.0;
        for (std::size_t i = from; i < from + count; ++i) {
            power += static_cast<double>(heard_[i]) * heard_[i];
        }
        return std::sqrt(power / static_cast<double>(count));
    }

    [[nodiscard]] double loudest(double from, double to) const {
        double most = 0.0;
        for (double t = from; t + 0.1 <= to; t += 0.05) {
            most = std::max(most, level(t));
        }
        return most;
    }

    [[nodiscard]] double quietest(double from, double to) const {
        double least = 1e9;
        for (double t = from; t + 0.1 <= to; t += 0.05) {
            least = std::min(least, level(t));
        }
        return least;
    }

    // The most samples in a row at full scale. A sine that only touches full
    // scale has one there, so three are a flattened top.
    [[nodiscard]] std::size_t longest_clip() const {
        std::size_t most = 0;
        std::size_t run = 0;
        for (std::size_t i = began_; i < heard_.size(); ++i) {
            run = std::abs(heard_[i]) >= 0.999F ? run + 1 : 0;
            most = std::max(most, run);
        }
        return most;
    }

    // The third harmonic against the tone, at its worst over 20 ms. Flattened
    // tops make one wherever the ceiling is put, and this program has none.
    // Three percent is about where a listener starts to hear it.
    [[nodiscard]] double distortion() const {
        constexpr std::size_t kWindow = kRate / 50;
        double worst = 0.0;
        for (std::size_t at = index(0.1); at + kWindow <= heard_.size(); at += kWindow / 2) {
            worst = std::max(worst, partial(at, kWindow, 3.0 * kDecoderHz) /
                                        partial(at, kWindow, kDecoderHz));
        }
        return worst;
    }

    // The largest jump in the program, as a share of its loudest peak. Each
    // sample of a steady tone follows from the two before it, so what does not
    // follow is a jump. At a hundredth, 40 dB down, the tone hides it.
    [[nodiscard]] double click() const {
        const double turn = 2.0 * std::cos(2.0 * std::numbers::pi * kDecoderHz / kRate);
        double peak = 0.0;
        double jump = 0.0;
        for (std::size_t i = index(0.1); i < heard_.size(); ++i) {
            const double x = heard_[i];
            peak = std::max(peak, std::abs(x));
            jump = std::max(jump, std::abs(x - turn * heard_[i - 1] + heard_[i - 2]));
        }
        return jump / peak;
    }

private:
    [[nodiscard]] std::size_t index(double t) const {
        return began_ + static_cast<std::size_t>(t * kRate);
    }

    // One frequency's amplitude under a Hann window.
    [[nodiscard]] double partial(std::size_t from, std::size_t count, double hz) const {
        double re = 0.0;
        double im = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const double window = 1.0 - std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
                                                 static_cast<double>(count));
            const double at = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / kRate;
            re += window * heard_[from + i] * std::cos(at);
            im += window * heard_[from + i] * std::sin(at);
        }
        return 2.0 * std::hypot(re, im) / static_cast<double>(count);
    }

    double own_;
    std::vector<float> heard_;  // left channel
    std::size_t began_ = 0;
    bool audible_ = false;
    double owed_ = 0.0;
    std::size_t own_at_ = 0;
};

void check_unclipped(const Listener& listener) {
    CHECK(listener.longest_clip() < 3);
    CHECK(listener.distortion() < 0.03);
}

// A program that turned loud at `at` and stayed so.
void check_settles(const Listener& listener, double at, double right) {
    const double end = listener.length();
    REQUIRE(end > at + 4.0);
    CHECK(db(listener.loudest(at + 0.4, at + 1.0) / right) < 10.0);
    CHECK(db(listener.loudest(at + 1.0, at + 3.0) / right) < 6.0);
    CHECK(db(listener.loudest(at + 3.0, end) / right) < 3.0);
    CHECK(db(listener.quietest(at + 3.0, end) / right) > -3.0);
}

}  // namespace

TEST_CASE("signal decoder level: a program that starts quiet and turns loud", "[rpc][plugin]") {
    Listener listener(0.06);
    listener.play([](double t) { return change(t, 0.4, 0.016, 0.33); }, 10.0);
    check_unclipped(listener);
    check_settles(listener, 0.4, right_level(0.06, 0.33));
    CHECK(listener.click() < 0.01);
}

TEST_CASE("signal decoder level: a change to a program that starts quiet", "[rpc][plugin]") {
    Listener listener(0.06);
    listener.play([](double) { return 0.2; }, 5.0);
    listener.mixer.flush(true);
    listener.listen(0.5);
    listener.play([](double t) { return change(t, 0.4, 0.016, 0.33); }, 10.0);
    check_unclipped(listener);
    check_settles(listener, 0.4, right_level(0.06, 0.33));
    CHECK(listener.click() < 0.01);
}

// Half a minute is a quiet passage in music, or a pause with the room's noise.
TEST_CASE("signal decoder level: a loud start, a long quiet part and loud again",
          "[rpc][plugin]") {
    Listener listener(0.15);
    listener.play(
        [](double t) {
            return t < 20.0 ? change(t, 4.0, 0.33, 0.016) : change(t, 34.0, 0.016, 0.33);
        },
        44.0);
    check_unclipped(listener);
    check_settles(listener, 34.0, right_level(0.15, 0.33));
    CHECK(listener.click() < 0.01);
}

// Music and speech carry short peaks far above their mean. The station sent
// these below full scale, so if they are flattened it is this gain's doing.
TEST_CASE("signal decoder level: peaks sent near full scale are not clipped", "[rpc][plugin]") {
    Listener listener(0.3);
    listener.play(
        [](double t) {
            // 30 ms once a second, to a peak of 0.95.
            const double into = t - std::floor(t) - 0.5;
            const double loud = 0.95 / std::numbers::sqrt2;
            return into < 0.015 ? change(into, 0.0, 0.1, loud) : change(into, 0.02, loud, 0.1);
        },
        8.0);
    check_unclipped(listener);
}

// The cases below hold before the fix as well, and are here so that they still
// do after it.

// A quiet part is meant to be quiet. Brought up by little more than a decibel
// a second it is not heard as a move; faster, it is heard as breathing.
TEST_CASE("signal decoder level: a quiet part after a loud start does not jump up",
          "[rpc][plugin]") {
    for (const double loud : {0.4, 4.0}) {
        INFO("loud for " << loud << " s");
        Listener listener(0.06);
        listener.play([loud](double t) { return change(t, loud, 0.33, 0.03); }, loud + 6.0);
        double most = 0.0;
        for (double t = loud + 0.05; t + 1.1 <= listener.length(); t += 0.05) {
            most = std::max(most, db(listener.level(t + 1.0) / listener.level(t)));
        }
        CHECK(most < 1.5);
        check_unclipped(listener);
    }
}

TEST_CASE("signal decoder level: steady sound is at the right level and stays there",
          "[rpc][plugin]") {
    // At the receiver's level, and above it.
    for (const double sent : {0.06, 0.2}) {
        INFO("sent at " << sent);
        Listener listener(0.06);
        listener.play([sent](double) { return sent; }, 10.0);
        const double end = listener.length();
        CHECK(db(listener.loudest(0.1, end) / 0.06) < 1.0);
        CHECK(db(listener.quietest(0.1, end) / 0.06) > -1.0);
        check_unclipped(listener);
        CHECK(listener.click() < 0.01);
    }

    // Below it. Too quiet hurts nobody, so this may take its time, but not so
    // long that the listener has to turn it up.
    Listener listener(0.06);
    listener.play([](double) { return 0.03; }, 25.0);
    const double end = listener.length();
    CHECK(db(listener.loudest(0.1, end) / 0.06) < 1.0);
    CHECK(db(listener.quietest(20.0, end) / 0.06) > -2.0);
}

// Speech rises and falls a few times a second. A gain that follows it is
// pumping.
TEST_CASE("signal decoder level: the gain does not follow syllables", "[rpc][plugin]") {
    Listener listener(0.0632);
    listener.play(
        [](double t) {
            const double into = 2.0 * (t - std::floor(2.0 * t) / 2.0);
            return into < 0.25 ? change(into, 0.0, 0.04, 0.08) : change(into, 0.5, 0.08, 0.04);
        },
        20.0);
    double most = 0.0;
    double least = 1e9;
    for (double t = 10.0; t + 0.5 <= listener.length(); t += 0.5) {
        for (const double gain :
             {listener.level(t + 0.08) / 0.08, listener.level(t + 0.33) / 0.04}) {
            most = std::max(most, gain);
            least = std::min(least, gain);
        }
    }
    CHECK(db(most / least) < 1.0);
    CHECK(db(most) < 2.0);
    CHECK(db(least) > -2.0);
}

TEST_CASE("signal decoder level: no click where the gain changes", "[rpc][plugin]") {
    Listener listener(0.06);
    listener.play(
        [](double t) {
            return t < 4.0 ? change(t, 2.0, 0.06, 0.18) : change(t, 6.0, 0.18, 0.03);
        },
        12.0);
    CHECK(listener.click() < 0.01);
    check_unclipped(listener);
}
