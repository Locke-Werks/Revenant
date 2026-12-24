// The span-wide comb cancellation through the engine, end to end: a capture
// carrying a drifting comb of interference lines over white noise goes in
// through the file source, and the test asserts that the stage locks to it
// and that the comb is gone from the spectrum the engine hands out.
//
// THE CAPTURE. 41 lines, k in [-20, 20], at c(t) + k * d(t) with the spacing
// starting at 15 kHz and drifting 0.5 Hz a second and the offset drifting
// 0.2 Hz a second, so line 20 moves 10 Hz a second and the lines move in the
// proportion core/dsp/comb_cancel.h relies on to confirm a comb. Each line
// stands about 20 dB over the floor in a spectrum bin. Seven seconds at
// 1.152 MS/s: one second of averaging before the first detection, then
// acquisition, then the last two seconds measured.
//
// THE MEASUREMENT. The same capture twice, with the stage off and on, and in
// each the mean over lines of a line's bin above the median of the frame,
// averaged over the last two seconds of spectrum frames. The assertion is
// that the stage takes most of that away. Loose, for the reason
// tests/decode/CMakeLists.txt gives: a figure asserted to a decimal fails the
// day somebody improves the stage.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <numbers>
#include <random>
#include <string>
#include <vector>

#include "core/dsp/comb_cancel.h"
#include "core/engine/engine.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"
#include "tests/support/temp_path.h"

using namespace revenant;

namespace {

constexpr dsp::SampleRate kRate = 1'152'000;
constexpr std::uint32_t kChannels = 16;
constexpr std::uint32_t kTransform = 256;
constexpr double kSeconds = 7.0;
constexpr double kMeasureFrom = 5.0;
constexpr std::uint64_t kSeed = 0x434F4D4243414E43ULL;

constexpr std::int32_t kLow = -20;
constexpr std::int32_t kHigh = 20;
constexpr double kOffsetHz = 1'234.0;
constexpr double kSpacingHz = 15'000.0;
constexpr double kOffsetDrift = 0.2;   // Hz/s
constexpr double kSpacingDrift = 0.5;  // Hz/s

constexpr double kNoiseRms = 0.01;     // per component
constexpr double kLineAmplitude = 0.004;

[[nodiscard]] double offset_at(double t) { return kOffsetHz + kOffsetDrift * t; }
[[nodiscard]] double spacing_at(double t) { return kSpacingHz + kSpacingDrift * t; }

// The phase of line k at time t, in cycles: the integral of its frequency.
[[nodiscard]] double cycles_at(std::int32_t k, double t) {
    return kOffsetHz * t + 0.5 * kOffsetDrift * t * t +
           static_cast<double>(k) * (kSpacingHz * t + 0.5 * kSpacingDrift * t * t);
}

[[nodiscard]] std::vector<dsp::Complex32> render_capture() {
    const auto count = static_cast<std::size_t>(kSeconds * static_cast<double>(kRate));
    std::vector<dsp::Complex32> out(count);
    std::mt19937_64 random(kSeed);
    std::normal_distribution<double> noise(0.0, kNoiseRms);
    for (auto& sample : out) {
        sample = dsp::Complex32(static_cast<float>(noise(random)),
                                static_cast<float>(noise(random)));
    }

    // Each line as a rotating phasor re-anchored to the exact phase every
    // 256 samples, so rounding never accumulates and the frequency follows
    // the drift in steps far finer than any bin.
    //
    // Each line starts at a random phase. Lines that all start in phase sum
    // to a train of narrow pulses, kLineAmplitude * 41 high every 67 us,
    // which the impulse excision upstream rightly takes for impulses and cuts
    // out, and what it cuts carries most of the low-index lines with it. A
    // comb measured here is one the excision leaves alone.
    constexpr std::size_t kStride = 256;
    const auto rate = static_cast<double>(kRate);
    std::uniform_real_distribution<double> start_phase(0.0, 1.0);
    for (std::int32_t k = kLow; k <= kHigh; ++k) {
        const double phase0 = start_phase(random);
        for (std::size_t base = 0; base < count; base += kStride) {
            const double t = static_cast<double>(base) / rate;
            const double cycles = cycles_at(k, t) + phase0;
            const double frequency = offset_at(t) + static_cast<double>(k) * spacing_at(t);
            std::complex<double> phasor =
                std::polar(kLineAmplitude,
                           2.0 * std::numbers::pi * (cycles - std::floor(cycles)));
            const std::complex<double> step =
                std::polar(1.0, 2.0 * std::numbers::pi * frequency / rate);
            const std::size_t end = std::min(count, base + kStride);
            for (std::size_t n = base; n < end; ++n) {
                out[n] += dsp::Complex32(static_cast<float>(phasor.real()),
                                         static_cast<float>(phasor.imag()));
                phasor *= step;
            }
        }
    }
    return out;
}

struct Run {
    engine::CombCancelStatus comb{};

    // Mean over lines and frames of a line's bin over the frame's median, dB.
    double line_height_db = 0.0;
    std::size_t frames_measured = 0;
};

[[nodiscard]] Run run_capture(const std::string& uri, bool comb_on) {
    engine::EngineConfig config;
    config.channels = kChannels;
    config.taps_per_branch = 17;
    config.ring_seconds = 0.5;
    config.block_samples = 32'768;
    config.spectrum_transform = kTransform;
    config.comb_cancel = comb_on;
    config.gpu_index = -1;

    auto created = engine::Engine::create(config);
    INFO(test::message_of(created));
    REQUIRE(created.has_value());
    auto& eng = **created;
    const auto opened = eng.open_source(uri);
    INFO(test::message_of(opened));
    REQUIRE(opened.has_value());

    std::mutex lock;
    Run out;
    double height_sum = 0.0;
    std::size_t height_count = 0;
    std::vector<float> sorted;
    const auto attached =
        eng.set_spectrum_sink([&](const engine::SpectrumFrame& frame) -> Status {
            const double t = static_cast<double>(frame.start) / static_cast<double>(kRate);
            if (t < kMeasureFrom) {
                return {};
            }
            const std::lock_guard<std::mutex> guard(lock);
            sorted.assign(frame.power_db.begin(), frame.power_db.end());
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            const double median = sorted[sorted.size() / 2];
            const double bin_width = frame.geometry.bin_width_hz();
            const double bin_zero = frame.geometry.bin_zero_hz();
            // The frame's own middle, which is where the comb was over it.
            const double mid = t + static_cast<double>(frame.count) /
                                       (2.0 * static_cast<double>(kRate));
            for (std::int32_t k = kLow; k <= kHigh; ++k) {
                const double f = offset_at(mid) + static_cast<double>(k) * spacing_at(mid);
                const auto bin = static_cast<std::ptrdiff_t>(std::lround((f - bin_zero) / bin_width));
                if (bin < 0 || bin >= static_cast<std::ptrdiff_t>(frame.power_db.size())) {
                    continue;
                }
                height_sum += frame.power_db[static_cast<std::size_t>(bin)] - median;
                ++height_count;
            }
            ++out.frames_measured;
            return {};
        });
    INFO(test::message_of(attached));
    REQUIRE(attached.has_value());

    const auto ran = eng.run();
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());

    out.comb = eng.graph_conditions().comb_cancel;
    out.line_height_db = height_count == 0 ? 0.0 : height_sum / static_cast<double>(height_count);
    return out;
}

[[nodiscard]] const char* lock_name(dsp::CombLock lock) {
    switch (lock) {
        case dsp::CombLock::kIdle: return "idle";
        case dsp::CombLock::kAcquiring: return "acquiring";
        case dsp::CombLock::kLocked: return "locked";
        case dsp::CombLock::kLost: return "lost";
        case dsp::CombLock::kRecovering: return "recovering";
    }
    return "unknown";
}

}  // namespace

TEST_CASE("the comb cancellation locks to a drifting comb and takes it out of the spectrum",
          "[gpu][engine][comb]") {
    REVENANT_NEEDS_GPU();
    INFO("running on " << test::shared_context_description());

    const std::vector<dsp::Complex32> capture = render_capture();
    const std::filesystem::path path = test::unique_temp_path("revenant_test_comb", ".cf32");
    {
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        REQUIRE(file != nullptr);
        const std::size_t wrote =
            std::fwrite(capture.data(), sizeof(dsp::Complex32), capture.size(), file);
        std::fclose(file);
        REQUIRE(wrote == capture.size());
    }
    struct Remove {
        std::filesystem::path path;
        ~Remove() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } remove{path};

    const std::string uri = "file:///" + path.generic_string() +
                            "?rate=" + std::to_string(kRate) + "&format=cf32&center=7100000";

    // The stage-on run plays at realtime. Detection runs on its own thread at
    // its own wall-clock speed, about once a second of source time, so an
    // unthrottled replay outruns it: windows are dropped while it is busy, a
    // run saw one to three detections in seven seconds instead of six, and
    // where the lock landed in source time, and so how much of the measured
    // window it covered, depended on the machine's load that moment. Paced,
    // every window is detected and the lock lands at the same source time
    // every run. The stage-off run has nothing on that thread and stays fast.
    const Run off = run_capture(uri, false);
    const Run on = run_capture(uri + "&pace=1", true);

    std::printf("comb off: line height %.1f dB over %zu frames\n", off.line_height_db,
                off.frames_measured);
    std::printf("comb on:  line height %.1f dB over %zu frames; %s, %u lines cancelled at "
                "%.1f dB, spacing %.3f Hz, offset %.3f Hz, drift %.3f Hz/s, found in %llu of "
                "%llu detections\n",
                on.line_height_db, on.frames_measured, lock_name(on.comb.status.lock),
                on.comb.status.lines_cancelled, static_cast<double>(on.comb.status.suppression_db),
                on.comb.status.comb.spacing_hz, on.comb.status.comb.offset_hz,
                static_cast<double>(on.comb.status.spacing_drift_hz_per_s),
                static_cast<unsigned long long>(on.comb.detections_found),
                static_cast<unsigned long long>(on.comb.detections));

    REQUIRE(off.frames_measured > 0);
    REQUIRE(on.frames_measured > 0);

    // The comb is there to be removed: well over the floor with the stage off.
    CHECK(off.line_height_db > 10.0);

    // The stage found it, locked, and holds most of its lines.
    CHECK_FALSE(off.comb.on);
    CHECK(on.comb.on);
    CHECK(on.comb.detections_found > 0);
    REQUIRE(on.comb.status.lock == dsp::CombLock::kLocked);
    CHECK(on.comb.status.lines_cancelled >= dsp::kCombMinLines);
    // Held whole or as its two halves (detect_combs), so the comb reported is
    // at the spacing or twice it.
    const double spacing = on.comb.status.comb.spacing_hz;
    CHECK((std::abs(spacing - spacing_at(kSeconds)) < 5.0 ||
           std::abs(spacing - 2.0 * spacing_at(kSeconds)) < 10.0));

    // And the spectrum shows it gone: most of the lines' height taken away.
    CHECK(on.line_height_db < off.line_height_db - 10.0);
    CHECK(on.line_height_db < 6.0);
}

// SPURS, end to end: one constant tone over the same noise, named a spur
// through Engine::set_spurs as the wideband detector would name it, and
// cancelled by a tracker of one line. Then the same with a receiver tuned to
// it, which the spur cancelling must leave alone.
namespace {

constexpr double kSpurSeconds = 5.0;
constexpr double kSpurMeasureFrom = 3.0;
constexpr double kSpurHz = 23'456.7;

[[nodiscard]] std::vector<dsp::Complex32> render_spur_capture() {
    const auto count = static_cast<std::size_t>(kSpurSeconds * static_cast<double>(kRate));
    std::vector<dsp::Complex32> out(count);
    std::mt19937_64 random(kSeed + 1);
    std::normal_distribution<double> noise(0.0, kNoiseRms);
    constexpr std::size_t kStride = 256;
    const auto rate = static_cast<double>(kRate);
    const std::complex<double> step = std::polar(1.0, 2.0 * std::numbers::pi * kSpurHz / rate);
    for (std::size_t base = 0; base < count; base += kStride) {
        const double cycles = kSpurHz * static_cast<double>(base) / rate;
        std::complex<double> phasor =
            std::polar(kLineAmplitude, 2.0 * std::numbers::pi * (cycles - std::floor(cycles)));
        for (std::size_t n = base; n < std::min(count, base + kStride); ++n) {
            out[n] = dsp::Complex32(static_cast<float>(noise(random) + phasor.real()),
                                    static_cast<float>(noise(random) + phasor.imag()));
            phasor *= step;
        }
    }
    return out;
}

struct SpurRun {
    engine::CombCancelStatus comb{};
    double height_db = 0.0;
    std::size_t frames_measured = 0;
};

// Where a receiver sits for a run: none; tuned on the spur; or tuned 5 kHz
// below it, 3 kHz wide by its bandwidth but with a passband stated from
// +4 kHz to +6 kHz, which covers the spur though half the bandwidth does not.
enum class Listener : std::uint8_t { kNone, kOnSpur, kPassband };

constexpr dsp::Hertz kSpurSourceCenter = 7'100'000;

[[nodiscard]] SpurRun run_spur_capture(const std::string& uri, bool spur_on, Listener receiver,
                                       dsp::Hertz stamp = kSpurSourceCenter) {
    engine::EngineConfig config;
    config.channels = kChannels;
    config.taps_per_branch = 17;
    config.ring_seconds = 0.5;
    config.block_samples = 32'768;
    config.spectrum_transform = kTransform;
    config.comb_cancel = true;
    config.spur_cancel = spur_on;
    config.gpu_index = -1;

    auto created = engine::Engine::create(config);
    INFO(test::message_of(created));
    REQUIRE(created.has_value());
    auto& eng = **created;
    const auto opened = eng.open_source(uri);
    INFO(test::message_of(opened));
    REQUIRE(opened.has_value());
    const auto spur_at = static_cast<dsp::Hertz>(std::llround(kSpurHz));
    if (receiver != Listener::kNone) {
        engine::VrxParams params;
        params.center = spur_at;
        if (receiver == Listener::kPassband) {
            params.demod = engine::Demod::Usb;
            params.center = spur_at - 5'000;
            params.bandwidth = 3'000;
            params.passband_low = 4'000;
            params.passband_high = 6'000;
        }
        const auto added = eng.add_vrx(params);
        INFO(test::message_of(added));
        REQUIRE(added.has_value());
    }
    const dsp::Hertz spurs[] = {spur_at};
    const auto named = eng.set_spurs(spurs, {}, stamp);
    // A list stamped with another centre is refused.
    REQUIRE(named.has_value() == (stamp == kSpurSourceCenter));

    std::mutex lock;
    SpurRun out;
    double height_sum = 0.0;
    std::vector<float> sorted;
    const auto attached =
        eng.set_spectrum_sink([&](const engine::SpectrumFrame& frame) -> Status {
            const double t = static_cast<double>(frame.start) / static_cast<double>(kRate);
            if (t < kSpurMeasureFrom) {
                return {};
            }
            const std::lock_guard<std::mutex> guard(lock);
            sorted.assign(frame.power_db.begin(), frame.power_db.end());
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            const double median = sorted[sorted.size() / 2];
            const auto bin = static_cast<std::ptrdiff_t>(std::lround(
                (kSpurHz - frame.geometry.bin_zero_hz()) / frame.geometry.bin_width_hz()));
            if (bin >= 0 && bin < static_cast<std::ptrdiff_t>(frame.power_db.size())) {
                height_sum += frame.power_db[static_cast<std::size_t>(bin)] - median;
                ++out.frames_measured;
            }
            return {};
        });
    INFO(test::message_of(attached));
    REQUIRE(attached.has_value());

    const auto ran = eng.run();
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());

    out.comb = eng.graph_conditions().comb_cancel;
    out.height_db = out.frames_measured == 0 ? 0.0
                                             : height_sum / static_cast<double>(out.frames_measured);
    return out;
}

}  // namespace

TEST_CASE("a spur named to the engine is cancelled, and not under a receiver",
          "[gpu][engine][comb][spur]") {
    REVENANT_NEEDS_GPU();
    INFO("running on " << test::shared_context_description());

    const std::vector<dsp::Complex32> capture = render_spur_capture();
    const std::filesystem::path path = test::unique_temp_path("revenant_test_spur", ".cf32");
    {
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        REQUIRE(file != nullptr);
        const std::size_t wrote =
            std::fwrite(capture.data(), sizeof(dsp::Complex32), capture.size(), file);
        std::fclose(file);
        REQUIRE(wrote == capture.size());
    }
    struct Remove {
        std::filesystem::path path;
        ~Remove() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } remove{path};
    const std::string uri = "file:///" + path.generic_string() +
                            "?rate=" + std::to_string(kRate) + "&format=cf32&center=7100000";

    const SpurRun off = run_spur_capture(uri, false, Listener::kNone);
    const SpurRun on = run_spur_capture(uri, true, Listener::kNone);
    const SpurRun listened = run_spur_capture(uri, true, Listener::kOnSpur);
    const SpurRun passband = run_spur_capture(uri, true, Listener::kPassband);
    const SpurRun stale = run_spur_capture(uri, true, Listener::kNone, kSpurSourceCenter - 50'000);
    std::printf("spur off: %.1f dB; on: %.1f dB, %u cancelled; under a receiver: %.1f dB, %u "
                "cancelled; in an offset passband: %.1f dB, %u cancelled; stale centre: %.1f "
                "dB, %u cancelled\n",
                off.height_db, on.height_db, on.comb.spurs_cancelled, listened.height_db,
                listened.comb.spurs_cancelled, passband.height_db, passband.comb.spurs_cancelled,
                stale.height_db, stale.comb.spurs_cancelled);

    REQUIRE(off.frames_measured > 0);
    REQUIRE(on.frames_measured > 0);
    REQUIRE(listened.frames_measured > 0);
    // The receiver's stated passband is what is protected, not half its
    // bandwidth about its centre.
    CHECK(passband.comb.spurs_cancelled == 0);
    CHECK(passband.height_db > off.height_db - 1.0);
    // A list measured against the centre before a retune cancels nothing.
    CHECK(stale.comb.spurs_cancelled == 0);
    CHECK(stale.height_db > off.height_db - 1.0);
    CHECK(off.height_db > 15.0);
    CHECK_FALSE(off.comb.spurs_on);
    CHECK(on.comb.spurs_on);
    CHECK(on.comb.spurs_cancelled == 1);
    CHECK(on.height_db < off.height_db - 15.0);
    // The comb's own status does not report a spur as a comb.
    CHECK(on.comb.status.lock == dsp::CombLock::kIdle);
    CHECK(listened.comb.spurs_cancelled == 0);
    CHECK(listened.height_db > off.height_db - 1.0);
}

TEST_CASE("a supply's comb is cancelled with eight frames in flight and a crystal correction set",
          "[gpu][engine][comb]") {
    REVENANT_NEEDS_GPU();
    INFO("running on " << test::shared_context_description());

    // A supply switched by the mains 120 times a second, on multiples of its
    // frequency counted from 0 Hz as the device sees it. 40 ppm is 568 Hz at
    // this centre: were the stage handed the corrected centre the lines would
    // stand that far off their multiples, and it takes none past 150 Hz.
    constexpr double kCenter = 14'200'000.0;
    constexpr double kSupply = 15'789.4485;
    constexpr std::int64_t kPpb = 40'000;
    const auto rate = static_cast<double>(kRate);
    const auto count = static_cast<std::size_t>(kSeconds * rate);
    std::vector<dsp::Complex32> capture(count);
    std::mt19937_64 random(kSeed);
    std::normal_distribution<double> noise(0.0, kNoiseRms);
    for (auto& sample : capture) {
        sample = dsp::Complex32(static_cast<float>(noise(random)),
                                static_cast<float>(noise(random)));
    }
    std::vector<double> lines;
    for (auto k = static_cast<std::int64_t>(std::ceil((kCenter - 0.48 * rate) / kSupply));
         static_cast<double>(k) * kSupply < kCenter + 0.48 * rate; ++k) {
        lines.push_back(static_cast<double>(k) * kSupply - kCenter);
    }
    for (std::size_t line = 0; line < lines.size(); ++line) {
        const auto n = static_cast<double>(line);
        const double phase = 0.13 * n + 0.004 * n * n;
        const std::complex<double> step =
            std::polar(1.0, 2.0 * std::numbers::pi * lines[line] / rate);
        for (std::size_t base = 0; base < count; base += 256) {
            const double t = static_cast<double>(base) / rate;
            const double into = std::fmod(t, 1.0 / 120.0);
            const double gate =
                0.2 + 0.8 * std::clamp((0.9e-3 - std::abs(into - 2e-3)) / 0.3e-3, 0.0, 1.0);
            const double cycles = lines[line] * t + phase;
            std::complex<double> phasor = std::polar(
                0.01 * gate, 2.0 * std::numbers::pi * (cycles - std::floor(cycles)));
            for (std::size_t i = base; i < std::min(count, base + 256); ++i) {
                capture[i] += dsp::Complex32(phasor);
                phasor *= step;
            }
        }
    }

    const std::filesystem::path path = test::unique_temp_path("revenant_test_comb_ppm", ".cf32");
    struct Remove {
        std::filesystem::path path;
        ~Remove() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    } remove{path};
    {
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        REQUIRE(file != nullptr);
        const std::size_t wrote =
            std::fwrite(capture.data(), sizeof(dsp::Complex32), capture.size(), file);
        std::fclose(file);
        REQUIRE(wrote == capture.size());
    }

    engine::EngineConfig config;
    config.channels = kChannels;
    config.taps_per_branch = 17;
    config.ring_seconds = 0.5;
    config.spectrum_transform = kTransform;
    // Blocks small enough for the engine to keep eight in flight, and no
    // multiple of the mains period, or every row would see the same moment of it.
    config.spectrum_rows_per_second = 110.0;
    config.gpu_index = -1;
    auto created = engine::Engine::create(config);
    INFO(test::message_of(created));
    REQUIRE(created.has_value());
    auto& eng = **created;
    const auto opened = eng.open_source("file:///" + path.generic_string() +
                                        "?rate=" + std::to_string(kRate) +
                                        "&format=cf32&center=14200000&pace=1");
    INFO(test::message_of(opened));
    REQUIRE(opened.has_value());
    REQUIRE(eng.info().frames_in_flight == 8);
    const auto set = eng.set_calibration({.correction_ppb = kPpb});
    INFO(test::message_of(set));
    REQUIRE(set.has_value());
    REQUIRE(std::abs(static_cast<double>(eng.info().source_center) - kCenter) > 500.0);

    // Power in the lines' bins and in the whole frame's middle, over the last
    // two seconds.
    std::mutex lock;
    std::vector<double> power;
    double bin_width = 0.0;
    double bin_zero = 0.0;
    const auto attached = eng.set_spectrum_sink([&](const engine::SpectrumFrame& frame) -> Status {
        if (static_cast<double>(frame.start) / rate < kMeasureFrom) {
            return {};
        }
        const std::lock_guard<std::mutex> guard(lock);
        power.resize(frame.power_db.size());
        for (std::size_t i = 0; i < power.size(); ++i) {
            power[i] += std::pow(10.0, 0.1 * static_cast<double>(frame.power_db[i]));
        }
        bin_width = frame.geometry.bin_width_hz();
        bin_zero = frame.geometry.bin_zero_hz();
        return {};
    });
    REQUIRE(attached.has_value());
    const auto ran = eng.run();
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());

    const engine::CombCancelStatus comb = eng.graph_conditions().comb_cancel;
    INFO(std::format("{}, {} of {} lines at {:.1f} dB", lock_name(comb.status.lock),
                     comb.status.lines_cancelled, lines.size(), comb.status.suppression_db));
    REQUIRE(comb.status.lock == dsp::CombLock::kLocked);
    CHECK(comb.status.lines_cancelled + 4U >= lines.size());
    REQUIRE(!power.empty());
    std::vector<double> sorted = power;
    std::ranges::nth_element(sorted, sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2));
    const double floor = sorted[sorted.size() / 2];
    // Two seconds of rows scatter by a third of a decibel a line, so one line is
    // held to two and their mean to one, as the bands' scenes are.
    double sum = 0.0;
    std::size_t seen = 0;
    for (const double hz : lines) {
        const auto bin = static_cast<std::size_t>(std::lround((hz - bin_zero) / bin_width));
        if (bin >= power.size() || std::abs(hz) < 2'000.0) {
            continue;
        }
        INFO("the line at " << hz << " Hz");
        CHECK(10.0 * std::log10(power[bin] / floor) < 2.0);
        sum += power[bin] / floor;
        ++seen;
    }
    REQUIRE(seen > 60);
    CHECK(10.0 * std::log10(sum / static_cast<double>(seen)) < 1.0);
}
