// core/rpc/signal_audio.h: how a signal decoder plugin's audio joins the
// receiver's own.
//
// The receiver's audio here is one tone and the decoder's another, so a click
// is a sample-to-sample step larger than the two tones together can make, and
// which of the two is heard is a correlation away.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/rpc/signal_audio.h"

using revenant::rpc::SignalAudioMixer;
using revenant::rpc::SignalResampler;

namespace {

constexpr std::uint32_t kRate = 48'000;
constexpr std::uint32_t kPluginRate = 44'100;
constexpr std::size_t kChunk = 330;  // about what a 16384-sample block makes
constexpr double kDryHz = 400.0;
constexpr double kWetHz = 1000.0;

// Drives a mixer the way a receiver does, and keeps what came out.
class Bench {
public:
    explicit Bench(std::uint32_t channels = 2) : channels_(channels) {}

    SignalAudioMixer mixer{kPluginRate, 2, kRate};
    std::vector<float> heard;  // left channel
    double dry_level = 0.2;
    double wet_level = 0.2;
    double wet_hz = kWetHz;
    bool open = true;
    bool last_audible = false;

    void push(double seconds) {
        std::vector<float> pcm;
        const auto count = static_cast<std::size_t>(seconds * kPluginRate);
        for (std::size_t i = 0; i < count; ++i) {
            const auto x = static_cast<float>(
                wet_level * std::sin(2.0 * std::numbers::pi * wet_hz *
                                     static_cast<double>(wet_at_++) / kPluginRate));
            pcm.push_back(x);
            pcm.push_back(x);
        }
        mixer.push(pcm);
    }

    void listen(double seconds) {
        std::vector<float> dry(kChunk * channels_);
        std::vector<float> out;
        // Whole chunks, with what is left over carried to the next call.
        owed_ += seconds * kRate;
        for (; owed_ >= static_cast<double>(kChunk); owed_ -= static_cast<double>(kChunk)) {
            for (std::size_t i = 0; i < kChunk; ++i) {
                const auto x = static_cast<float>(
                    dry_level * std::sin(2.0 * std::numbers::pi * kDryHz *
                                         static_cast<double>(dry_at_++) / kRate));
                for (std::uint32_t c = 0; c < channels_; ++c) {
                    dry[i * channels_ + c] = x;
                }
            }
            last_audible = mixer.mix(dry, channels_, open, out);
            REQUIRE(out.size() == dry.size());
            for (std::size_t i = 0; i < kChunk; ++i) {
                heard.push_back(out[i * channels_]);
            }
        }
    }

    // Both at once, in bursts of a tenth of a second.
    void run(double seconds) {
        for (double done = 0.0; done < seconds; done += 0.1) {
            push(0.1);
            listen(0.1);
        }
    }

    // The amplitude of one tone in the last `seconds` heard.
    [[nodiscard]] double tone(double hz, double seconds = 0.1) const {
        const auto count = std::min(heard.size(), static_cast<std::size_t>(seconds * kRate));
        double re = 0.0;
        double im = 0.0;
        for (std::size_t i = heard.size() - count; i < heard.size(); ++i) {
            const double at = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / kRate;
            re += heard[i] * std::cos(at);
            im += heard[i] * std::sin(at);
        }
        return 2.0 * std::hypot(re, im) / static_cast<double>(count);
    }

    [[nodiscard]] double largest_step() const {
        double most = 0.0;
        for (std::size_t i = 1; i < heard.size(); ++i) {
            most = std::max(most, std::abs(static_cast<double>(heard[i]) - heard[i - 1]));
        }
        return most;
    }

    // What a sum of the two tones at `level` can move in one sample, and a
    // little for the fades.
    [[nodiscard]] double allowed_step(double level) const {
        return 1.1 * level * 2.0 * std::numbers::pi * (kDryHz + wet_hz) / kRate;
    }

private:
    std::uint32_t channels_;
    double owed_ = 0.0;
    std::size_t wet_at_ = 0;
    std::size_t dry_at_ = 0;
};

}  // namespace

TEST_CASE("a signal decoder plugin's audio is resampled at its pitch and level",
          "[rpc][plugin]") {
    SignalResampler resampler(kPluginRate, kRate);
    std::vector<float> out;
    std::vector<float> in;
    for (std::size_t i = 0; i < kPluginRate; ++i) {
        const auto x = static_cast<float>(
            0.5 * std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(i) / kPluginRate));
        in.push_back(x);
        in.push_back(-x);
    }
    // In pieces, so a seam between calls would show.
    for (std::size_t at = 0; at < in.size(); at += 1998) {
        resampler.process(std::span(in).subspan(at, std::min<std::size_t>(1998, in.size() - at)),
                          0.0, out);
    }
    const std::size_t frames = out.size() / 2;
    CHECK(frames > kRate - 100);
    CHECK(frames <= kRate);

    // Against the sine itself: anything else in there is the resampler's.
    double worst = 0.0;
    for (std::size_t i = 200; i < frames; ++i) {
        const double want =
            0.5 * std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(i) / kRate);
        worst = std::max(worst, std::abs(out[2 * i] - want));
        worst = std::max(worst, std::abs(out[2 * i + 1] + want));
    }
    CHECK(worst < 0.001);
}

TEST_CASE("a signal decoder plugin with no audio leaves the receiver's untouched",
          "[rpc][plugin]") {
    SignalAudioMixer mixer(kPluginRate, 2, kRate);
    const std::vector<float> dry{0.1F, -0.2F, 0.3F, 1.5F};
    std::vector<float> out;
    CHECK_FALSE(mixer.mix(dry, 2, true, out));
    CHECK(out == dry);
}

TEST_CASE("a signal decoder plugin's audio comes in and goes out without a click",
          "[rpc][plugin]") {
    for (const std::uint32_t channels : {1U, 2U}) {
        INFO(channels << " channels");
        Bench bench(channels);
        bench.listen(0.5);
        CHECK(bench.tone(kDryHz) > 0.19);

        bench.run(2.0);
        CHECK(bench.last_audible);
        CHECK(bench.tone(kWetHz) > 0.19);
        CHECK(bench.tone(kDryHz) < 0.002);

        // The lock goes.
        bench.mixer.flush(false);
        bench.listen(0.5);
        CHECK_FALSE(bench.last_audible);
        CHECK(bench.tone(kDryHz) > 0.19);
        CHECK(bench.tone(kWetHz) < 0.002);

        CHECK(bench.largest_step() < bench.allowed_step(0.2));
    }
}

TEST_CASE("a signal decoder plugin's audio is brought to the receiver's level", "[rpc][plugin]") {
    Bench bench;
    bench.wet_level = 0.5;
    bench.listen(1.0);
    bench.run(2.0);
    CHECK(std::abs(bench.tone(kWetHz) - 0.2) < 0.02);
    CHECK(bench.largest_step() < bench.allowed_step(0.22));

    // No more than 12 dB either way: a receiver that was nearly silent says
    // little about how loud the station should be.
    Bench quiet;
    quiet.wet_level = 0.5;
    quiet.dry_level = 0.005;
    quiet.listen(1.0);
    quiet.run(2.0);
    CHECK(std::abs(quiet.tone(kWetHz) - 0.125) < 0.02);
}

TEST_CASE("a signal decoder plugin that falls behind hands back to the receiver cleanly",
          "[rpc][plugin]") {
    Bench bench;
    bench.run(2.0);
    REQUIRE(bench.last_audible);

    // Nothing more arrives: what is held plays out, then the receiver is heard.
    bench.listen(2.0);
    CHECK_FALSE(bench.last_audible);
    CHECK(bench.tone(kDryHz) > 0.19);

    // And it comes back in when there is enough again.
    bench.run(3.0);
    CHECK(bench.last_audible);
    CHECK(bench.tone(kDryHz) < 0.002);
    CHECK(bench.largest_step() < bench.allowed_step(0.21));
}

TEST_CASE("a change of signal decoder plugin program is a pause and not the receiver",
          "[rpc][plugin]") {
    Bench bench;
    bench.run(2.0);
    REQUIRE(bench.last_audible);

    bench.mixer.flush(true);
    bench.listen(1.0);
    CHECK(bench.tone(kDryHz) < 0.002);
    CHECK(bench.tone(kWetHz) < 0.002);

    bench.wet_hz = 1500.0;
    bench.run(1.0);
    CHECK(bench.tone(1500.0) > 0.18);
    CHECK(bench.tone(kDryHz) < 0.002);
    CHECK(bench.largest_step() < bench.allowed_step(0.22));

    SECTION("a program that never plays gives the receiver back") {
        bench.mixer.flush(true);
        bench.listen(revenant::rpc::kSignalHoldSeconds + 0.5);
        CHECK(bench.tone(kDryHz) > 0.19);
    }
    SECTION("losing the lock gives it back at once") {
        bench.mixer.flush(true);
        bench.mixer.release_hold();
        bench.listen(0.3);
        CHECK(bench.tone(kDryHz) > 0.19);
    }
}

TEST_CASE("a closed signal decoder plugin fades out and takes nothing more", "[rpc][plugin]") {
    Bench bench;
    bench.run(2.0);
    REQUIRE(bench.last_audible);
    bench.mixer.close();
    bench.run(1.0);
    CHECK_FALSE(bench.mixer.audible());
    CHECK(bench.tone(kDryHz) > 0.19);
    CHECK(bench.largest_step() < bench.allowed_step(0.21));
}

TEST_CASE("a signal decoder plugin's audio is bounded when nobody takes it", "[rpc][plugin]") {
    Bench bench;
    for (int i = 0; i < 200; ++i) {
        bench.push(0.1);
    }
    CHECK(static_cast<double>(bench.mixer.held_frames()) <=
          (revenant::rpc::kSignalHeldSeconds + 0.1) * kRate);
}

TEST_CASE("a signal decoder plugin's clock may differ from the radio's", "[rpc][plugin]") {
    // 100 parts in a million fast, for ten minutes: 60 ms, a fifth of what is
    // held. Without the steering the depth would keep growing or run dry.
    for (const double drift : {1.0001, 0.9999}) {
        INFO("drift " << drift);
        Bench bench;
        bench.run(3.0);
        for (int minute = 0; minute < 10; ++minute) {
            for (int i = 0; i < 600; ++i) {
                bench.push(0.1 * drift);
                bench.listen(0.1);
                REQUIRE(bench.last_audible);
            }
            bench.heard.clear();
        }
        const double held = static_cast<double>(bench.mixer.held_frames()) / kRate;
        CHECK(held > 0.1);
        CHECK(held < 1.0);
    }
}
