// What a signal decoder plugin needs of the wideband tap beyond what
// test_wideband_tap.cpp covers: a rate that is not a whole number of hertz, a
// passband flat to 0.45 of it, and a retune under a running tap. No GPU and no
// engine.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "core/engine/wideband_tap.h"
#include "core/error.h"

using namespace revenant;
using engine::WidebandChunk;
using engine::WidebandTap;
using engine::WidebandTapConfig;

namespace {

constexpr dsp::SampleRate kSourceRate = 2'400'000;

struct Seen {
    dsp::SampleIndex start = 0;
    std::size_t first_sample = 0;
    dsp::SampleRate rate = 0;
    std::uint32_t decimation = 0;
    dsp::Hertz center = 0;
    bool retuned = false;
};

struct Collected {
    std::mutex lock;
    std::vector<std::complex<float>> samples;
    std::vector<Seen> chunks;
};

engine::WidebandSink collect_into(Collected& out) {
    return [&out](const WidebandChunk& chunk) -> Status {
        const std::scoped_lock held(out.lock);
        out.chunks.push_back(Seen{chunk.start, out.samples.size(), chunk.rate, chunk.decimation,
                                  chunk.center, chunk.retuned});
        for (std::size_t k = 0; k + 1 < chunk.iq.size(); k += 2) {
            out.samples.emplace_back(chunk.iq[k], chunk.iq[k + 1]);
        }
        return {};
    };
}

void push_tone(WidebandTap& tap, std::size_t count, double freq, std::size_t first,
               dsp::Hertz center) {
    std::vector<std::byte> bytes(count * 8);
    for (std::size_t n = 0; n < count; ++n) {
        const double phase = 2.0 * std::numbers::pi * freq * static_cast<double>(first + n) /
                             static_cast<double>(kSourceRate);
        const float pair[2] = {0.5F * static_cast<float>(std::cos(phase)),
                               0.5F * static_cast<float>(std::sin(phase))};
        std::memcpy(bytes.data() + n * 8, pair, 8);
    }
    source::SourceBlock block;
    block.format = source::SampleFormat::Cf32;
    block.sample_count = count;
    block.bytes = bytes;
    tap.push(block, center);
}

[[nodiscard]] bool wait_for(Collected& out, std::size_t frames) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            const std::scoped_lock held(out.lock);
            if (out.samples.size() >= frames) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

// Power at `freq` over [from, to), by direct correlation.
double power_at(const std::vector<std::complex<float>>& x, std::size_t from, std::size_t to,
                double freq, double rate) {
    std::complex<double> acc{};
    for (std::size_t n = from; n < to; ++n) {
        const double phase = -2.0 * std::numbers::pi * freq * static_cast<double>(n) / rate;
        acc += std::complex<double>(x[n]) * std::polar(1.0, phase);
    }
    return std::norm(acc / static_cast<double>(to - from));
}

// Everything a tone at `freq` produces at a decimation of seven.
void run_by_seven(Collected& out, double freq) {
    WidebandTapConfig config;
    config.decimation = 7;
    auto made =
        WidebandTap::create(config, kSourceRate, source::SampleFormat::Cf32, collect_into(out));
    REQUIRE(made.has_value());
    auto& tap = **made;
    REQUIRE(tap.decimation() == 7);
    REQUIRE(tap.output_rate() == 342'857);

    constexpr std::size_t kSamples = 140'000;
    push_tone(tap, kSamples, freq, 0, 100'000'000);
    REQUIRE(wait_for(out, kSamples / 7));
    REQUIRE(tap.stop().has_value());
    REQUIRE(out.samples.size() == kSamples / 7);
}

}  // namespace

TEST_CASE("wideband tap for a signal decoder plugin: a decimation gives a fractional rate",
          "[engine][wideband]") {
    constexpr double kExact = 2'400'000.0 / 7.0;
    Collected out;
    run_by_seven(out, 40'000.0);

    REQUIRE_FALSE(out.chunks.empty());
    for (const Seen& chunk : out.chunks) {
        REQUIRE(chunk.rate == 342'857);
        REQUIRE(chunk.decimation == 7);
        REQUIRE(chunk.center == 100'000'000);
        REQUIRE_FALSE(chunk.retuned);
    }
    REQUIRE(power_at(out.samples, 100, out.samples.size(), 40'000.0, kExact) ==
            Catch::Approx(0.25).epsilon(0.02));
}

TEST_CASE("wideband tap for a signal decoder plugin: the band to 0.45 of the rate is clean",
          "[engine][wideband]") {
    constexpr double kExact = 2'400'000.0 / 7.0;

    Collected inside;
    run_by_seven(inside, 0.445 * kExact);
    REQUIRE(power_at(inside.samples, 100, inside.samples.size(), 0.445 * kExact, kExact) ==
            Catch::Approx(0.25).epsilon(0.02));

    // 0.56 of the rate folds to -0.44, which is inside the band.
    Collected outside;
    run_by_seven(outside, 0.56 * kExact);
    const double folded =
        power_at(outside.samples, 100, outside.samples.size(), -0.44 * kExact, kExact);
    REQUIRE(10.0 * std::log10(folded / 0.25 + 1e-20) < -70.0);
}

TEST_CASE("wideband tap for a signal decoder plugin: a new offset is marked on one chunk",
          "[engine][wideband]") {
    Collected out;
    WidebandTapConfig config;
    config.decimation = 10;
    auto made =
        WidebandTap::create(config, kSourceRate, source::SampleFormat::Cf32, collect_into(out));
    REQUIRE(made.has_value());
    auto& tap = **made;

    constexpr std::size_t kHalf = 100'000;
    constexpr double kTone = 50'000.0;
    constexpr double kRate = 240'000.0;

    push_tone(tap, kHalf, kTone, 0, 100'000'000);
    REQUIRE(wait_for(out, kHalf / 10));

    tap.set_offset(50'000);
    push_tone(tap, kHalf, kTone, kHalf, 100'000'000);
    REQUIRE(wait_for(out, 2 * kHalf / 10));

    // The offset already in use is not a retune.
    tap.set_offset(50'000);
    push_tone(tap, kHalf, kTone, 2 * kHalf, 100'000'000);
    REQUIRE(wait_for(out, 3 * kHalf / 10));
    REQUIRE(tap.stop().has_value());
    REQUIRE(out.samples.size() == 3 * kHalf / 10);

    std::size_t marked = 0;
    dsp::SampleIndex expected = 0;
    for (std::size_t k = 0; k < out.chunks.size(); ++k) {
        const Seen& chunk = out.chunks[k];
        const bool after = chunk.first_sample >= kHalf / 10;
        REQUIRE(chunk.center == (after ? 100'050'000 : 100'000'000));
        if (chunk.retuned) {
            ++marked;
            REQUIRE(chunk.first_sample == kHalf / 10);
        }
        REQUIRE(chunk.start == expected);
        const std::size_t end =
            k + 1 < out.chunks.size() ? out.chunks[k + 1].first_sample : out.samples.size();
        expected += end - chunk.first_sample;
    }
    REQUIRE(marked == 1);

    constexpr std::size_t kSettle = 100;
    REQUIRE(power_at(out.samples, kSettle, kHalf / 10, kTone, kRate) ==
            Catch::Approx(0.25).epsilon(0.02));
    REQUIRE(power_at(out.samples, kHalf / 10 + kSettle, out.samples.size(), 0.0, kRate) ==
            Catch::Approx(0.25).epsilon(0.02));
}

TEST_CASE("wideband tap for a signal decoder plugin: a rate and a decimation together are refused",
          "[engine][wideband]") {
    Collected out;
    WidebandTapConfig config;
    config.output_rate = 240'000;
    config.decimation = 10;
    auto made =
        WidebandTap::create(config, kSourceRate, source::SampleFormat::Cf32, collect_into(out));
    REQUIRE_FALSE(made.has_value());
    REQUIRE(made.error().message.find("both") != std::string::npos);

    config.output_rate = 0;
    config.decimation = 2'400'001;
    REQUIRE_FALSE(
        WidebandTap::create(config, kSourceRate, source::SampleFormat::Cf32, collect_into(out))
            .has_value());
}
