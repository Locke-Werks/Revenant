// The comb an HF antenna picks up, through the engine, judged on the displayed
// spectrum: when the comb stage reports a lock, are the lines gone?
//
// test_engine_comb.cpp asks that of 41 pure tones. What is on the air is not
// tones, and the stage that passes there left lines 10 to 20 dB over the
// noise on every HF band. This file rebuilds the measured comb instead.
//
// WHAT WAS MEASURED. RTL-SDR, 2.4 MS/s, direct sampling, 2026-12-24, eight
// seconds in each 2 MHz step from 1.2 to 23.2 MHz. The recordings are not in
// the repository; they hold whatever else was on the air.
//
//   spacing    31578.89 Hz, lines on exact multiples of it from 0 Hz, and a
//              weaker set halfway between, on odd multiples of 15789.44 Hz.
//              No line moved more than 0.1 Hz in a take.
//   shape      every line carries one waveform repeating at the 60 Hz mains:
//              two bursts a cycle, 1.5 to 2 ms long with edges near 0.3 ms,
//              and between them a base 10 to 28 dB down. In the spectrum that
//              is a carrier with a ladder of sidebands every 60 Hz, of which
//              those past the fourth hold 4% of the power at 7.2 MHz.
//   profiles   burst and base each have their own strength and phase along
//              the comb, so one line's waveform is not another's.
//   the rest   a phase wobble shared by all lines, mostly at 9.25 and
//              50.75 Hz: 0.06 rad at 3 to 7 MHz, 0.2 at 9 to 13 MHz.
//
// Width follows how deep the base is under the burst, not the harmonic
// number: the same lines are seen again, mirrored about 14.4 MHz, with the
// widths they have below it. Displayed at 36.6 Hz a bin, width at 10 dB down
// of the median line: 110 Hz at 3.2 MHz, 257 at 7.2, 294 at 9.2, 532 at 11.2
// where it runs from 327 to 771 across one span, and 771 at 13.2 MHz.
//
// The strengths below are those measurements, in dB over the noise in one
// 36.6 Hz bin while the burst is on, at 17 points across the span.
//
// WHAT IS JUDGED. Every line in the span, whether or not a tracker claims it,
// by two figures over 1.5 kHz each side of it, which holds what stands over
// the noise at a line's foot:
//
//   excess   mean power over the noise beside the line, dB. Zero is nothing
//            there. This is the stripe's brightness averaged down the
//            waterfall.
//   peak     the strongest bin in each frame over the same noise, averaged
//            over frames, less what noise alone gives. The client draws the
//            strongest bin under each pixel, so this is what lights a column.
//
// WHERE THE LIMITS COME FROM. The waterfall spans tens of dB, so a column 2 dB
// brighter than its neighbours is a few percent of the colour scale, inside
// the 5.6 dB scatter of the noise around it. One line in twenty is allowed up
// to twice that in dB, which a person can find when told where to look. The
// recordings can meet it: subtracting three shared waveforms from them offline
// left excess at 0.2 to 0.5 dB and peak 0.2 to 0.6 dB over noise at the median
// line.
//
// WHAT MUST SURVIVE. A CW tone and a voice-width signal between lines, and a
// voice-width signal lying across a line. Loss is against the same capture
// with no comb in it. Between lines nothing should be touched: 0.5 dB, the
// repeatability of the measurement with room. Across a line some of the signal
// looks like the comb: 1 dB. A signal may not come out much STRONGER either,
// which is comb left under it.
//
// NOT HERE. The same bands carry humps 14 to 19 kHz wide about 298 kHz apart,
// one wandering carrier repeated. The best prediction of one from the others
// took 17 dB of hump to 12 dB, so removing them means removing everything
// beneath, and no limit for them belongs in this test.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <numbers>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "core/detect/detector.h"
#include "core/dsp/comb_cancel.h"
#include "core/engine/engine.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"
#include "tests/support/temp_path.h"

using namespace revenant;

namespace {

constexpr double kPi = std::numbers::pi;

constexpr dsp::SampleRate kRate = 2'400'000;
constexpr double kRateHz = 2'400'000.0;

// What the engine process runs with, so the bins are the display's.
constexpr std::uint32_t kChannels = 64;
constexpr std::uint32_t kTransform = 2048;

// The stage detects about once a second and a lock takes a few seconds; the
// recordings that locked had done so by six. Ten is allowed and the last
// three are measured.
constexpr double kSeconds = 13.0;
constexpr double kMeasureFrom = 10.0;

constexpr double kHalfSpacingHz = 15'789.445;
constexpr double kBinHz = 36.62;

// The outermost lines judged. The rest of the span is the receiver's edge.
constexpr double kJudgedHz = 1'170'000.0;
constexpr double kLineHalfWidthHz = 1'500.0;

// Rms of the complex noise at full scale one, near the recordings'.
constexpr double kNoiseRms = 0.008;

constexpr std::size_t kPoints = 17;
using Profile = std::array<double, kPoints>;

struct Band {
    const char* name;
    double center_hz;

    // dB over one bin's noise while the burst is on, evenly spaced over the
    // span: lines on multiples of the spacing, and those halfway between.
    Profile full_db;
    Profile half_db;

    // The base under the burst at the two ends of the span, and how far its
    // phase has turned from the burst's.
    double base_low_db;
    double base_high_db;
    double base_turn_low;
    double base_turn_high;

    double burst_ms;

    // The step ahead of every other burst, under the burst.
    double step_db;

    // Phase wobble common to every line, rad rms.
    double wobble_rad;

    // How far the lines are from being in step, rad per line squared. Small
    // makes the comb a train of sharp pulses, which the impulse excision
    // downstream of the comb stage cuts into.
    double phase_curve;

    double mains_hz;
};

const std::array<Band, 6> kBands{{
    {"narrowest, 65.2 MHz through the tuner", 65.2e6,
     {11, 10, 15, 16, 14, 12, 4, 1, 7, 7, 2, 5, 7, 5, 3, 7, 8},
     {17, 20, 21, 23, 24, 24, 24, 24, 24, 24, 23, 22, 22, 21, 20, 19, 17},
     -0.4, -0.4, 0.0, -0.03, 2.0, -0.4, 0.06, 0.0002, 60.015},
    {"narrowest on HF, 3.2 MHz", 3.2e6,
     {33, 36, 24, 22, 32, 37, 35, 33, 31, 28, 14, 28, 35, 38, 38, 35, 30},
     {11, 10, 4, 13, 18, 19, 11, 6, 16, 19, 19, 14, 4, 14, 18, 18, 15},
     -10.5, -10.5, 0.0, 0.0, 2.0, -3.0, 0.07, 0.002, 60.009},
    {"strongest, 7.2 MHz", 7.2e6,
     {34, 38, 37, 35, 36, 40, 42, 43, 42, 39, 41, 43, 44, 43, 39, 36, 36},
     {10, 21, 24, 25, 23, 22, 20, 14, 23, 29, 32, 31, 26, 23, 31, 33, 31},
     -12.0, -14.0, -0.09, -0.25, 1.9, -4.5, 0.06, 0.0005, 60.0},
    {"middle, 9.2 MHz", 9.2e6,
     {31, 35, 37, 35, 31, 26, 30, 32, 32, 30, 25, 22, 26, 29, 29, 24, 18},
     {28, 27, 22, 25, 29, 29, 27, 20, 20, 25, 25, 22, 15, 14, 22, 23, 18},
     -13.0, -14.0, -0.2, -0.6, 1.9, -3.5, 0.19, 0.0007, 59.991},
    {"width varying across the span, 11.2 MHz", 11.2e6,
     {20, 25, 29, 29, 27, 22, 21, 21, 17, 20, 19, 22, 28, 31, 30, 23, 19},
     {19, 15, 5, 17, 19, 18, 10, -7, 2, 12, 15, 15, 16, 18, 18, 17, 18},
     -15.0, -21.0, -0.4, -1.0, 1.6, -7.0, 0.20, 0.003, 59.985},
    {"widest, 13.2 MHz", 13.2e6,
     {17, 28, 33, 33, 26, 24, 34, 37, 34, 13, 31, 33, 32, 27, 9, 21, 23},
     {18, 24, 27, 26, 19, 25, 31, 33, 30, 22, 25, 29, 28, 24, 17, 23, 23},
     -22.0, -22.0, -0.8, -2.5, 1.5, -15.0, 0.20, 0.003, 59.988},
}};

// The signals that must survive, by offset from the line nearest the stated
// place in the span, so they sit the same way in every band.
struct Survivor {
    const char* name;
    double near_hz;
    double from_line_hz;
    double width_hz;     // zero for a tone
    double level_db;     // over the noise in one bin
    double loss_db;      // allowed
};

constexpr std::array<Survivor, 3> kSurvivors{{
    {"CW between lines", -410'000.0, 5'000.0, 0.0, 16.0, 0.5},
    {"voice width between lines", 260'000.0, 5'200.0, 2'700.0, 12.0, 0.5},
    {"voice width across a line", 600'000.0, 600.0, 2'700.0, 12.0, 1.0},
}};

// How much stronger than sent a signal may come out.
constexpr double kGainDb = 1.0;

[[nodiscard]] double from_db(double db) { return std::pow(10.0, db / 10.0); }
[[nodiscard]] double to_db(double ratio) { return 10.0 * std::log10(std::max(ratio, 1e-12)); }

[[nodiscard]] double at(const Profile& profile, double place) {
    const double x = std::clamp(place, 0.0, 1.0) * static_cast<double>(kPoints - 1);
    const auto i = std::min(static_cast<std::size_t>(x), kPoints - 2);
    const double part = x - static_cast<double>(i);
    return profile[i] * (1.0 - part) + profile[i + 1] * part;
}

// The multiples of half the spacing inside the span, as offsets from centre.
struct Grid {
    std::int32_t first = 0;
    std::int32_t last = 0;
    double center_hz = 0.0;

    explicit Grid(double center) : center_hz(center) {
        first = static_cast<std::int32_t>(std::ceil((center - 0.499 * kRateHz) / kHalfSpacingHz));
        last = static_cast<std::int32_t>(std::floor((center + 0.499 * kRateHz) / kHalfSpacingHz));
    }
    [[nodiscard]] double offset(std::int32_t n) const {
        return static_cast<double>(n) * kHalfSpacingHz - center_hz;
    }
    // The multiple of the whole spacing nearest an offset.
    [[nodiscard]] std::int32_t line_near(double offset_hz) const {
        return 2 * static_cast<std::int32_t>(
                       std::lround((offset_hz + center_hz) / (2.0 * kHalfSpacingHz)));
    }
};

[[nodiscard]] double survivor_hz(const Survivor& s, const Grid& grid) {
    return grid.offset(grid.line_near(s.near_hz)) + s.from_line_hz;
}

using Samples = std::vector<dsp::Complex32>;

[[nodiscard]] std::size_t sample_count() {
    return static_cast<std::size_t>(kSeconds * kRateHz);
}

[[nodiscard]] Samples render_noise() {
    Samples out(sample_count());
    std::mt19937_64 random(0x434F4D4248460001ULL);
    std::normal_distribution<float> noise(0.0F, static_cast<float>(kNoiseRms / std::sqrt(2.0)));
    for (auto& sample : out) {
        const float re = noise(random);
        sample = dsp::Complex32(re, noise(random));
    }
    return out;
}

// Amplitude of a tone `db` over the noise in one displayed bin.
[[nodiscard]] double tone_amplitude(double db) {
    return kNoiseRms * std::sqrt(kBinHz / kRateHz * from_db(db));
}

void add_survivors(Samples& out, const Grid& grid) {
    for (const Survivor& s : kSurvivors) {
        const double center = survivor_hz(s, grid);
        struct Part {
            double hz;
            double amplitude;
            double phase;
        };
        std::vector<Part> parts;
        if (s.width_hz == 0.0) {
            parts.push_back({center, tone_amplitude(s.level_db), 0.3});
        } else {
            // Tones at random places and phases across the band: noise-like,
            // even over the band, and nothing in it at the mains rate.
            constexpr std::size_t kTones = 60;
            std::mt19937_64 random(0x564F4943ULL);
            std::uniform_real_distribution<double> unit(0.0, 1.0);
            const double pitch = s.width_hz / static_cast<double>(kTones);
            const double amplitude = tone_amplitude(s.level_db + to_db(pitch / kBinHz));
            for (std::size_t i = 0; i < kTones; ++i) {
                const double place = static_cast<double>(i) + unit(random);
                parts.push_back({center - s.width_hz / 2.0 + place * pitch, amplitude,
                                 2.0 * kPi * unit(random)});
            }
        }
        for (const Part& part : parts) {
            constexpr std::size_t kStride = 4096;
            const std::complex<double> step = std::polar(1.0, 2.0 * kPi * part.hz / kRateHz);
            for (std::size_t base = 0; base < out.size(); base += kStride) {
                const double cycles = part.hz * static_cast<double>(base) / kRateHz;
                std::complex<double> phasor = std::polar(
                    part.amplitude, 2.0 * kPi * (cycles - std::floor(cycles)) + part.phase);
                const std::size_t end = std::min(out.size(), base + kStride);
                for (std::size_t i = base; i < end; ++i) {
                    out[i] += dsp::Complex32(static_cast<float>(phasor.real()),
                                             static_cast<float>(phasor.imag()));
                    phasor *= step;
                }
            }
        }
    }
}

// One period of the comb, 1 / 15789.4 s, in each of its two states. Every
// line is a harmonic of that period, so the comb is these two waveforms
// repeated and weighted by the mains cycle.
constexpr std::size_t kTable = 16'384;

struct States {
    std::vector<std::complex<float>> burst;
    std::vector<std::complex<float>> base;
};

[[nodiscard]] States render_states(const Band& band, const Grid& grid, std::int32_t middle) {
    std::vector<std::complex<double>> burst(kTable);
    std::vector<std::complex<double>> base(kTable);
    for (std::int32_t n = grid.first; n <= grid.last; ++n) {
        const double place = (grid.offset(n) + kRateHz / 2.0) / kRateHz;
        const double level = at(n % 2 == 0 ? band.full_db : band.half_db, place);
        const double k = static_cast<double>(n - middle);
        // A delay, and a little curvature: neighbouring lines' phases are
        // related, as measured, so the comb is a pulse train.
        const double phase = -0.3 * k + band.phase_curve * k * k + (n % 2 == 0 ? 0.0 : 1.1);
        const double under = band.base_low_db + (band.base_high_db - band.base_low_db) * place;
        const double turn =
            band.base_turn_low + (band.base_turn_high - band.base_turn_low) * place;
        const std::complex<double> a = std::polar(tone_amplitude(level), phase);
        const std::complex<double> b = a * std::polar(std::sqrt(from_db(under)), -turn);
        for (std::size_t i = 0; i < kTable; ++i) {
            const auto turns = static_cast<std::int64_t>(n - middle) * static_cast<std::int64_t>(i);
            const auto size = static_cast<std::int64_t>(kTable);
            const double part =
                static_cast<double>(((turns % size) + size) % size) / static_cast<double>(size);
            const std::complex<double> turn_i = std::polar(1.0, 2.0 * kPi * part);
            burst[i] += a * turn_i;
            base[i] += b * turn_i;
        }
    }
    States out;
    for (std::size_t i = 0; i <= kTable; ++i) {
        out.burst.emplace_back(burst[i % kTable]);
        out.base.emplace_back(base[i % kTable]);
    }
    return out;
}

// Raised-cosine gate, one between `from` and `to` with edges of `edge`, all
// in milliseconds.
[[nodiscard]] double gate(double ms, double from, double to, double edge) {
    const auto ramp = [edge](double x) {
        const double u = std::clamp(x / edge + 0.5, 0.0, 1.0);
        return 0.5 - 0.5 * std::cos(kPi * u);
    };
    return ramp(ms - from) * (1.0 - ramp(ms - to));
}

void add_comb(Samples& out, const Band& band, const Grid& grid) {
    const std::int32_t middle = grid.line_near(0.0);
    const States states = render_states(band, grid, middle);
    const double middle_hz = grid.offset(middle);

    constexpr double kEdgeMs = 0.3;
    constexpr double kFirstMs = 1.5;
    constexpr double kStepMs = 2.5;
    const double cycle_ms = 1000.0 / band.mains_hz;
    const double second_ms = kFirstMs + cycle_ms / 2.0;
    const double step_level = std::sqrt(from_db(band.step_db));

    // Bursts differ from one another by a few percent.
    std::mt19937_64 random(0x4255525354ULL);
    std::normal_distribution<double> jitter(1.0, 0.04);
    std::vector<double> strength(static_cast<std::size_t>(kSeconds * 130.0) + 4);
    for (double& s : strength) {
        s = jitter(random);
    }

    // The envelope and the wobble are set every 48 samples, 20 us, which is
    // fine against a 0.3 ms edge.
    constexpr std::size_t kStride = 48;
    for (std::size_t start = 0; start < out.size(); start += kStride) {
        const double t = static_cast<double>(start) / kRateHz;
        const double mains = t * band.mains_hz;
        const double cycle = std::floor(mains);
        const double ms = (mains - cycle) * cycle_ms;
        const auto index = static_cast<std::size_t>(cycle) * 2;
        const double burst =
            gate(ms, kFirstMs, kFirstMs + band.burst_ms, kEdgeMs) * strength[index] +
            gate(ms, second_ms, second_ms + band.burst_ms, kEdgeMs) * strength[index + 1];
        const double step = gate(ms, second_ms - kStepMs, second_ms, kEdgeMs) * step_level;
        const auto w_burst = static_cast<float>(burst + step);
        const auto w_base = static_cast<float>(std::max(0.0, 1.0 - burst - step));

        const double wobble =
            band.wobble_rad * (std::sin(2.0 * kPi * 9.25 * t) + std::sin(2.0 * kPi * 50.75 * t));
        const double cycles = middle_hz * t;
        std::complex<double> phasor =
            std::polar(1.0, 2.0 * kPi * (cycles - std::floor(cycles)) + wobble);
        const std::complex<double> turn = std::polar(1.0, 2.0 * kPi * middle_hz / kRateHz);

        const double period = t * kHalfSpacingHz;
        double x = (period - std::floor(period)) * static_cast<double>(kTable);
        const double advance = kHalfSpacingHz / kRateHz * static_cast<double>(kTable);
        const std::size_t end = std::min(out.size(), start + kStride);
        for (std::size_t i = start; i < end; ++i) {
            const auto j = static_cast<std::size_t>(x);
            const auto part = static_cast<float>(x - static_cast<double>(j));
            const std::complex<float> value =
                w_burst * (states.burst[j] * (1.0F - part) + states.burst[j + 1] * part) +
                w_base * (states.base[j] * (1.0F - part) + states.base[j + 1] * part);
            const std::complex<double> sum =
                std::complex<double>(value.real(), value.imag()) * phasor;
            out[i] += dsp::Complex32(static_cast<float>(sum.real()),
                                     static_cast<float>(sum.imag()));
            phasor *= turn;
            x += advance;
            if (x >= static_cast<double>(kTable)) {
                x -= static_cast<double>(kTable);
            }
        }
    }
}

struct Capture {
    std::filesystem::path path;
    std::string uri;

    Capture(const Samples& samples, double center_hz)
        : path(test::unique_temp_path("revenant_test_comb_bands", ".cs16")) {
        std::vector<std::int16_t> words;
        words.reserve(samples.size() * 2);
        const auto word = [](float v) {
            return static_cast<std::int16_t>(
                std::lround(std::clamp(v, -1.0F, 1.0F) * 32'767.0F));
        };
        for (const dsp::Complex32& s : samples) {
            words.push_back(word(s.real()));
            words.push_back(word(s.imag()));
        }
        std::FILE* file = std::fopen(path.string().c_str(), "wb");
        REQUIRE(file != nullptr);
        const std::size_t wrote =
            std::fwrite(words.data(), sizeof(std::int16_t), words.size(), file);
        std::fclose(file);
        REQUIRE(wrote == words.size());
        uri = "file:///" + path.generic_string() + "?rate=" + std::to_string(kRate) +
              "&format=cs16&center=" + std::to_string(std::llround(center_hz));
    }
    ~Capture() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
};

// What the display was handed over the measured seconds.
struct View {
    engine::CombCancelStatus comb{};
    std::size_t frames = 0;
    double bin_zero_hz = 0.0;
    double bin_width_hz = 0.0;
    std::vector<double> mean;                 // linear, per bin
    std::vector<std::vector<float>> frame_db; // kept for the peaks
    std::vector<detect::Track> tracks;

    [[nodiscard]] std::ptrdiff_t bin(double hz) const {
        return static_cast<std::ptrdiff_t>(std::lround((hz - bin_zero_hz) / bin_width_hz));
    }
    // Bins [low, high] in Hz that exist.
    [[nodiscard]] std::pair<std::size_t, std::size_t> bins(double low_hz, double high_hz) const {
        const auto count = static_cast<std::ptrdiff_t>(mean.size());
        return {static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(bin(low_hz), 0, count)),
                static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(bin(high_hz) + 1, 0, count))};
    }
    [[nodiscard]] double sum(double low_hz, double high_hz) const {
        const auto [from, to] = bins(low_hz, high_hz);
        double total = 0.0;
        for (std::size_t i = from; i < to; ++i) {
            total += mean[i];
        }
        return total;
    }
    // The noise beside a frequency, per bin: the median of the bins from 2.2
    // to 7 kHz each side. A signal parked on one side does not reach it.
    [[nodiscard]] double noise_beside(double hz) const {
        std::vector<double> beside;
        for (const auto& [low, high] : {std::pair{hz - 7'000.0, hz - 2'200.0},
                                        std::pair{hz + 2'200.0, hz + 7'000.0}}) {
            const auto [from, to] = bins(low, high);
            beside.insert(beside.end(), mean.begin() + static_cast<std::ptrdiff_t>(from),
                          mean.begin() + static_cast<std::ptrdiff_t>(to));
        }
        REQUIRE_FALSE(beside.empty());
        const auto half = beside.begin() + static_cast<std::ptrdiff_t>(beside.size() / 2);
        std::nth_element(beside.begin(), half, beside.end());
        return *half;
    }
    // Mean over frames of the strongest bin in a window, dB.
    [[nodiscard]] double peak_db(double low_hz, double high_hz) const {
        const auto [from, to] = bins(low_hz, high_hz);
        double total = 0.0;
        for (const auto& frame : frame_db) {
            total += *std::max_element(frame.begin() + static_cast<std::ptrdiff_t>(from),
                                       frame.begin() + static_cast<std::ptrdiff_t>(to));
        }
        return total / static_cast<double>(frame_db.size());
    }
};

[[nodiscard]] View run_engine(const std::string& uri, bool comb_on, double measure_from,
                              bool with_detector) {
    engine::EngineConfig config;
    config.channels = kChannels;
    config.taps_per_branch = 17;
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

    detect::DetectorConfig detect_config;
    detect_config.source_rate = eng.info().source_rate;
    detect_config.source_center = 0;
    detect_config.grid_channels = eng.info().grid.channels;
    auto detector = detect::Detector::create(detect_config, eng.info().spectrum);
    INFO(test::message_of(detector));
    REQUIRE(detector.has_value());

    std::mutex lock;
    View out;
    const auto attached =
        eng.set_spectrum_sink([&](const engine::SpectrumFrame& frame) -> Status {
            const std::lock_guard<std::mutex> guard(lock);
            if (with_detector) {
                if (const auto consumed = detector->consume(frame); !consumed) {
                    return consumed;
                }
            }
            if (static_cast<double>(frame.start) / kRateHz < measure_from) {
                return {};
            }
            if (out.mean.empty()) {
                out.bin_zero_hz = frame.geometry.bin_zero_hz();
                out.bin_width_hz = frame.geometry.bin_width_hz();
                out.mean.assign(frame.power_db.size(), 0.0);
            }
            for (std::size_t i = 0; i < out.mean.size(); ++i) {
                out.mean[i] += from_db(static_cast<double>(frame.power_db[i]));
            }
            out.frame_db.emplace_back(frame.power_db.begin(), frame.power_db.end());
            ++out.frames;
            return {};
        });
    INFO(test::message_of(attached));
    REQUIRE(attached.has_value());

    const auto ran = eng.run();
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());

    REQUIRE(out.frames > 20);
    for (double& bin : out.mean) {
        bin /= static_cast<double>(out.frames);
    }
    out.comb = eng.graph_conditions().comb_cancel;
    for (const detect::Track& track : detector->tracks()) {
        if (track.state == detect::TrackState::Live) {
            out.tracks.push_back(track);
        }
    }
    return out;
}

struct LineReading {
    std::int32_t n = 0;
    double hz = 0.0;
    double excess_db = 0.0;
    double peak_db = 0.0;
};

struct Reading {
    std::vector<LineReading> lines;
    double noise_peak_db = 0.0;
};

// Every line in the span but those `skip` names.
[[nodiscard]] Reading read_lines(const View& view, const Grid& grid,
                                 std::span<const std::int32_t> skip) {
    Reading out;
    std::vector<double> quiet;
    for (std::int32_t n = grid.first; n <= grid.last; ++n) {
        const double hz = grid.offset(n);
        if (std::abs(hz) > kJudgedHz || std::ranges::find(skip, n) != skip.end()) {
            continue;
        }
        const double noise = view.noise_beside(hz);
        const double low = hz - kLineHalfWidthHz;
        const double high = hz + kLineHalfWidthHz;
        const auto [from, to] = view.bins(low, high);
        LineReading line;
        line.n = n;
        line.hz = hz;
        line.excess_db = to_db(view.sum(low, high) / static_cast<double>(to - from) / noise);
        line.peak_db = view.peak_db(low, high) - to_db(noise);
        out.lines.push_back(line);
        // As many bins of the same frames with nothing in them. The point
        // halfway to the next line on the other side of the survivors.
        quiet.push_back(view.peak_db(low - 7'900.0, high - 7'900.0) - to_db(noise));
    }
    REQUIRE_FALSE(out.lines.empty());
    std::ranges::sort(quiet);
    out.noise_peak_db = quiet[quiet.size() / 2];
    for (LineReading& line : out.lines) {
        line.peak_db -= out.noise_peak_db;
    }
    return out;
}

struct Spread {
    double median = 0.0;
    double most = 0.0;  // 95% of lines are at or under it
    double worst = 0.0;
};

[[nodiscard]] Spread spread_of(const Reading& reading, double LineReading::*field, int parity) {
    std::vector<double> values;
    for (const LineReading& line : reading.lines) {
        if (parity < 0 || std::abs(line.n % 2) == parity) {
            values.push_back(line.*field);
        }
    }
    std::ranges::sort(values);
    REQUIRE_FALSE(values.empty());
    const auto last = static_cast<double>(values.size() - 1);
    return {values[values.size() / 2], values[static_cast<std::size_t>(0.95 * last)],
            values.back()};
}

// Width of the median line at 10 dB under its own top, where it stands far
// enough over the noise to have one. For comparison with the recordings.
[[nodiscard]] Spread width_of(const View& view, const Grid& grid) {
    std::vector<double> widths;
    for (std::int32_t n = grid.first; n <= grid.last; ++n) {
        const double hz = grid.offset(n);
        if (std::abs(hz) > 1'050'000.0) {
            continue;
        }
        const auto [from, to] = view.bins(hz - 2'300.0, hz + 2'300.0);
        const double top = *std::max_element(view.mean.begin() + static_cast<std::ptrdiff_t>(from),
                                             view.mean.begin() + static_cast<std::ptrdiff_t>(to));
        if (top < 15.0 * view.noise_beside(hz)) {
            continue;
        }
        std::size_t first = to;
        std::size_t last = from;
        for (std::size_t i = from; i < to; ++i) {
            if (view.mean[i] > top / 10.0) {
                first = std::min(first, i);
                last = std::max(last, i);
            }
        }
        widths.push_back(static_cast<double>(last - first + 1) * view.bin_width_hz);
    }
    if (widths.empty()) {
        return {};
    }
    std::ranges::sort(widths);
    const auto end = static_cast<double>(widths.size() - 1);
    return {widths[widths.size() / 2], widths[static_cast<std::size_t>(0.9 * end)],
            widths[static_cast<std::size_t>(0.1 * end)]};
}

// Tracks whose band holds a line, but for the lines `skip` names.
[[nodiscard]] std::size_t tracks_on_lines(const View& view, const Grid& grid,
                                          std::span<const std::int32_t> skip) {
    std::size_t count = 0;
    for (const detect::Track& track : view.tracks) {
        const auto center = static_cast<double>(track.center);
        const double half = std::max(static_cast<double>(track.bandwidth) / 2.0, 200.0);
        bool on_line = false;
        bool excused = false;
        for (std::int32_t n = grid.first; n <= grid.last; ++n) {
            if (std::abs(grid.offset(n) - center) <= half) {
                on_line = true;
                excused = excused || std::ranges::find(skip, n) != skip.end();
            }
        }
        count += on_line && !excused ? 1 : 0;
    }
    return count;
}

// A survivor's power over the noise under it, in noise bins.
[[nodiscard]] double survivor_power(const View& view, const Survivor& s, const Grid& grid) {
    const double hz = survivor_hz(s, grid);
    const double half = s.width_hz == 0.0 ? 110.0 : s.width_hz / 2.0 + 100.0;
    // The noise is read clear of the signal and of the lines either side.
    const double line = grid.offset(grid.line_near(s.near_hz));
    const auto [a, b] = view.bins(line + 8'500.0, line + 13'500.0);
    std::vector<double> quiet(view.mean.begin() + static_cast<std::ptrdiff_t>(a),
                              view.mean.begin() + static_cast<std::ptrdiff_t>(b));
    double noise = 0.0;
    for (const double bin : quiet) {
        noise += bin;
    }
    noise /= static_cast<double>(quiet.size());
    const auto [from, to] = view.bins(hz - half, hz + half);
    return view.sum(hz - half, hz + half) / noise - static_cast<double>(to - from);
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

void print_reading(const char* label, const View& view, const Reading& reading, const Grid& grid,
                   std::span<const std::int32_t> skip) {
    const auto show = [](const char* what, const Spread& s) {
        std::printf("  %s %5.1f / %5.1f / %5.1f", what, s.median, s.most, s.worst);
    };
    std::printf("%s: %zu frames, %zu tracks on lines, width at -10 dB median %.0f Hz, 90%% %.0f, "
                "10%% %.0f\n",
                label, view.frames, tracks_on_lines(view, grid, skip), width_of(view, grid).median,
                width_of(view, grid).most, width_of(view, grid).worst);
    for (const int parity : {0, 1}) {
        std::printf("  %s", parity == 0 ? "whole" : "half ");
        show("excess dB", spread_of(reading, &LineReading::excess_db, parity));
        show("peak dB", spread_of(reading, &LineReading::peak_db, parity));
        std::printf("   (median / 95%% / worst line)\n");
    }
}

void print_status(const View& view) {
    std::printf("  stage says: %s, %u cancelled at %.1f dB, spacing %.3f Hz, found in %llu of "
                "%llu detections\n",
                lock_name(view.comb.status.lock), view.comb.status.lines_cancelled,
                static_cast<double>(view.comb.status.suppression_db),
                view.comb.status.comb.spacing_hz,
                static_cast<unsigned long long>(view.comb.detections_found),
                static_cast<unsigned long long>(view.comb.detections));
}

}  // namespace

TEST_CASE("the comb measured on each HF band is gone from the display once locked",
          "[gpu][engine][comb][combbands]") {
    REVENANT_NEEDS_GPU();
    const auto index = GENERATE(range(std::size_t{0}, kBands.size()));
    const Band& band = kBands[index];
    INFO("band: " << band.name);

    const Grid grid(band.center_hz);
    static const Samples noise = render_noise();
    std::vector<std::int32_t> covered;
    for (const Survivor& s : kSurvivors) {
        if (std::abs(s.from_line_hz) < s.width_hz / 2.0) {
            covered.push_back(grid.line_near(s.near_hz));
        }
    }

    Samples samples = noise;
    add_survivors(samples, grid);
    const View clean = [&] {
        const Capture capture(samples, band.center_hz);
        return run_engine(capture.uri, false, kMeasureFrom, true);
    }();
    add_comb(samples, band, grid);
    const Capture capture(samples, band.center_hz);
    samples = Samples();

    // Paced for the reason test_engine_comb.cpp gives: detection keeps its
    // own time and an unthrottled replay outruns it.
    const View off = run_engine(capture.uri, false, kMeasureFrom, true);
    const View on = run_engine(capture.uri + "&pace=1", true, kMeasureFrom, true);

    const Reading before = read_lines(off, grid, covered);
    const Reading after = read_lines(on, grid, covered);
    const Reading nothing = read_lines(clean, grid, covered);

    std::printf("\n%s\n", band.name);
    print_reading(" no comb", clean, nothing, grid, covered);
    print_reading(" stage off", off, before, grid, covered);
    print_reading(" stage on", on, after, grid, covered);
    print_status(on);

    // The scene is what it says: the comb plain with the stage off, and
    // nothing at the lines without one.
    REQUIRE(spread_of(before, &LineReading::peak_db, 0).median > 5.0);
    REQUIRE(spread_of(nothing, &LineReading::excess_db, -1).worst < 0.5);
    REQUIRE(spread_of(nothing, &LineReading::peak_db, -1).worst < 1.0);
    REQUIRE(tracks_on_lines(clean, grid, covered) == 0);

    CHECK(on.comb.status.lock == dsp::CombLock::kLocked);

    // Gone from the waterfall. See the head of this file for the limits.
    const Spread excess = spread_of(after, &LineReading::excess_db, -1);
    const Spread peak = spread_of(after, &LineReading::peak_db, -1);
    CHECK(excess.most < 1.0);
    CHECK(excess.worst < 2.0);
    CHECK(peak.most < 2.0);
    CHECK(peak.worst < 4.0);

    // And from the detector.
    CHECK(tracks_on_lines(on, grid, covered) == 0);

    for (const Survivor& s : kSurvivors) {
        const double sent = survivor_power(clean, s, grid);
        const double left = survivor_power(on, s, grid);
        const double change = to_db(left / sent);
        std::printf("  %s: %+.2f dB\n", s.name, change);
        INFO(s.name << " changed by " << change << " dB");
        CHECK(change > -s.loss_db);
        CHECK(change < kGainDb);
    }
}

// Most of the spectrum has no comb. There the stage must do nothing: the same
// signals over the same noise come out as they went in, to the 0.3 dB the
// measurement repeats to, and no lock is claimed.
TEST_CASE("the comb stage leaves a band with no comb alone",
          "[gpu][engine][comb][combbands]") {
    REVENANT_NEEDS_GPU();
    const Grid grid(3.2e6);
    Samples samples = render_noise();
    add_survivors(samples, grid);
    const Capture capture(samples, grid.center_hz);
    const View off = run_engine(capture.uri, false, kMeasureFrom, false);
    const View on = run_engine(capture.uri + "&pace=1", true, kMeasureFrom, false);
    CHECK(on.comb.status.lock != dsp::CombLock::kLocked);
    for (const Survivor& s : kSurvivors) {
        const double change = to_db(survivor_power(on, s, grid) / survivor_power(off, s, grid));
        INFO(s.name << " changed by " << change << " dB");
        CHECK(std::abs(change) < 0.3);
    }
    double worst = 0.0;
    for (const LineReading& line : read_lines(on, grid, {}).lines) {
        worst = std::max(worst, std::abs(to_db(on.sum(line.hz - 1'500.0, line.hz + 1'500.0) /
                                               off.sum(line.hz - 1'500.0, line.hz + 1'500.0))));
    }
    CHECK(worst < 0.3);
}

// The same measurement on a recording, for whoever has one: the figures above
// are only as good as the synthetic comb is like the real one. Hidden, asserts
// nothing. REVENANT_COMB_RECORDING is a source URI at 2.4 MS/s,
// REVENANT_COMB_CENTER its centre in Hz.
TEST_CASE("comb residual on a recording", "[.][gpu][engine][combrecording]") {
    REVENANT_NEEDS_GPU();
    const char* uri = std::getenv("REVENANT_COMB_RECORDING");
    const char* center = std::getenv("REVENANT_COMB_CENTER");
    if (uri == nullptr || center == nullptr) {
        SKIP("set REVENANT_COMB_RECORDING and REVENANT_COMB_CENTER");
    }
    const char* from = std::getenv("REVENANT_COMB_FROM");
    const double measure_from = from == nullptr ? 4.0 : std::strtod(from, nullptr);
    const Grid grid(std::strtod(center, nullptr));
    const std::string base = uri;
    const std::string paced =
        base + (base.find('?') == std::string::npos ? "?pace=1" : "&pace=1");
    const View off = run_engine(base, false, measure_from, true);
    const View on = run_engine(paced, true, measure_from, true);
    std::printf("\n%s\n", uri);
    print_reading(" stage off", off, read_lines(off, grid, {}), grid, {});
    print_reading(" stage on", on, read_lines(on, grid, {}), grid, {});
    print_status(on);
}
