// Every rate a source may have opens and replays with the block the engine
// picks itself. The replay's ring, and the live one when few seconds are asked
// for, has to hold what the impulse excision keeps in flight, and that depends
// on the rate: core/engine/graph.cpp, "The impulse excision".
//
// Synthetic scenes only. No radio is opened.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/engine/engine.h"
#include "core/source/hackrf_source.h"
#include "core/source/rtlsdr_source.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"

using namespace revenant;

namespace {

// The rates of both radios at their ends and between, and those of recordings.
const std::vector<dsp::SampleRate>& rates() {
    static const std::vector<dsp::SampleRate> all = {
        48'000,
        96'000,
        192'000,
        source::kRtlSdrLowRateMin,
        250'000,
        source::kRtlSdrLowRateMax,
        384'000,
        768'000,
        source::kRtlSdrHighRateMin,
        960'000,
        1'024'000,
        1'200'000,
        1'440'000,
        1'800'000,
        1'920'000,
        source::kHackrfMinRate,
        2'048'000,
        source::kRtlSdrDefaultRate,
        source::kRtlSdrReliableRateMax,
        2'880'000,
        source::kRtlSdrHighRateMax,
        4'000'000,
        8'000'000,
        10'000'000,
        12'500'000,
        16'000'000,
        source::kHackrfMaxRate,
    };
    return all;
}

// What revenant-engine passes when no option names anything else.
engine::EngineConfig engine_defaults() {
    engine::EngineConfig config;
    config.channels = 0;
    config.spectrum_transform = 2048;
    config.spectrum_rows_per_second = 30.0;
    config.passband_transform = 512;
    return config;
}

std::string scene(dsp::SampleRate rate, std::uint64_t samples) {
    return std::format("synthetic:wideband?rate={}&emitters=0&noise_dbfs=-60&seed=3&samples={}",
                       rate, samples);
}

// Opens a scene, lets the engine take all of it, and starts a replay of what
// the time shift kept. Empty when the replay started.
std::string replay_refusal(const engine::EngineConfig& config, dsp::SampleRate rate) {
    auto created = engine::Engine::create(config);
    if (!created) {
        return "engine: " + created.error().message;
    }
    auto& eng = **created;
    if (auto kept = eng.timeshift(engine::TimeShiftLimits{.seconds = 5.0}); !kept) {
        return "time shift: " + kept.error().message;
    }
    if (auto opened = eng.open_source(scene(rate, 400'000)); !opened) {
        return "open: " + opened.error().message;
    }
    if (auto ran = eng.run(); !ran) {
        return "run: " + ran.error().message;
    }
    auto held = eng.timeshift(std::nullopt);
    if (!held || !held->available) {
        return "the time shift kept nothing";
    }
    const engine::EngineInfo info = eng.info();
    auto started = eng.start_timeshift_replay(held->oldest_ns, 1.0);
    if (!started) {
        return std::format("{} frames of {} samples: {}", info.frames_in_flight,
                           info.block_samples, started.error().message);
    }
    static_cast<void>(eng.stop_timeshift_replay());
    return {};
}

void add(std::string& all, const std::string& what, const std::string& refusal) {
    if (!refusal.empty()) {
        all += std::format("\n{}: {}", what, refusal);
    }
}

}  // namespace

TEST_CASE("a replay starts at every supported rate with the default block",
          "[gpu][engine][timeshift][replay-rates]") {
    REVENANT_NEEDS_GPU();

    std::string refused;
    for (const dsp::SampleRate rate : rates()) {
        add(refused, std::format("{} S/s", rate), replay_refusal(engine_defaults(), rate));
    }
    INFO("refused:" << refused);
    CHECK(refused.empty());
}

TEST_CASE("a replay starts with every named block size",
          "[gpu][engine][timeshift][replay-rates]") {
    REVENANT_NEEDS_GPU();

    std::string refused;
    for (const dsp::SampleRate rate : {dsp::SampleRate{250'000}, dsp::SampleRate{960'000},
                                       dsp::SampleRate{2'400'000}, dsp::SampleRate{20'000'000}}) {
        for (const std::size_t block : {4'096U, 8'192U, 16'384U, 32'768U, 65'536U, 131'072U}) {
            engine::EngineConfig config = engine_defaults();
            config.block_samples = block;
            config.block_samples_named = true;
            add(refused, std::format("{} S/s, block {}", rate, block),
                replay_refusal(config, rate));
        }
    }
    INFO("refused:" << refused);
    CHECK(refused.empty());
}

TEST_CASE("a live source opens at every supported rate with a short ring",
          "[gpu][engine][replay-rates]") {
    REVENANT_NEEDS_GPU();

    std::string refused;
    for (const double seconds : {engine::EngineConfig{}.ring_seconds, 0.05}) {
        engine::EngineConfig config = engine_defaults();
        config.ring_seconds = seconds;
        for (const dsp::SampleRate rate : rates()) {
            auto created = engine::Engine::create(config);
            INFO(test::message_of(created));
            REQUIRE(created.has_value());
            const auto opened = (*created)->open_source(scene(rate, 400'000));
            add(refused, std::format("{} S/s, a ring of {} s", rate, seconds),
                test::message_of(opened));
        }
    }
    INFO("refused:" << refused);
    CHECK(refused.empty());
}

TEST_CASE("a replay at 960 kS/s plays with the default block",
          "[gpu][engine][timeshift][replay-rates]") {
    REVENANT_NEEDS_GPU();

    auto created = engine::Engine::create(engine_defaults());
    INFO(test::message_of(created));
    REQUIRE(created.has_value());
    auto& eng = **created;
    REQUIRE(eng.open_source(scene(960'000, 1'920'000)).has_value());

    std::atomic<std::size_t> rows{0};
    REQUIRE(eng.set_spectrum_sink([&](const engine::SpectrumFrame& frame) -> Status {
                   if (frame.timeshift_replay) {
                       rows.fetch_add(1, std::memory_order_relaxed);
                   }
                   return {};
               })
                .has_value());
    REQUIRE(eng.run().has_value());

    const auto held = eng.timeshift(std::nullopt);
    REQUIRE(held.has_value());
    REQUIRE(held->available);
    const auto started = eng.start_timeshift_replay(held->oldest_ns, 1.0);
    INFO(test::message_of(started));
    REQUIRE(started.has_value());
    for (int i = 0; i < 500 && rows.load() < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(rows.load() >= 20);
    REQUIRE(eng.stop_timeshift_replay().has_value());
}
