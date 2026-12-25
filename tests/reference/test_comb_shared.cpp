// The comb canceller of core/dsp/comb_shared.h: its four kernels against their
// twins, bit for bit, and what the canceller does with a comb, with grids that
// are not one, and with a stream that changes under it.
//
// The behaviour cases run the canceller over the twins on the CPU, on a span
// narrow enough to be quick. The conformance case is what lets them stand for
// the device. The comb as measured on the air, at the full rate and through the
// engine, is tests/engine/test_engine_comb_bands.cpp.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <numbers>
#include <optional>
#include <random>
#include <span>
#include <vector>

#include "core/dsp/comb_cancel.h"
#include "core/dsp/comb_shared.h"
#include "core/dsp/types.h"
#include "core/gpu/kernel.h"
#include "core/gpu/shaders.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"

using namespace revenant;

namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi;

template <class T>
std::span<std::byte> bytes_of(std::vector<T>& values) {
    return std::as_writable_bytes(std::span<T>(values));
}

template <class T>
std::span<const std::byte> const_bytes_of(const std::vector<T>& values) {
    return std::as_bytes(std::span<const T>(values));
}

std::vector<dsp::Complex32> noise(std::size_t length, std::uint64_t seed, float sigma) {
    std::mt19937_64 engine(seed);
    std::normal_distribution<float> gauss(0.0F, sigma);
    std::vector<dsp::Complex32> out(length);
    for (auto& s : out) {
        s = dsp::Complex32{gauss(engine), gauss(engine)};
    }
    return out;
}

void run_on_gpu(std::span<const std::uint32_t> spirv, const dsp::CombGridParams& params,
                std::vector<std::span<const std::byte>> inputs,
                std::vector<std::span<std::byte>> outputs, std::uint32_t invocations,
                std::uint32_t local) {
    gpu::KernelInvocation invocation;
    invocation.spirv = spirv;
    invocation.inputs = std::move(inputs);
    invocation.outputs = std::move(outputs);
    invocation.push_constants = std::as_bytes(std::span<const dsp::CombGridParams>(&params, 1));
    invocation.invocations = invocations;
    invocation.local_size_x = local;
    const auto ran = gpu::run_kernel(test::shared_context(), invocation);
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());
}

// ---------------------------------------------------------------------------
// A narrow span, and the stage run over it with the twins
// ---------------------------------------------------------------------------

constexpr dsp::SampleRate kRate = 400'000;
constexpr double kFs = 400'000.0;
constexpr double kSpacing = 15'789.4485;
constexpr std::uint32_t kBlock = 16'384;

using Samples = std::vector<dsp::Complex32>;

struct Scene {
    double center_hz = 7'150'000.0;
    double shift_hz = 0.0;       // the whole comb off its multiples
    double spacing_hz = kSpacing;
    double repeat_hz = 120.0;    // bursts a second; zero is steady
    double drift_hz_per_s = 0.0; // of the spacing
    bool random_phases = false;
    float level = 0.02F;         // a line's amplitude in the burst
    double seconds = 6.0;
};

[[nodiscard]] std::int64_t first_line(const Scene& s) {
    return static_cast<std::int64_t>(
        std::ceil((s.center_hz - 0.5 * kFs - s.shift_hz) / s.spacing_hz));
}
[[nodiscard]] double offset_of(const Scene& s, std::int64_t k) {
    return static_cast<double>(k) * s.spacing_hz + s.shift_hz - s.center_hz;
}

// Noise at 0.01 rms a part: 1e-4 in each, 5e-10 a hertz over the span.
Samples noise_of(const Scene& s) {
    return noise(static_cast<std::size_t>(s.seconds * kFs), 77U, 0.01F);
}

void add_comb(Samples& x, const Scene& s) {
    std::mt19937_64 engine(5U);
    std::uniform_real_distribution<double> any(0.0, 1.0);
    std::uint32_t n = 0;
    for (std::int64_t k = first_line(s); offset_of(s, k) < 0.5 * kFs; ++k, ++n) {
        const double hz = offset_of(s, k);
        const double order = 0.13 * n + 0.004 * n * n;
        const double phase = s.random_phases ? any(engine) : order;
        const double level = s.level * (0.7 + 0.3 * std::cos(0.4 * n));
        for (std::size_t i = 0; i < x.size(); ++i) {
            const double t = static_cast<double>(i) / kFs;
            double gate = 1.0;
            if (s.repeat_hz > 0.0) {
                const double at = t * s.repeat_hz;
                const double into = (at - std::floor(at)) / s.repeat_hz;
                // A 1.8 ms burst with 0.3 ms edges over a base 14 dB down.
                gate = 0.2 + 0.8 * std::clamp((0.9e-3 - std::abs(into - 2e-3)) / 0.3e-3, 0.0, 1.0);
            }
            const double cycles =
                hz * t + phase +
                0.5 * static_cast<double>(n) * s.drift_hz_per_s * t * t;
            x[i] += dsp::Complex32(std::polar(level * gate, kTwoPi * (cycles - std::floor(cycles))));
        }
    }
}

dsp::CombEstimate estimate_of(const Scene& s) {
    dsp::CombEstimate out;
    const std::int64_t first = first_line(s);
    out.offset_hz = offset_of(s, first) + 0.4;  // as a detector would have it
    out.spacing_hz = s.spacing_hz + 0.03;
    out.k_lo = 0;
    out.k_hi = static_cast<std::int32_t>(
        std::floor((0.5 * kFs - offset_of(s, first)) / s.spacing_hz));
    return out;
}

struct Outcome {
    Samples cleaned;
    std::vector<dsp::CombLock> locks;  // a block
    dsp::CombStatus status;
    dsp::CombIdentity identity;
    std::uint64_t last_subtracted = 0;
};

// Runs the canceller block by block over the twins, its answers `behind` blocks
// late. `before_block` may reset the stage.
Outcome run_stage(const Samples& x, const std::vector<dsp::CombEstimate>& found,
                  std::optional<double> center_hz,
                  const std::function<void(dsp::CombCanceller&, std::uint32_t)>& before_block = {},
                  std::size_t behind = 1) {
    dsp::CombCanceller stage(kRate);
    stage.reset(center_hz);
    const std::uint32_t most = dsp::CombCanceller::most_frames(kRate, kBlock);
    stage.set_most_frames(most);
    const auto table = dsp::comb_table();
    const std::uint32_t frame_mask = std::bit_ceil(most + 2 * dsp::kCombFrameSpan) - 1U;

    Samples ring(std::bit_ceil(x.size()));
    std::ranges::copy(x, ring.begin());
    std::map<std::uint64_t, Samples> predicted;
    std::map<std::uint32_t, dsp::CombFilter> filters;
    std::deque<std::vector<dsp::CombGridObservation>> late;
    Outcome out;
    dsp::SampleIndex done = 0;
    for (std::uint32_t b = 0; (b + 1ULL) * kBlock <= x.size(); ++b) {
        while (late.size() >= behind) {
            for (auto& observation : late.front()) {
                stage.observe(std::move(observation));
            }
            late.pop_front();
        }
        stage.work();
        if (before_block) {
            before_block(stage, b);
        }
        if (b == 4) {
            stage.detected(found, b * static_cast<std::uint64_t>(kBlock));
        }
        dsp::CombStagePlan plan = stage.plan(done, (b + 1ULL) * kBlock);
        late.emplace_back();
        for (dsp::CombGridPlan& grid : plan.grids) {
            auto& filter = filters[grid.hop];
            if (filter.hop == 0) {
                filter = dsp::design_comb_filter(grid.hop);
            }
            dsp::CombGridParams params;
            params.ring_mask = static_cast<std::uint32_t>(ring.size() - 1);
            params.first = static_cast<std::uint32_t>(grid.first_frame * grid.hop);
            params.frames = grid.frames;
            params.lines = static_cast<std::uint32_t>(grid.tones.size());
            params.hop_log2 = static_cast<std::uint32_t>(std::countr_zero(grid.hop));
            params.waveforms = grid.weights ? grid.weights->waveforms : 0U;
            params.frame_mask = frame_mask;
            params.frame_first = static_cast<std::uint32_t>(grid.first_frame & frame_mask);
            params.history = grid.history;
            dsp::CombGridObservation seen;
            seen.channels.resize(static_cast<std::size_t>(params.lines) * params.frames);
            REQUIRE(dsp::reference_comb_channels(params, ring, grid.tones, table, filter.analysis,
                                                 seen.channels)
                        .has_value());
            if (grid.weights) {
                Samples shared(static_cast<std::size_t>(params.waveforms) * params.frames);
                Samples& held = predicted[grid.id];
                held.resize(params.lines * (static_cast<std::size_t>(frame_mask) + 1));
                seen.powers.resize(params.lines);
                REQUIRE(dsp::reference_comb_waveforms(params, seen.channels, grid.weights->values,
                                                      shared)
                            .has_value());
                REQUIRE(dsp::reference_comb_predict(params, seen.channels, grid.weights->values,
                                                    shared, held, seen.powers)
                            .has_value());
                REQUIRE(dsp::reference_comb_resynth(params, ring, grid.tones, table,
                                                    filter.synthesis, held, ring)
                            .has_value());
                out.last_subtracted = (grid.first_frame + grid.frames) * grid.hop;
            }
            seen.plan = std::move(grid);
            late.back().push_back(std::move(seen));
        }
        done = plan.cleaned_end;
        CHECK(done <= (b + 1ULL) * kBlock);
        out.locks.push_back(stage.status().lock);
    }
    out.status = stage.status();
    out.identity = stage.last_identity();
    ring.resize(done);
    out.cleaned = std::move(ring);
    return out;
}

// Mean power within 1.5 kHz of an offset, over [from, to) seconds: 4096-point
// Hann frames, only the bins asked for.
double band_power(const Samples& x, double hz, double from, double to, double half_hz = 1500.0) {
    constexpr std::size_t kPoints = 4096;
    const double bin = kFs / kPoints;
    const auto reach = static_cast<int>(half_hz / bin);
    const auto middle = static_cast<int>(std::lround(hz / bin));
    const auto end = std::min(x.size(), static_cast<std::size_t>(to * kFs));
    // Written out in real numbers: the debug library's complex ones cost ten times
    // as much, and this is most of what some cases below do.
    static const std::vector<double> window = [] {
        std::vector<double> w(kPoints);
        for (std::size_t i = 0; i < kPoints; ++i) {
            w[i] = 0.5 - 0.5 * std::cos(kTwoPi * (static_cast<double>(i) + 0.5) / kPoints);
        }
        return w;
    }();
    double power = 0.0;
    std::size_t frames = 0;
    for (auto at = static_cast<std::size_t>(from * kFs); at + kPoints <= end; at += kPoints) {
        const auto* const in = reinterpret_cast<const float*>(x.data() + at);
        const double* const w = window.data();
        for (int b = middle - reach; b <= middle + reach; ++b) {
            const double step_re = std::cos(kTwoPi * b / kPoints);
            const double step_im = -std::sin(kTwoPi * b / kPoints);
            double turn_re = 1.0;
            double turn_im = 0.0;
            double sum_re = 0.0;
            double sum_im = 0.0;
            for (std::size_t i = 0; i < kPoints; ++i) {
                const double re = w[i] * in[2 * i];
                const double im = w[i] * in[2 * i + 1];
                sum_re += re * turn_re - im * turn_im;
                sum_im += re * turn_im + im * turn_re;
                const double next = turn_re * step_re - turn_im * step_im;
                turn_im = turn_re * step_im + turn_im * step_re;
                turn_re = next;
            }
            power += sum_re * sum_re + sum_im * sum_im;
        }
        ++frames;
    }
    return power / static_cast<double>(std::max<std::size_t>(frames, 1));
}

double db(double ratio) { return 10.0 * std::log10(ratio); }

// The most any line of the scene came out above what went in, dB, over windows
// of a tenth of a second.
double most_added_db(const Samples& in, const Samples& out, const Scene& s, double from,
                     double to) {
    double most = -100.0;
    for (std::int64_t k = first_line(s) + 1; offset_of(s, k + 1) < 0.5 * kFs; k += 5) {
        for (double t = from; t + 0.1 <= to; t += 0.1) {
            most = std::max(most, db(band_power(out, offset_of(s, k), t, t + 0.1) /
                                     band_power(in, offset_of(s, k), t, t + 0.1)));
        }
    }
    return most;
}

bool untouched(const Outcome& got, const Samples& in) {
    for (std::size_t i = 0; i < got.cleaned.size(); ++i) {
        if (std::bit_cast<std::uint64_t>(got.cleaned[i]) != std::bit_cast<std::uint64_t>(in[i])) {
            return false;
        }
    }
    return !got.cleaned.empty();
}

bool ever_locked(const Outcome& got) {
    return std::ranges::find(got.locks, dsp::CombLock::kLocked) != got.locks.end();
}

}  // namespace

TEST_CASE("the shared comb kernels match their twins bit for bit through a wrap",
          "[gpu][reference][comb]") {
    REVENANT_NEEDS_GPU();
    INFO("running on " << test::shared_context_description());
    constexpr std::uint64_t kSeed = 0x434F4D4253ULL;
    constexpr std::uint32_t kRing = 1U << 15;

    const auto table = dsp::comb_table();
    const auto ring = noise(kRing, kSeed, 0.05F);
    const auto filter = dsp::design_comb_filter(64);

    for (const std::uint32_t lines : {1U, 37U, dsp::kCombGridLines}) {
        for (const std::uint32_t history : {0U, 5U, dsp::kCombFrameSpan}) {
            dsp::CombGridParams params;
            params.ring_mask = kRing - 1U;
            params.first = kRing - 1000U;
            params.frames = 41;
            params.lines = lines;
            params.hop_log2 = 6;
            params.waveforms = lines == 1U ? 1U : dsp::kCombWaveforms;
            params.frame_mask = 63;
            params.frame_first = 50;
            params.history = history;

            std::mt19937_64 engine(kSeed + lines);
            std::vector<dsp::CombTone> tones(lines);
            for (auto& tone : tones) {
                tone.phase0 = static_cast<std::uint32_t>(engine());
                tone.step = static_cast<std::uint32_t>(engine());
            }
            // Weights small enough that some lines pass the check and some fail.
            const auto weights =
                noise((2UL * params.waveforms + 1UL) * lines, kSeed + 3U, 0.12F);
            const auto stale = noise(64UL * lines, kSeed + 4U, 0.01F);

            std::vector<dsp::Complex32> channels(static_cast<std::size_t>(lines) * params.frames);
            std::vector<dsp::Complex32> shared(
                static_cast<std::size_t>(params.waveforms) * params.frames);
            std::vector<dsp::Complex32> predicted = stale;
            std::vector<dsp::Complex32> powers(lines);
            std::vector<dsp::Complex32> cleaned(kRing);
            REQUIRE(dsp::reference_comb_channels(params, ring, tones, table, filter.analysis,
                                                 channels)
                        .has_value());
            REQUIRE(dsp::reference_comb_waveforms(params, channels, weights, shared).has_value());
            REQUIRE(dsp::reference_comb_predict(params, channels, weights, shared, predicted,
                                                powers)
                        .has_value());
            REQUIRE(dsp::reference_comb_resynth(params, ring, tones, table, filter.synthesis,
                                                predicted, cleaned)
                        .has_value());

            for (const std::uint32_t local : {1U, 64U}) {
                INFO("lines " << lines << ", history " << history << ", local_size_x " << local);
                const auto same = [&](const char* what, const std::vector<dsp::Complex32>& got,
                                      const std::vector<dsp::Complex32>& want) {
                    const auto d = test::diff(got, want, kSeed);
                    INFO(what << "\n" << d.report);
                    CHECK(d.identical);
                };
                std::vector<dsp::Complex32> got_channels(channels.size());
                run_on_gpu(gpu::shaders::comb_channels(), params,
                           {const_bytes_of(ring), const_bytes_of(tones), const_bytes_of(table),
                            const_bytes_of(filter.analysis)},
                           {bytes_of(got_channels)}, lines * params.frames, local);
                same("channels", got_channels, channels);

                std::vector<dsp::Complex32> got_shared(shared.size());
                run_on_gpu(gpu::shaders::comb_waveforms(), params,
                           {const_bytes_of(channels), const_bytes_of(weights)},
                           {bytes_of(got_shared)}, params.waveforms * params.frames, local);
                same("waveforms", got_shared, shared);

                // Only the slots the dispatch writes: the rest of the buffer
                // is not the kernel's to fill.
                std::vector<dsp::Complex32> got_predicted(predicted.size());
                std::vector<dsp::Complex32> got_powers(lines);
                run_on_gpu(gpu::shaders::comb_predict(), params,
                           {const_bytes_of(channels), const_bytes_of(weights),
                            const_bytes_of(shared)},
                           {bytes_of(got_predicted), bytes_of(got_powers)}, lines, local);
                same("powers", got_powers, powers);
                std::vector<dsp::Complex32> wrote;
                std::vector<dsp::Complex32> should;
                for (std::uint32_t n = 0; n < lines; ++n) {
                    for (std::uint32_t j = 0; j < params.frames; ++j) {
                        const std::size_t slot = n * 64UL + ((params.frame_first + j) & 63U);
                        wrote.push_back(got_predicted[slot]);
                        should.push_back(predicted[slot]);
                    }
                }
                same("predicted", wrote, should);

                std::vector<dsp::Complex32> got_cleaned(kRing);
                run_on_gpu(gpu::shaders::comb_resynth(), params,
                           {const_bytes_of(ring), const_bytes_of(tones), const_bytes_of(table),
                            const_bytes_of(filter.synthesis), const_bytes_of(predicted)},
                           {bytes_of(got_cleaned)}, params.frames << params.hop_log2, local);
                same("cleaned", got_cleaned, cleaned);
            }
        }
    }
}

TEST_CASE("the comb predict pass zeroes a line it would not lower", "[reference][comb]") {
    dsp::CombGridParams params;
    params.ring_mask = (1U << 14) - 1U;
    params.frames = 32;
    params.lines = 2;
    params.hop_log2 = 4;
    params.waveforms = 1;
    params.frame_mask = 63;
    const auto wave = noise(32, 1U, 1.0F);
    std::vector<dsp::Complex32> channels(64);
    std::ranges::copy(wave, channels.begin());
    std::ranges::copy(wave, channels.begin() + 32);
    // The first line's weight is right, the second's has the wrong sign.
    const std::vector<dsp::Complex32> weights{{0.0F, 0.0F}, {0.0F, 0.0F}, {1.0F, 0.0F},
                                              {-1.0F, 0.0F}, {0.0F, 0.0F}, {0.0F, 0.0F}};
    std::vector<dsp::Complex32> predicted(128, dsp::Complex32{9.0F, 9.0F});
    std::vector<dsp::Complex32> powers(2);
    REQUIRE(dsp::reference_comb_predict(params, channels, weights, wave, predicted, powers)
                .has_value());
    for (std::uint32_t j = 0; j < 32; ++j) {
        CHECK(predicted[j] == wave[j]);
        CHECK(predicted[64 + j] == dsp::Complex32{});
    }
    CHECK(powers[0].imag() == 0.0F);
    CHECK(powers[1].imag() > powers[1].real());

    // A NaN in the weights removes nothing either.
    auto broken = weights;
    broken[2] = {std::nanf(""), 0.0F};
    REQUIRE(dsp::reference_comb_predict(params, channels, broken, wave, predicted, powers)
                .has_value());
    CHECK(predicted[0] == dsp::Complex32{});
}

TEST_CASE("the comb channel filter is flat over a line and rebuilds it", "[reference][comb]") {
    CHECK(dsp::comb_hop(2'400'000, 15'789.0) == 256U);
    CHECK(dsp::comb_hop(2'400'000, 4'000.0) == 512U);
    CHECK(dsp::comb_hop(2'400'000, 2'000.0) == 0U);
    CHECK(dsp::comb_hop(0, 15'789.0) == 0U);

    const auto filter = dsp::design_comb_filter(32);
    const auto response = [&](double of_frame_rate) {
        std::complex<double> sum{};
        for (std::uint32_t m = 0; m < filter.taps(); ++m) {
            sum += static_cast<double>(filter.analysis[m]) *
                   std::polar(1.0, -kTwoPi * of_frame_rate / filter.hop * m);
        }
        return std::abs(sum);
    };
    for (double f = 0.0; f <= 0.228; f += 0.01) {
        CHECK(std::abs(db(response(f) * response(f))) < 0.05);
    }
    for (double f = 0.454; f < 8.0; f += 0.013) {
        CHECK(db(response(f) * response(f)) < -55.0);
    }
}

TEST_CASE("the comb stage takes a mains-switched comb down to the noise",
          "[reference][comb]") {
    const Scene scene;
    Samples x = noise_of(scene);
    const Samples quiet = x;
    add_comb(x, scene);
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    INFO("order " << got.identity.order << ", from zero " << got.identity.from_zero_hz
                  << ", steady " << got.identity.steady << ", left " << got.identity.left_db);
    CHECK(got.identity.harmonic());
    REQUIRE(got.status.lock == dsp::CombLock::kLocked);
    double before = 0.0;
    double left = 0.0;
    double floor = 0.0;
    std::uint32_t lines = 0;
    for (std::int64_t k = first_line(scene) + 1; offset_of(scene, k + 1) < 0.5 * kFs; ++k) {
        const double hz = offset_of(scene, k);
        const double none = band_power(quiet, hz, 4.0, 5.9);
        const double is = band_power(got.cleaned, hz, 4.0, 5.9);
        INFO("line at " << hz << " Hz");
        CHECK(db(is / none) < 1.0);
        before += band_power(x, hz, 4.0, 5.9) - none;
        left += is - none;
        floor += none;
        ++lines;
    }
    CHECK(got.status.lines_cancelled <= lines + 2U);
    CHECK(got.status.lines_cancelled + 3U >= lines);
    INFO("status " << got.status.suppression_db << " dB, measured " << db(before / floor)
                   << " dB of comb over the noise, " << left / floor << " left");
    CHECK(got.status.suppression_db > db(before / (std::max(left, 0.0) + 0.05 * floor)) - 2.5);
    CHECK(got.status.suppression_db < db(before / (0.05 * floor)) + 1.0);
    CHECK(most_added_db(x, got.cleaned, scene, 0.0, 5.9) < 0.3);
}

TEST_CASE("the comb stage takes bare carriers whose spacing moves, whatever their phases",
          "[reference][comb]") {
    Scene scene;
    scene.shift_hz = 3'000.0;
    scene.drift_hz_per_s = 0.5;
    scene.repeat_hz = 0.0;
    scene.random_phases = true;
    scene.level = 0.004F;
    Samples x = noise_of(scene);
    add_comb(x, scene);
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    CHECK_FALSE(got.identity.harmonic());
    CHECK(got.identity.bare());
    CHECK(got.status.lock == dsp::CombLock::kLocked);
}

TEST_CASE("the comb stage leaves a regular pulse train that is no supply's harmonics",
          "[reference][comb]") {
    // A transmitter's pulses are as regular as a supply's and their lines' phases
    // run in as good an order. What a supply cannot do is stand off the
    // multiples of its own rate.
    Scene scene;
    bool random = false;
    std::optional<double> center = scene.center_hz;
    SECTION("its carrier is off the multiples") { scene.shift_hz = 3'000.0; }
    SECTION("its lines' phases have no order") { random = true; }
    SECTION("where the span is on the air is unknown") { center.reset(); }
    scene.random_phases = random;
    Samples x = noise_of(scene);
    add_comb(x, scene);
    const Outcome got = run_stage(x, {estimate_of(scene)}, center);
    INFO("order " << got.identity.order << ", from zero " << got.identity.from_zero_hz
                  << ", moving " << got.identity.spacing_drift_hz_per_s << " Hz/s");
    CHECK(got.identity.lines >= dsp::kCombMinLines);
    CHECK_FALSE(got.identity.comb());
    CHECK_FALSE(ever_locked(got));
    CHECK(untouched(got, x));
}

void check_broadcast_band(double raster) {
    // Stations on every channel of a raster, which is exact multiples of it from
    // 0 Hz. Strengths over 50 dB, phases as they come. Some carriers are bare for
    // as long as anyone looks, some have programme at or under the noise, some
    // programme with pauses.
    // Locked to one time standard, off by millihertz, and by a few hertz.
    const double error_hz = GENERATE(0.0, 0.01, 3.0);
    const auto seed = static_cast<std::uint64_t>(GENERATE(1, 2));
    INFO("carriers within " << error_hz << " Hz, draw " << seed);
    Scene scene;
    scene.center_hz = 1'003'000.0;
    scene.spacing_hz = raster;
    Samples x = noise_of(scene);
    std::mt19937_64 engine(seed);
    std::uniform_real_distribution<double> any(0.0, 1.0);
    std::uint32_t n = 0;
    for (std::int64_t k = first_line(scene); offset_of(scene, k) < 0.5 * kFs; ++k, ++n) {
        const double hz = offset_of(scene, k) + error_hz * (2.0 * any(engine) - 1.0);
        const double level = 1e-3 * std::pow(10.0, 2.5 * any(engine));
        const double phase = any(engine);
        // Nothing, programme under the noise, programme, programme with pauses.
        const std::uint32_t kind = n % 4;
        const double depth = kind == 0 ? 0.0 : (kind == 1 ? 0.02 : 0.4);
        const Samples drive = noise(x.size() / 40 + 2, seed * 1000 + n, 1.0F);
        double low = 0.0;
        for (std::size_t i = 0; i < x.size(); ++i) {
            const double t = static_cast<double>(i) / kFs;
            low += 0.02 * (static_cast<double>(drive[i / 40].real()) - low);
            const bool talking = kind != 3 || std::fmod(t + phase, 1.7) < 1.0;
            const double cycles = hz * t + phase;
            x[i] += dsp::Complex32(std::polar(level * (1.0 + (talking ? depth * low : 0.0)),
                                              kTwoPi * (cycles - std::floor(cycles))));
        }
    }
    dsp::CombEstimate found = estimate_of(scene);
    found.offset_hz -= 0.4;
    found.spacing_hz -= 0.03;
    const Outcome got = run_stage(x, {found}, scene.center_hz);
    INFO("order " << got.identity.order << " over " << got.identity.order_count << ", steady "
                  << got.identity.steady << ", left " << got.identity.left_db << ", moving "
                  << got.identity.spacing_drift_hz_per_s << " Hz/s");
    CHECK_FALSE(got.identity.comb());
    CHECK_FALSE(ever_locked(got));
    CHECK(untouched(got, x));
}

TEST_CASE("the comb stage leaves a 10 kHz broadcast band alone", "[reference][comb]") {
    check_broadcast_band(10'000.0);
}

TEST_CASE("the comb stage leaves a 9 kHz broadcast band alone", "[reference][comb]") {
    check_broadcast_band(9'000.0);
}

TEST_CASE("a folded copy of a comb is taken with the comb it copies", "[reference][comb]") {
    // Folded about some clock the lines run the other way from another start, so
    // they are in order and off the multiples. Alone that is a pulse train.
    const Scene direct;
    Scene folded = direct;
    folded.shift_hz = 5'200.0;
    folded.level = 0.012F;
    Samples x = noise_of(direct);
    add_comb(x, folded);
    SECTION("alone") {
        const Outcome got = run_stage(x, {estimate_of(folded)}, direct.center_hz);
        CHECK_FALSE(ever_locked(got));
        CHECK(untouched(got, x));
    }
    SECTION("found before the comb itself") {
        add_comb(x, direct);
        const Outcome got =
            run_stage(x, {estimate_of(folded), estimate_of(direct)}, direct.center_hz);
        REQUIRE(got.status.lock == dsp::CombLock::kLocked);
        const Samples quiet = noise_of(direct);
        for (const Scene& scene : {direct, folded}) {
            for (std::int64_t k = first_line(scene) + 2; offset_of(scene, k + 2) < 0.5 * kFs;
                 k += 4) {
                const double hz = offset_of(scene, k);
                INFO("line at " << hz << " Hz");
                CHECK(db(band_power(got.cleaned, hz, 4.0, 5.9) /
                         band_power(quiet, hz, 4.0, 5.9)) < 1.0);
            }
        }
    }
}

TEST_CASE("a copy of a held comb is found from its spacing", "[reference][comb]") {
    // Eight averages of noise with a held comb 20 dB up, its lines a thousand
    // hertz wide, and a broadcast station. The copy's lines are 1.6 dB over
    // the noise, too low to be found one by one.
    constexpr std::size_t kBins = 131'072;
    constexpr double kWide = 2'400'000.0;
    constexpr double kCopy = 6'100.0;
    dsp::CombEstimate held;
    held.offset_hz = -2'410.0;
    held.spacing_hz = kSpacing;
    held.k_lo = -75;
    held.k_hi = 75;
    std::mt19937_64 engine(9U);
    std::gamma_distribution<double> average(8.0, 1.0 / 8.0);
    const auto spectrum_with = [&](double copy) {
        std::vector<float> power(kBins);
        for (std::size_t i = 0; i < kBins; ++i) {
            const double hz = (static_cast<double>(i) - kBins / 2.0) * kWide / kBins;
            const double from_held = std::remainder(hz - held.offset_hz, kSpacing) / 500.0;
            const double from_copy = std::remainder(hz - held.offset_hz - kCopy, kSpacing) / 60.0;
            const double from_station = (hz - 412'000.0) / 3'000.0;
            const double expected = 1.0 + 100.0 * std::exp(-0.5 * from_held * from_held) +
                                    copy * std::exp(-0.5 * from_copy * from_copy) +
                                    1'000.0 * std::exp(-0.5 * from_station * from_station);
            power[i] = static_cast<float>(expected * average(engine));
        }
        return power;
    };
    const std::vector<dsp::CombEstimate> active{held};
    const auto search = [&](const std::vector<float>& power,
                            const std::vector<dsp::CombEstimate>& known) {
        dsp::CombSpectrum spectrum;
        spectrum.power = power;
        spectrum.rate = static_cast<dsp::SampleRate>(kWide);
        auto found = dsp::detect_comb_copies(spectrum, known);
        REQUIRE(found.has_value());
        return *found;
    };
    const auto with = spectrum_with(0.45);
    const auto found = search(with, active);
    REQUIRE(found.size() == 1);
    CHECK(found[0].spacing_hz == held.spacing_hz);
    CHECK(std::abs(std::remainder(found[0].offset_hz - held.offset_hz - kCopy, kSpacing)) < 60.0);
    CHECK(found[0].line_count() >= 150U);
    CHECK(search(with, {}).empty());
    for (int draw = 0; draw < 10; ++draw) {
        CHECK(search(spectrum_with(0.0), active).empty());
    }
}

TEST_CASE("a comb at a high harmonic still stands on its multiples", "[reference][comb]") {
    // The 21,533rd line. The spacing has to be right to 7 mHz for the multiple
    // to be found to 150 Hz.
    Scene scene;
    scene.center_hz = 340'000'000.0;
    scene.level = 0.003F;
    Samples x = noise_of(scene);
    add_comb(x, scene);
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    INFO("from zero " << got.identity.from_zero_hz << " Hz, order " << got.identity.order);
    CHECK(got.identity.harmonic());
    CHECK(got.identity.from_zero_hz < 75.0);
    CHECK(got.status.lock == dsp::CombLock::kLocked);
}

TEST_CASE("the comb stage is back in step within half a second of losing samples",
          "[reference][comb]") {
    // Every line steps by its number times the same angle, far more than the
    // loop can follow line by line.
    const std::size_t lost = GENERATE(37U, 1'000U, 61'234U);
    Scene scene;
    scene.level = 0.004F;
    Samples x = noise_of(scene);
    add_comb(x, scene);
    Samples quiet = noise_of(scene);
    const auto cut = static_cast<std::ptrdiff_t>(4.0 * kFs);
    for (Samples* s : {&x, &quiet}) {
        s->erase(s->begin() + cut, s->begin() + cut + static_cast<std::ptrdiff_t>(lost));
    }
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    INFO(lost << " samples lost");
    CHECK(got.status.lock == dsp::CombLock::kLocked);
    for (std::int64_t k = first_line(scene) + 2; offset_of(scene, k + 2) < 0.5 * kFs; k += 5) {
        const double hz = offset_of(scene, k);
        INFO("line at " << hz << " Hz");
        CHECK(db(band_power(got.cleaned, hz, 4.5, 5.7) / band_power(quiet, hz, 4.5, 5.7)) < 1.0);
        CHECK(db(band_power(got.cleaned, hz, 3.9, 4.5) / band_power(x, hz, 3.9, 4.5)) < 0.3);
    }
}

TEST_CASE("a station beside a comb line does not raise the line", "[reference][comb]") {
    // On 1040 kHz a station 40 dB over the noise stood 2.1 kHz from a line, inside
    // the line's channel, and a fit that trusted what it read there put comb where
    // there was none.
    Scene scene;
    scene.level = 0.004F;
    const std::int64_t k = first_line(scene) + 9;
    const double hz = offset_of(scene, k) + 2'100.0;
    Samples x = noise_of(scene);
    add_comb(x, scene);
    const Samples drive = noise(x.size() / 40 + 2, 21U, 1.0F);
    double low = 0.0;
    for (std::size_t i = 0; i < x.size(); ++i) {
        low += 0.02 * (static_cast<double>(drive[i / 40].real()) - low);
        x[i] += dsp::Complex32(std::polar(
            0.2 * (1.0 + 0.4 * low), kTwoPi * std::fmod(hz * static_cast<double>(i) / kFs, 1.0)));
    }
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    REQUIRE(got.status.lock == dsp::CombLock::kLocked);
    const double line = offset_of(scene, k);
    CHECK(db(band_power(got.cleaned, line, 3.0, 5.9) / band_power(x, line, 3.0, 5.9)) < 0.3);
    CHECK(std::abs(db(band_power(got.cleaned, hz, 3.0, 5.9, 600.0) /
                      band_power(x, hz, 3.0, 5.9, 600.0))) < 0.1);
    CHECK(got.status.suppression_db > 0.0F);
}

TEST_CASE("a station on one line of a comb is not the comb", "[reference][comb]") {
    const Scene scene;
    const std::int64_t k = first_line(scene) + 9;
    const double hz = offset_of(scene, k);
    // Noise 2 kHz wide across one line, 20 dB over what the comb puts there.
    const Samples drive = noise(static_cast<std::size_t>(scene.seconds * kFs), 9U, 1.0F);
    Samples station(drive.size());
    std::complex<double> one{};
    std::complex<double> two{};
    for (std::size_t i = 0; i < station.size(); ++i) {
        one += 0.012 * (std::complex<double>(drive[i]) - one);
        two += 0.012 * (one - two);
        station[i] = dsp::Complex32(
            2.0 * two * std::polar(1.0, kTwoPi * std::fmod(hz * static_cast<double>(i) / kFs, 1.0)));
    }
    Samples x = noise_of(scene);
    add_comb(x, scene);
    for (std::size_t i = 0; i < x.size(); ++i) {
        x[i] += station[i];
    }
    const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
    REQUIRE(got.status.lock == dsp::CombLock::kLocked);
    const double sent = band_power(station, hz, 4.0, 5.9);
    const double kept = band_power(got.cleaned, hz, 4.0, 5.9);
    INFO("station kept to " << db(kept / sent) << " dB");
    CHECK(std::abs(db(kept / sent)) < 0.5);
    // And the lines either side are clean.
    const Samples quiet = noise_of(scene);
    for (const std::int64_t side : {k - 2, k + 2}) {
        CHECK(db(band_power(got.cleaned, offset_of(scene, side), 4.0, 5.9) /
                 band_power(quiet, offset_of(scene, side), 4.0, 5.9)) < 1.0);
    }
}

struct StationCase {
    float level;
    std::size_t behind;  // blocks the stage's answers are late
};
const std::vector<StationCase> kPromptStations{{0.02F, 1}, {0.06F, 1}, {0.3F, 1}};
const std::vector<StationCase> kLateStations{{0.02F, 5}, {0.02F, 20}};

void check_station_kept(double off_hz, const std::vector<StationCase>& cases) {
    // Within a hertz the carrier turns so slowly that over the model's memory it
    // looks like the steady part of the comb, which every line has. The station
    // is measured by its own waveform, so what is taken of the comb line under
    // it does not count.
    for (const auto& [level, behind] : cases) {
        Scene scene;
        scene.seconds = 8.0;
        scene.level = 0.01F;
        Samples x = noise_of(scene);
        add_comb(x, scene);
        const double hz = offset_of(scene, first_line(scene) + 9) + off_hz;
        Samples carrier(x.size());
        Samples voice(x.size());
        for (std::size_t i = 0; i < x.size(); ++i) {
            const double t = static_cast<double>(i) / kFs;
            const double cycles = hz * t + 0.31;
            const dsp::Complex32 tone(std::polar(1.0, kTwoPi * (cycles - std::floor(cycles))));
            // Speech in bursts, a pause every other second.
            const double speech = std::fmod(t, 2.0) < 1.2
                                      ? 0.3 * std::sin(kTwoPi * 420.0 * t) +
                                            0.2 * std::sin(kTwoPi * 1'130.0 * t + 1.0)
                                      : 0.0;
            carrier[i] = level * tone;
            voice[i] = static_cast<float>(level * speech) * tone;
            x[i] += carrier[i] + voice[i];
        }
        const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz, {}, behind);
        CHECK(got.status.lock == dsp::CombLock::kLocked);
        // The worst half second counts, not the mean of them.
        const auto kept_db = [&](const Samples& sent) {
            double least = 1e9;
            for (std::size_t at = static_cast<std::size_t>(2.0 * kFs);
                 at + 200'000 <= got.cleaned.size(); at += 200'000) {
                std::complex<double> with{};
                double power = 0.0;
                for (std::size_t i = at; i < at + 200'000; ++i) {
                    with += std::complex<double>(got.cleaned[i]) *
                            std::conj(std::complex<double>(sent[i]));
                    power += std::norm(sent[i]);
                }
                if (power > 0.01 * level * level * 200'000) {
                    least = std::min(least, 2.0 * db(std::abs(with) / power));
                }
            }
            return least;
        };
        INFO("station " << 20.0 * std::log10(level / scene.level) << " dB over the line, "
                        << off_hz << " Hz off it, answers " << behind << " blocks late");
        const double carrier_db = kept_db(carrier);
        const double voice_db = kept_db(voice);
        INFO("carrier kept to " << carrier_db << " dB, sidebands to " << voice_db);
        CHECK(carrier_db > -1.0);
        CHECK(voice_db > -1.0);
    }
}

TEST_CASE("an AM station on a comb line keeps its carrier and its sidebands",
          "[reference][comb]") {
    check_station_kept(0.0, kPromptStations);
}

TEST_CASE("an AM station on a comb line is kept when the measurements are late",
          "[reference][comb]") {
    check_station_kept(0.0, kLateStations);
}

TEST_CASE("an AM station a fifth of a hertz off a comb line keeps its carrier and its sidebands",
          "[reference][comb]") {
    check_station_kept(0.2, kPromptStations);
}

TEST_CASE("an AM station a fifth of a hertz off a comb line is kept when the measurements are late",
          "[reference][comb]") {
    check_station_kept(0.2, kLateStations);
}

TEST_CASE("an AM station most of a hertz off a comb line keeps its carrier and its sidebands",
          "[reference][comb]") {
    check_station_kept(0.8, kPromptStations);
}

TEST_CASE("an AM station most of a hertz off a comb line is kept when the measurements are late",
          "[reference][comb]") {
    check_station_kept(0.8, kLateStations);
}

// Runs a scene that `change` alters from sample `at` on and checks that no line
// comes out stronger, with the measurements a block late, 0.2 s late and 0.8 s
// late: three of the engine's default blocks at 240 kS/s, the oldest a busy device
// can make them there. One test case to a change, so that each stays far inside the
// time limit in a build without optimisation.
void check_never_stronger(
    const std::function<void(Samples& x, const Scene& scene, std::size_t at)>& change) {
    for (const std::size_t behind : {std::size_t{1}, std::size_t{5}, std::size_t{20}}) {
        Scene scene;
        scene.seconds = behind == 20 ? 8.0 : 6.0;
        Samples x = noise_of(scene);
        add_comb(x, scene);
        change(x, scene, static_cast<std::size_t>((scene.seconds - 2.5) * kFs));
        INFO("answers " << behind << " blocks late");
        const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz, {}, behind);
        CHECK(ever_locked(got));
        const double seconds = static_cast<double>(got.cleaned.size()) / kFs;
        CHECK(most_added_db(x, got.cleaned, scene, 0.0, seconds) < 0.3);
    }
}

TEST_CASE("no line comes out stronger when the gain drops under the comb stage",
          "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene&, std::size_t at) {
        for (std::size_t i = at; i < x.size(); ++i) {
            x[i] *= 0.1F;
        }
    });
}

TEST_CASE("no line comes out stronger when the gain rises under the comb stage",
          "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene&, std::size_t at) {
        for (std::size_t i = at; i < x.size(); ++i) {
            x[i] *= 10.0F;
        }
    });
}

TEST_CASE("no line comes out stronger when samples are lost and nobody says so",
          "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene&, std::size_t at) {
        x.erase(x.begin() + static_cast<std::ptrdiff_t>(at),
                x.begin() + static_cast<std::ptrdiff_t>(at + 12'345));
    });
}

TEST_CASE("no line comes out stronger when the comb stops", "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene& scene, std::size_t at) {
        const Samples quiet = noise_of(scene);
        std::copy(quiet.begin() + static_cast<std::ptrdiff_t>(at), quiet.end(),
                  x.begin() + static_cast<std::ptrdiff_t>(at));
    });
}

TEST_CASE("no line comes out stronger when the comb moves by a third of its spacing",
          "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene& scene, std::size_t at) {
        Scene moved = scene;
        moved.shift_hz = scene.spacing_hz / 3.0;
        Samples other = noise_of(scene);
        add_comb(other, moved);
        std::copy(other.begin() + static_cast<std::ptrdiff_t>(at), other.end(),
                  x.begin() + static_cast<std::ptrdiff_t>(at));
    });
}

TEST_CASE("no line comes out stronger while the comb drifts", "[reference][comb]") {
    check_never_stronger([](Samples& x, const Scene& scene, std::size_t) {
        Scene drifting = scene;
        drifting.drift_hz_per_s = 0.05;
        x = noise_of(scene);
        add_comb(x, drifting);
    });
}

TEST_CASE("a comb that stops is let go, and a retune forgets it at once", "[reference][comb]") {
    Scene scene;
    scene.seconds = 9.0;
    Samples x = noise_of(scene);
    const Samples quiet = x;
    add_comb(x, scene);
    SECTION("it stops") {
        const auto at = static_cast<std::size_t>(3.0 * kFs);
        std::copy(quiet.begin() + static_cast<std::ptrdiff_t>(at), quiet.end(),
                  x.begin() + static_cast<std::ptrdiff_t>(at));
        const Outcome got = run_stage(x, {estimate_of(scene)}, scene.center_hz);
        CHECK(ever_locked(got));
        CHECK(got.status.lock == dsp::CombLock::kIdle);
    }
    SECTION("the receiver is retuned") {
        constexpr std::uint32_t kRetune = 90;
        const Outcome got =
            run_stage(x, {estimate_of(scene)}, scene.center_hz,
                      [](dsp::CombCanceller& stage, std::uint32_t block) {
                          if (block == kRetune) {
                              stage.reset(100e6);
                          }
                      });
        CHECK(got.locks[kRetune - 1] == dsp::CombLock::kLocked);
        CHECK(got.locks[kRetune] == dsp::CombLock::kIdle);
        CHECK(got.last_subtracted <= static_cast<std::uint64_t>(kRetune) * kBlock);
    }
}

TEST_CASE("validate rejects comb grids the kernels cannot run", "[reference][comb]") {
    dsp::CombGridParams good;
    good.ring_mask = (1U << 16) - 1U;
    good.frames = 100;
    good.lines = 40;
    good.hop_log2 = 8;
    good.waveforms = 6;
    good.frame_mask = 127;
    CHECK(dsp::validate(good).has_value());
    const auto refuses = [&](auto change) {
        dsp::CombGridParams bad = good;
        change(bad);
        CHECK_FALSE(dsp::validate(bad).has_value());
    };
    refuses([](auto& p) { p.ring_mask = 1000; });
    refuses([](auto& p) { p.frame_mask = 100; });
    refuses([](auto& p) { p.frame_mask = 63; });
    refuses([](auto& p) { p.lines = 0; });
    refuses([](auto& p) { p.lines = dsp::kCombGridLines + 1U; });
    refuses([](auto& p) { p.waveforms = dsp::kCombWaveforms + 1U; });
    refuses([](auto& p) { p.frames = 0; });
    refuses([](auto& p) { p.history = dsp::kCombFrameSpan + 1U; });
    refuses([](auto& p) { p.ring_mask = (1U << 14) - 1U; });
    refuses([](auto& p) { p.hop_log2 = 31; });
}
