// The comb a real antenna picks up, through the engine, judged on the displayed
// spectrum: when the comb stage reports a lock, are the lines gone?
//
// test_engine_comb.cpp asks that of 41 pure tones. What is on the air is not
// tones, and the stage that passes there left lines 10 to 20 dB over the
// noise on HF. This file rebuilds the measured comb instead.
//
// WHAT WAS MEASURED. RTL-SDR, 2.4 MS/s, 2026-12-24: a survey from 1.2 MHz to
// 1.76 GHz, then two passes of 30 seconds on 26 frequencies. The recordings are
// not in the repository; they hold whatever else was on the air. The comb is
// on nearly every line from 1 to 81 MHz but at 25 MHz, thins out by 95 and
// comes back in patches to 370 MHz, with traces at 430 and 440.
//
//   spacing    31578.897 Hz, lines on exact multiples of it from 0 Hz, and a
//              set halfway between, on odd multiples of 15789.4485 Hz. That
//              set is the weaker one on HF and the stronger from 27 to 65 MHz.
//   shape      every line carries one waveform repeating at the 60 Hz mains:
//              two bursts a cycle, 1.5 to 2 ms long with edges near 0.3 ms,
//              and between them a base 11 to 25 dB down. In the spectrum that
//              is a carrier with a ladder of sidebands every 60 Hz.
//   profiles   burst and base each have their own strength and phase along
//              the comb, so one line's waveform is not another's. At 65 MHz
//              there are no bursts to speak of and the lines are plain tones.
//   the rest   a phase wobble shared by all lines, mostly at 9.25 and
//              50.75 Hz: 0.06 rad at 3 to 7 MHz, 0.2 at 9 to 14 MHz.
//
// FOLDED. With the tuner bypassed the converter also takes what lies the other
// side of half its 28.8 MHz clock, mirrored. The comb's lines there land 45.9
// Hz above the direct ones, so below 25 MHz every line is two, each with its
// own waveform. One comb alone does not describe any of these bands.
//
// Width follows how deep the base is under the burst, not the harmonic
// number. Displayed at 36.6 Hz a bin, width at 10 dB down of the median line:
// 110 Hz at 3.2 and 65.2 MHz, 257 at 7.15, 404 to 440 at 10.125, 532 at 11.2
// where it ran from 327 to 771 across one span, 771 at 13.2, 881 at 14.2.
//
// The bands below are the narrowest and widest found, the strongest, one whose
// width varies across the span, two on which the stage never locked in either
// 30 second pass, and one through the tuner. The strengths are measurements,
// in dB over the noise in one 36.6 Hz bin while the burst is on, at 17 points
// across the span. With the stage on, each fails as its recording does: the
// same lock state, and a residual of the same order.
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
// recordings can meet it: three shared waveforms fitted on seconds 0 to 3 and
// subtracted from seconds 4 to 7, each line predicted from the other lines
// only, left excess at 0.2 to 0.6 dB at the median line of each HF band.
//
// ANOTHER SPACING. Nothing says the next supply runs at 31578.897 Hz, so one
// scene has the 7.15 MHz comb at 41237.6. Its folded lines then land 4.5 kHz
// from the direct ones instead of 46 Hz, and are judged on their own. It also
// drifts, as every folded line does the other way. The recordings give the
// rate: from 27 to 65 MHz the spacing fell 0.002 to 0.003 Hz between passes
// fourteen minutes apart, 3e-6 Hz/s, and within a take lines moved up to
// 0.8 Hz in twenty seconds, 2e-5 Hz/s of spacing at 65 MHz. The scene has
// 1e-4, five times the faster.
//
// THE STATUS. Judged with the impulse excision off, since that clips the comb's
// pulses when the stage leaves them and so moves the power of a line by itself.
// The drop is the comb's whole power over the judged lines before, against what
// is left, each less the same window of the capture with no comb. A window's
// noise is averaged over 82 bins and three seconds; 5 percent of it is allowed
// for error, which gives a range, and the status has 2 dB either side of that
// for being taken at another moment and by other means. Lines are counted as
// they stand on the display: a direct line and the folded one 46 Hz off are one,
// and sidebands are none.
//
// NEVER ADDS. No line may come out stronger than with the stage off, to the
// 0.3 dB the measurement repeats to. That is asked as it stands with the
// excision off. With it on, the clipping that ends when the comb goes had also
// been taking from everything else, so even a perfect stage gives some lines
// back up to 1 dB more than the noise beside them. There a line may not
// come out stronger than the larger of the stage off and no comb at all. A
// recording has no copy without the comb, and is held to 1.5 dB over what the
// noise did.
//
// WHAT MUST SURVIVE. A CW tone and a voice-width signal between lines, a
// voice-width signal lying across a line, and a strong station beside one. Loss
// is against the same capture with no comb in it. Between lines nothing should
// be touched: 0.5 dB, the repeatability of the measurement with room. Across a
// line some of the signal looks like the comb: 1 dB. A signal may not come out
// much STRONGER either, which is comb left under it. The station's carrier is
// at the level of the broadcast one received on 1.53 MHz, 40 dB over the noise
// in one bin and 1.6 kHz from a line; here it is 350 Hz from one, and its
// sidebands, set 20 dB under it, lie across the line.
//
// NOT THIS COMB. At 590 and 600 MHz there is another grid, 29999.63 Hz apart,
// on which the stage locks. Its lines pulse together at 119.88 Hz, twice the
// NTSC field rate, not at the mains; their strengths and phases follow no order
// along the grid but repeat from pass to pass. That and its frequency, 12 ppm
// low where broadcast carriers read within 2 of true, suggest a video clock
// nearby rather than a transmitter. It is not proven, so it is treated as a
// transmission and left alone. What tells the two apart in the recordings,
// whatever the spacing, is the phase of neighbouring lines: its second
// difference is steady along the comb, mean resultant 0.92 to 1.00 in every
// band tried from 3.2 to 65.2 MHz, and not along the other, 0.10 to 0.32.
//
// NOT HERE. The same receiver shows humps 14 to 19 kHz wide about 298 kHz
// apart, from 0.5 to 10 MHz and 26 to 29 MHz: one wandering carrier repeated,
// not gated by the mains. The best prediction of one from nine others took
// 17 dB of hump to 11 dB, so there is no limit for them here. The detector
// called none of those catalogued below 10 MHz OFDM. Where it did say OFDM,
// around 14 MHz, it had taken a run of comb lines as one signal, whose 63.3 us
// repeat reads as a cyclic prefix, and that is judged: no track may sit on a
// line.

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

constexpr double kHalfSpacingHz = 15'789.4485;
constexpr double kBinHz = 36.62;

// The converter clock the comb folds about.
constexpr double kClockHz = 28'800'000.0;

// The outermost lines judged. The rest of the span is the receiver's edge.
constexpr double kJudgedHz = 1'170'000.0;
constexpr double kLineHalfWidthHz = 1'500.0;

// The most a line may gain with the stage on, dB; how well the power in a
// line's window is known, as a share of the noise in it; and how far the
// status may lie from the drop measured, dB. See the head of this file.
constexpr double kAddedDb = 0.3;
constexpr double kGainedDb = 1.5;  // in a recording with the excision on
constexpr double kUnsure = 0.05;
constexpr double kStatusDb = 2.0;

// Rms of the complex noise at full scale one, near the recordings'.
constexpr double kNoiseRms = 0.008;

constexpr std::size_t kPoints = 17;
using Profile = std::array<double, kPoints>;

// One of the two combs on the air. See FOLDED at the head of this file.
struct Comb {
    // dB over one bin's noise during the mains bursts, evenly spaced over the
    // span: lines on multiples of the spacing, and those halfway between.
    Profile full_db;
    Profile half_db;

    // The level between bursts against the level in them, at the two ends of
    // the span, and how far its phase has turned from the burst's, rad.
    double base_low_db;
    double base_high_db;
    double base_turn_low;
    double base_turn_high;

    // The step ahead of every other burst, against the burst.
    double step_db;

    // How far the lines are from being in step, rad per half-spacing squared.
    // Small makes the comb a train of sharp pulses, which the impulse excision
    // downstream of the comb stage cuts into.
    double phase_curve;
};

struct Band {
    const char* name;
    double center_hz;
    bool folds;
    double burst_ms;
    double wobble_rad;  // common to every line, rad per tone
    double mains_hz;
    Comb direct;
    Comb folded;
    double half_spacing_hz = kHalfSpacingHz;
    double half_drift_hz_per_s = 0.0;
};

constexpr Comb kNone{};

const std::array<Band, 7> kBands{{
    {"narrowest, 65.2 MHz through the tuner", 65.2e6, false, 2.0, 0.06, 60.015,
     {{11, 10, 15, 16, 14, 12, 4, 1, 7, 7, 2, 5, 7, 5, 3, 7, 8},
      {17, 20, 21, 23, 24, 24, 24, 24, 24, 24, 23, 22, 22, 21, 20, 19, 17},
      -0.4, -0.4, 0.0, -0.03, -0.4, 0.0002},
     kNone},
    {"narrowest on HF, 3.2 MHz", 3.2e6, true, 2.0, 0.07, 60.022,
     {{38, 39, 24, 14, 35, 38, 37, 35, 32, 29, 10, 32, 39, 41, 39, 37, 34},
      {13, 11, 6, 6, 20, 20, 13, 8, 18, 22, 22, 15, 4, 15, 20, 20, 18},
      -11.0, -11.0, -0.05, -0.05, -3.0, 0.0007},
     {{5, 8, 5, -13, -4, 4, 7, 7, 4, 1, 4, 8, 9, 7, 3, 1, 6},
      {7, 17, 18, 5, 0, 9, 16, 16, 12, -2, 12, 14, 12, 2, 1, 9, 10},
      0.0, -1.0, 0.0, 0.0, 0.0, 0.0001}},
    {"strongest, 7.15 MHz", 7.15e6, true, 1.9, 0.06, 60.013,
     {{40, 41, 42, 38, 40, 43, 46, 46, 45, 42, 43, 45, 47, 46, 41, 38, 39},
      {3, 24, 28, 27, 27, 26, 24, 16, 25, 31, 33, 32, 28, 25, 32, 35, 34},
      -12.0, -14.0, -0.08, -0.26, -4.0, 0.0001},
     {{11, 7, 12, 16, 20, 20, 18, 15, 18, 22, 22, 19, 15, 15, 18, 20, 20},
      {10, 13, 6, 6, 13, 14, 13, 12, 15, 15, 8, 9, 18, 21, 20, 16, 8},
      4.0, 5.0, 0.7, 0.5, 4.0, 0.0001}},
    {"middle, never locked, 10.125 MHz", 10.125e6, true, 1.6, 0.19, 60.016,
     {{36, 36, 33, 27, 27, 27, 32, 31, 27, 25, 29, 30, 28, 23, 19, 19, 16},
      {19, 23, 27, 27, 23, 13, 18, 24, 24, 19, 0, 16, 20, 18, 12, -1, -3},
      -13.5, -19.0, -0.44, -0.8, -4.0, 0.0001},
     {{20, 19, 18, 20, 22, 18, 21, 18, 18, 18, 19, 18, 15, 11, 12, 14, 13},
      {16, 16, 15, 12, 5, 7, 10, 12, 13, 10, 5, -1, 10, 13, 12, 9, -1},
      9.0, 0.0, 0.9, 1.7, 2.0, 0.0002}},
    {"width varying across the span, 11.2 MHz", 11.2e6, true, 1.6, 0.20, 59.986,
     {{24, 28, 31, 30, 28, 23, 22, 22, 17, 20, 19, 25, 30, 32, 29, 18, 25},
      {23, 17, 5, 18, 20, 18, 10, -8, 1, 13, 15, 15, 17, 19, 18, 17, 22},
      -16.0, -21.0, -0.35, -0.8, -7.0, 0.0001},
     {{22, 24, 24, 23, 19, 16, 16, 17, 16, 12, 6, -4, 4, 6, 10, 9, 13},
      {16, 14, 8, 8, 13, 14, 12, 8, 5, 10, 10, 8, 1, -1, 6, 6, 4},
      -1.0, -1.0, 0.0, 0.0, 2.0, 0.0002}},
    {"widest, never locked, 14.2 MHz", 14.2e6, true, 1.6, 0.20, 60.018,
     {{35, 20, 30, 36, 35, 32, 20, 21, 27, 27, 23, 23, 24, 22, 12, 19, 25},
      {30, 23, 26, 30, 30, 25, 18, 25, 27, 25, 17, 13, 23, 25, 23, 18, -4},
      -25.0, -9.0, -1.7, -2.95, -9.0, 0.0005},
     {{19, 23, 25, 26, 22, 6, 21, 24, 23, 23, 27, 28, 24, 13, 30, 34, 35},
      {17, 19, 16, -2, 18, 24, 25, 23, 12, 20, 26, 27, 24, 17, 24, 29, 29},
      -5.0, -21.0, 2.85, 2.2, -5.0, 0.0001}},
    // The 7.15 MHz comb from some other supply. See ANOTHER SPACING above.
    {"another spacing, drifting, 7.15 MHz", 7.15e6, true, 1.9, 0.06, 60.013,
     {{40, 41, 42, 38, 40, 43, 46, 46, 45, 42, 43, 45, 47, 46, 41, 38, 39},
      {3, 24, 28, 27, 27, 26, 24, 16, 25, 31, 33, 32, 28, 25, 32, 35, 34},
      -12.0, -14.0, -0.08, -0.26, -4.0, 0.0001},
     {{11, 7, 12, 16, 20, 20, 18, 15, 18, 22, 22, 19, 15, 15, 18, 20, 20},
      {10, 13, 6, 6, 13, 14, 13, 12, 15, 15, 8, 9, 18, 21, 20, 16, 8},
      4.0, 5.0, 0.7, 0.5, 4.0, 0.0001},
     20'618.8, 5.0e-5},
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
    double carrier_db;   // of a carrier at its middle, zero for none
};

constexpr std::array<Survivor, 4> kSurvivors{{
    {"CW between lines", -410'000.0, 5'000.0, 0.0, 16.0, 0.5, 0.0},
    {"voice width between lines", 260'000.0, 5'200.0, 2'700.0, 12.0, 0.5, 0.0},
    {"voice width across a line", 600'000.0, 600.0, 2'700.0, 12.0, 1.0, 0.0},
    {"strong station beside a line", -700'000.0, 350.0, 4'800.0, 20.0, 1.0, 40.0},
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

struct Line {
    double hz = 0.0;    // from the centre of the span
    bool whole = true;  // on a multiple of the whole spacing, not a half
};

// Where a comb's lines stand in the span: the multiples of half its spacing
// from 0 Hz and, where it folds, the clock less those multiples.
struct Grid {
    double center_hz = 0.0;
    double half_hz = kHalfSpacingHz;
    std::vector<Line> lines;

    explicit Grid(double center, double half = kHalfSpacingHz, bool folds = false)
        : center_hz(center), half_hz(half) {
        add_lines_through(direct_middle());
        // At the measured spacing a folded line lies in its direct
        // neighbour's window, and the two are judged as one.
        if (folds &&
            std::abs(std::remainder(folded_middle() - direct_middle(), half_hz)) > 1'000.0) {
            add_lines_through(folded_middle());
        }
    }
    // The even multiples whose lines are nearest the centre.
    [[nodiscard]] double direct_multiple() const {
        return 2.0 * std::round(center_hz / (2.0 * half_hz));
    }
    [[nodiscard]] double folded_multiple() const {
        return 2.0 * std::round((kClockHz - center_hz) / (2.0 * half_hz));
    }
    [[nodiscard]] double direct_middle() const { return direct_multiple() * half_hz - center_hz; }
    [[nodiscard]] double folded_middle() const {
        return kClockHz - folded_multiple() * half_hz - center_hz;
    }
    // The direct line on a whole multiple nearest an offset.
    [[nodiscard]] double line_near(double offset_hz) const {
        const double spacing = 2.0 * half_hz;
        return direct_middle() + spacing * std::round((offset_hz - direct_middle()) / spacing);
    }

private:
    void add_lines_through(double middle_hz) {
        const auto first =
            static_cast<std::int32_t>(std::ceil((-0.499 * kRateHz - middle_hz) / half_hz));
        const auto last =
            static_cast<std::int32_t>(std::floor((0.499 * kRateHz - middle_hz) / half_hz));
        for (std::int32_t k = first; k <= last; ++k) {
            lines.push_back({middle_hz + static_cast<double>(k) * half_hz, k % 2 == 0});
        }
    }
};

[[nodiscard]] bool among(double hz, std::span<const double> lines) {
    return std::ranges::any_of(lines, [hz](double line) { return std::abs(line - hz) < 1.0; });
}

[[nodiscard]] double survivor_hz(const Survivor& s, const Grid& grid) {
    return grid.line_near(s.near_hz) + s.from_line_hz;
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
            if (s.carrier_db > 0.0) {
                parts.push_back({center, tone_amplitude(s.carrier_db), 0.3});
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

// One period of the comb, the inverse of half its spacing, in each of its two
// states. Every line is a harmonic of that period, so the comb is these two
// waveforms repeated and weighted by the mains cycle.
constexpr std::size_t kTable = 16'384;

struct States {
    std::vector<std::complex<float>> burst;
    std::vector<std::complex<float>> base;
};

// A line's amplitude and phase in the two states.
struct Strength {
    std::complex<double> burst;
    std::complex<double> base;
};

// `strength_of(k, place)` for each harmonic k in the span, counted from the one
// at `middle_hz`, and its place across the span from zero to one.
template <typename StrengthOf>
[[nodiscard]] States render_states(double middle_hz, double half_hz, StrengthOf&& strength_of) {
    std::vector<std::complex<double>> burst(kTable);
    std::vector<std::complex<double>> base(kTable);
    const auto first =
        static_cast<std::int32_t>(std::ceil((-0.499 * kRateHz - middle_hz) / half_hz));
    const auto last =
        static_cast<std::int32_t>(std::floor((0.499 * kRateHz - middle_hz) / half_hz));
    for (std::int32_t k = first; k <= last; ++k) {
        const double hz = middle_hz + static_cast<double>(k) * half_hz;
        const auto [a, b] = strength_of(k, (hz + kRateHz / 2.0) / kRateHz);
        for (std::size_t i = 0; i < kTable; ++i) {
            const auto turns = static_cast<std::int64_t>(k) * static_cast<std::int64_t>(i);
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

// The two states' weights at one moment, and the phase every line shares.
struct Envelope {
    double burst = 0.0;
    double base = 0.0;
    double wobble = 0.0;
};

// Puts one comb on the air. `folded` picks the lines at the clock less the
// multiples, which move the other way when the spacing drifts.
template <typename EnvelopeAt>
void add_lines(Samples& out, const States& states, const Grid& grid, bool folded,
               double half_drift, EnvelopeAt&& envelope_at) {
    const double multiple = folded ? -grid.folded_multiple() : grid.direct_multiple();
    const double fixed_hz = (folded ? kClockHz : 0.0) - grid.center_hz;

    // The envelope and the wobble are set every 48 samples, 20 us, which is
    // fine against a 0.3 ms edge.
    constexpr std::size_t kStride = 48;
    for (std::size_t start = 0; start < out.size(); start += kStride) {
        const double t = static_cast<double>(start) / kRateHz;
        const Envelope envelope = envelope_at(t);
        const auto w_burst = static_cast<float>(envelope.burst);
        const auto w_base = static_cast<float>(envelope.base);

        const double half_hz = grid.half_hz + half_drift * t;
        const double period = (grid.half_hz + 0.5 * half_drift * t) * t;
        const double cycles = multiple * period + fixed_hz * t;
        std::complex<double> phasor =
            std::polar(1.0, 2.0 * kPi * (cycles - std::floor(cycles)) + envelope.wobble);
        const std::complex<double> turn =
            std::polar(1.0, 2.0 * kPi * (multiple * half_hz + fixed_hz) / kRateHz);

        double x = (period - std::floor(period)) * static_cast<double>(kTable);
        const double advance = half_hz / kRateHz * static_cast<double>(kTable);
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

void add_one_comb(Samples& out, const Band& band, bool folded, const Grid& grid) {
    const Comb& comb = folded ? band.folded : band.direct;
    const States states = render_states(
        folded ? grid.folded_middle() : grid.direct_middle(), grid.half_hz,
        [&comb](std::int32_t n, double place) {
            const bool whole = n % 2 == 0;
            const double level = at(whole ? comb.full_db : comb.half_db, place);
            const double k = n;
            // A delay, and a little curvature: neighbouring lines' phases are
            // related, as measured, so the comb is a pulse train.
            const double phase = -0.3 * k + comb.phase_curve * k * k + (whole ? 0.0 : 1.1);
            const double under =
                comb.base_low_db + (comb.base_high_db - comb.base_low_db) * place;
            const double turn =
                comb.base_turn_low + (comb.base_turn_high - comb.base_turn_low) * place;
            const std::complex<double> a = std::polar(tone_amplitude(level), phase);
            return Strength{a, a * std::polar(std::sqrt(from_db(under)), -turn)};
        });

    constexpr double kEdgeMs = 0.3;
    constexpr double kFirstMs = 1.5;
    constexpr double kStepMs = 2.5;
    const double cycle_ms = 1000.0 / band.mains_hz;
    const double second_ms = kFirstMs + cycle_ms / 2.0;
    const double step_level = std::sqrt(from_db(comb.step_db));

    // Bursts differ from one another by a few percent.
    std::mt19937_64 random(0x4255525354ULL);
    std::normal_distribution<double> jitter(1.0, 0.04);
    std::vector<double> strength(static_cast<std::size_t>(kSeconds * 130.0) + 4);
    for (double& s : strength) {
        s = jitter(random);
    }

    add_lines(out, states, grid, folded, band.half_drift_hz_per_s, [&](double t) {
        const double mains = t * band.mains_hz;
        const double cycle = std::floor(mains);
        const double ms = (mains - cycle) * cycle_ms;
        const auto index = static_cast<std::size_t>(cycle) * 2;
        const double burst =
            gate(ms, kFirstMs, kFirstMs + band.burst_ms, kEdgeMs) * strength[index] +
            gate(ms, second_ms, second_ms + band.burst_ms, kEdgeMs) * strength[index + 1];
        const double step = gate(ms, second_ms - kStepMs, second_ms, kEdgeMs) * step_level;
        const double wobble =
            band.wobble_rad * (std::sin(2.0 * kPi * 9.25 * t) + std::sin(2.0 * kPi * 50.75 * t));
        return Envelope{burst + step, std::max(0.0, 1.0 - burst - step), wobble};
    });
}

void add_comb(Samples& out, const Band& band, const Grid& grid) {
    add_one_comb(out, band, false, grid);
    if (band.folds) {
        add_one_comb(out, band, true, grid);
    }
}

// The other grid. See NOT THIS COMB at the head of this file.
constexpr double kOtherCenterHz = 600.0e6;
constexpr double kOtherSpacingHz = 29'999.63;
constexpr double kOtherPulseHz = 120'000.0 / 1'001.0;

// Each of its lines at 600 MHz, low to high: power over one bin's noise, dB.
constexpr std::array<double, 78> kOtherLevels{
    19, 20, 28, 30, 27, 21, 25, 31, 30, 26, 22, 30, 32, 30, 24, 22, 30, 31, 29, 12,
    25, 32, 32, 26, 9,  28, 30, 29, 24, 25, 29, 31, 29, 23, 21, 24, 25, 24, 25, 26,
    25, 26, 12, 20, 23, 23, 21, 25, 24, 25, 25, 24, 25, 26, 24, 12, 19, 29, 28, 26,
    24, 23, 19, 17, 21, 23, 22, 22, 24, 23, 20, 13, 14, 19, 22, 23, 21, 22};

void add_other_grid(Samples& out, const Grid& grid) {
    const double middle_hz = grid.direct_middle();
    // One pulse 0.4 ms long in 8.34, seven times the power between: 1.1 dB of
    // the mean. The phases follow no order from line to line.
    constexpr double kPulseMs = 0.4;
    std::mt19937_64 random(0x4F54484552ULL);
    std::uniform_real_distribution<double> phase(0.0, 2.0 * kPi);
    const States states =
        render_states(middle_hz, grid.half_hz, [&](std::int32_t k, double) {
            const std::int32_t line = k + static_cast<std::int32_t>(kOtherLevels.size() / 2) - 1;
            const double angle = phase(random);
            if (line < 0 || line >= static_cast<std::int32_t>(kOtherLevels.size())) {
                return Strength{};
            }
            const double level = kOtherLevels[static_cast<std::size_t>(line)] - 1.1;
            const auto a = std::polar(tone_amplitude(level), angle);
            return Strength{a * std::sqrt(7.0), a};
        });
    add_lines(out, states, grid, false, 0.0, [](double t) {
        const double turns = t * kOtherPulseHz;
        const double ms = (turns - std::floor(turns)) * 1000.0 / kOtherPulseHz;
        const double pulse = gate(ms, 4.0, 4.0 + kPulseMs, 0.1);
        return Envelope{pulse, 1.0 - pulse, 0.0};
    });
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
                              bool with_detector, bool excise = true) {
    engine::EngineConfig config;
    config.impulse_excision = excise;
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
    bool whole = true;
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
                                 std::span<const double> skip) {
    Reading out;
    std::vector<double> quiet;
    for (const auto& [hz, whole] : grid.lines) {
        if (std::abs(hz) > kJudgedHz || among(hz, skip)) {
            continue;
        }
        const double noise = view.noise_beside(hz);
        const double low = hz - kLineHalfWidthHz;
        const double high = hz + kLineHalfWidthHz;
        const auto [from, to] = view.bins(low, high);
        LineReading line;
        line.whole = whole;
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
        if (parity < 0 || line.whole == (parity == 0)) {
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
    for (const Line& line : grid.lines) {
        const double hz = line.hz;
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

// Tracks whose band holds a line, but for the lines `skip` names and for a track
// that reaches past the outermost line judged: its power can be that of a line
// out there. In the scene with another spacing it is. The stage leaves a line at
// +1196.15 kHz, and the track that begins with it is 164 kHz wide at 6.1 dB, over
// a 6 dB threshold. Until the detector took the top half channel at its true
// frequency, nothing in it was near any line of the grid.
[[nodiscard]] std::size_t tracks_on_lines(const View& view, const Grid& grid,
                                          std::span<const double> skip) {
    std::size_t count = 0;
    for (const detect::Track& track : view.tracks) {
        const auto center = static_cast<double>(track.center);
        const double half = std::max(static_cast<double>(track.bandwidth) / 2.0, 200.0);
        if (std::abs(center) + half > kJudgedHz) {
            continue;
        }
        bool on_line = false;
        bool excused = false;
        for (const Line& line : grid.lines) {
            if (std::abs(line.hz - center) <= half) {
                on_line = true;
                excused = excused || among(line.hz, skip);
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
    const double line = grid.line_near(s.near_hz);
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
                   std::span<const double> skip) {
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

[[nodiscard]] double line_power(const View& view, double hz) {
    return view.sum(hz - kLineHalfWidthHz, hz + kLineHalfWidthHz);
}

// What the stage did in absolute terms to the power within 1.5 kHz of each
// line, dB, over every line judged or not.
struct Change {
    double least = 0.0;
    double median = 0.0;
    double most = 0.0;
};

[[nodiscard]] Change line_change(const View& off, const View& on, const Grid& grid) {
    std::vector<double> change;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) <= kJudgedHz) {
            change.push_back(to_db(line_power(on, line.hz) / line_power(off, line.hz)));
        }
    }
    REQUIRE_FALSE(change.empty());
    std::ranges::sort(change);
    return {change.front(), change[change.size() / 2], change.back()};
}

// The most any line stands over both the stage off and no comb at all, dB.
[[nodiscard]] double most_over_either(const View& off, const View& clean, const View& on,
                                      const Grid& grid) {
    double most = -100.0;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) <= kJudgedHz) {
            const double allowed = std::max(line_power(off, line.hz), line_power(clean, line.hz));
            most = std::max(most, to_db(line_power(on, line.hz) / allowed));
        }
    }
    return most;
}

// The most any line gained over what the noise beside it did, dB: for a
// recording with the impulse excision on, which has no copy without the comb.
// See NEVER ADDS at the head of this file.
[[nodiscard]] double most_gained(const View& off, const View& on, const Grid& grid) {
    double most = -100.0;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) <= kJudgedHz) {
            most = std::max(most, to_db(line_power(on, line.hz) / line_power(off, line.hz)) -
                                      to_db(on.noise_beside(line.hz) / off.noise_beside(line.hz)));
        }
    }
    return most;
}

void print_change(const char* label, const View& off, const View& on, const Grid& grid) {
    std::vector<double> noise;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) <= kJudgedHz) {
            noise.push_back(to_db(on.noise_beside(line.hz) / off.noise_beside(line.hz)));
        }
    }
    std::ranges::sort(noise);
    const Change change = line_change(off, on, grid);
    std::printf("  %s changed line power by %+.2f / %+.2f / %+.2f dB (least / median / most), "
                "the noise beside by %+.1f dB (median)\n",
                label, change.least, change.median, change.most, noise[noise.size() / 2]);
}

// What the stage took off the comb, against the same scene without one. See
// THE STATUS at the head of this file.
struct Removed {
    double least_db = 0.0;
    double most_db = 0.0;
    std::size_t lines_down = 0;
};

// `noise_of(hz)` is what a line's window holds without the comb.
template <typename NoiseOf>
[[nodiscard]] Removed measure_removed(NoiseOf&& noise_of, const View& off, const View& on,
                                      const Grid& grid, std::span<const double> skip) {
    double was = 0.0;
    double left = 0.0;
    double unsure = 0.0;
    Removed out;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) > kJudgedHz || among(line.hz, skip)) {
            continue;
        }
        const double noise = noise_of(line.hz);
        const double line_was = line_power(off, line.hz) - noise;
        const double line_left = line_power(on, line.hz) - noise;
        was += line_was;
        left += line_left;
        unsure += kUnsure * noise;
        // It stood 1 dB over the noise, and three quarters of it went.
        if (line_was > 0.26 * noise && line_left < 0.25 * line_was) {
            ++out.lines_down;
        }
    }
    out.least_db = to_db(was / (std::max(left, 0.0) + unsure));
    out.most_db = left > unsure ? to_db(was / (left - unsure)) : 100.0;
    return out;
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

TEST_CASE("the comb measured on the air is gone from the display once locked",
          "[gpu][engine][comb][combbands]") {
    REVENANT_NEEDS_GPU();
    const auto index = GENERATE(range(std::size_t{0}, kBands.size()));
    const Band& band = kBands[index];
    INFO("band: " << band.name);

    const Grid grid(band.center_hz, band.half_spacing_hz, band.folds);
    static const Samples noise = render_noise();
    // Lines with a survivor on them, or so near that it is in the noise read
    // beside them, are judged by the survivor instead.
    std::vector<double> covered;
    for (const Survivor& s : kSurvivors) {
        for (const Line& line : grid.lines) {
            if (std::abs(line.hz - survivor_hz(s, grid)) < s.width_hz / 2.0 + 2'500.0) {
                covered.push_back(line.hz);
            }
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
    // Again without the impulse excision: the stage and nothing else.
    const View bare_off = run_engine(capture.uri, false, kMeasureFrom, false, false);
    const View bare_on = run_engine(capture.uri + "&pace=1", true, kMeasureFrom, false, false);

    const Reading before = read_lines(off, grid, covered);
    const Reading after = read_lines(on, grid, covered);
    const Reading nothing = read_lines(clean, grid, covered);

    std::printf("\n%s\n", band.name);
    print_reading(" no comb", clean, nothing, grid, covered);
    print_reading(" stage off", off, before, grid, covered);
    print_reading(" stage on", on, after, grid, covered);
    print_change("stage", off, on, grid);
    print_status(on);
    print_change("without the excision, stage", bare_off, bare_on, grid);
    print_status(bare_on);

    // The scene is what it says: the comb plain with the stage off, and
    // nothing at the lines without one.
    REQUIRE(spread_of(before, &LineReading::peak_db, -1).most > 8.0);
    REQUIRE(spread_of(nothing, &LineReading::excess_db, -1).worst < 0.5);
    REQUIRE(spread_of(nothing, &LineReading::peak_db, -1).worst < 1.0);
    REQUIRE(tracks_on_lines(clean, grid, covered) == 0);

    // A stage that took the comb out whole would hand over the clean capture,
    // so that must pass the limit on added power.
    std::printf("  a perfect stage: most gained over the noise %+.2f dB, without the excision "
                "%+.2f dB\n",
                most_gained(off, clean, grid), line_change(bare_off, clean, grid).most);
    REQUIRE(line_change(bare_off, clean, grid).most < kAddedDb);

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

    // The stage takes power out and never puts any in.
    CHECK(most_over_either(off, clean, on, grid) < kAddedDb);
    CHECK(line_change(bare_off, bare_on, grid).most < kAddedDb);

    // It says what it did.
    const dsp::CombStatus& said = bare_on.comb.status;
    const Removed removed =
        measure_removed([&clean](double hz) { return line_power(clean, hz); }, bare_off, bare_on,
                        grid, covered);
    std::printf("  measured: comb down %.1f to %.1f dB, %zu lines down, %zu in the span\n",
                removed.least_db, removed.most_db, removed.lines_down, grid.lines.size());
    CHECK(said.suppression_db > removed.least_db - kStatusDb);
    CHECK(said.suppression_db < removed.most_db + kStatusDb);
    CHECK(said.lines_cancelled <= grid.lines.size());
    CHECK(said.lines_cancelled >= 0.9 * static_cast<double>(removed.lines_down));
    for (const dsp::CombStatus& status : {on.comb.status, said}) {
        if (status.lock == dsp::CombLock::kLocked) {
            CHECK(status.lines_cancelled > 0);
            CHECK(status.suppression_db > 0.0F);
        }
    }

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
    const Change change = line_change(off, on, grid);
    CHECK(change.most < kAddedDb);
    CHECK(change.least > -kAddedDb);
}

// A regular grid of lines from something else. The stage must not touch it.
TEST_CASE("the comb stage leaves a grid that is not the comb alone",
          "[gpu][engine][comb][combbands]") {
    REVENANT_NEEDS_GPU();
    const Grid grid(kOtherCenterHz, kOtherSpacingHz);
    Samples samples = render_noise();
    add_other_grid(samples, grid);
    const Capture capture(samples, grid.center_hz);
    const View off = run_engine(capture.uri, false, kMeasureFrom, false);
    const View on = run_engine(capture.uri + "&pace=1", true, kMeasureFrom, false);
    const Reading before = read_lines(off, grid, {});
    std::printf("\na grid that is not the comb\n");
    print_reading(" stage off", off, before, grid, {});
    print_change("stage", off, on, grid);
    print_status(on);
    REQUIRE(spread_of(before, &LineReading::peak_db, -1).median > 8.0);
    CHECK(on.comb.status.lock != dsp::CombLock::kLocked);
    const Change change = line_change(off, on, grid);
    CHECK(change.most < kAddedDb);
    CHECK(change.least > -kAddedDb);
}

// THE RECORDINGS. The synthetic is only as good as its likeness to the air,
// and it does not show the worst the stage has done. REVENANT_COMB_RECORDINGS
// names the folder the takes are in. Unset, this skips; set, a missing take is
// a failure. Hidden, so a plain run does not meet it.
//
// The impulse excision is off, so that a change in a line is the stage's doing
// and the residual compares with the offline figures, which had none. The two
// takes the stage has done worst on are also run as the program runs, with it
// on, for added power alone.
//
// The status may understate here, where no copy without the comb exists to
// measure against. It may not claim more than 3 dB over the drop measured, nor
// more lines than there are.
//
// LIMITS. Held out, the offline subtraction left 0.24 to 0.62 dB of excess at
// a band's median line and 0.5 to 1.1 dB at its ninetieth percentile. Here 1.0
// and 1.5 dB.
//
// STATIONS. A line is left out of the residual when the spectrum with the
// stage off shows either of these round it:
//   beside    the 1.5 to 3.5 kHz on one side stands 1 dB over the noise, where
//             the comb has next to nothing.
//   lopsided  a bin 150 to 1500 Hz away stands 10 dB over the noise and 10 dB
//             over the bin as far off on the other side. The comb's sidebands
//             come in pairs and a station's carrier does not.
// No more than a quarter of the lines may go that way, and every line, station
// or not, is held to gaining no power.
struct Take {
    const char* pass;
    const char* hz;
    bool comb;
    int replays;
    bool excised_too;
};

constexpr std::array<Take, 8> kTakes{{
    // These two have come out 30 dB worse in one replay and not in the next.
    {"long1", "3200000", true, 3, true},
    {"long2", "5350000", true, 3, true},
    {"long1", "3750000", true, 1, false},
    {"long1", "7150000", true, 1, false},
    {"long1", "10125000", true, 1, false},
    {"long1", "14200000", true, 1, false},
    {"long1", "65200000", true, 1, false},
    {"long1", "600000000", false, 1, false},
}};

[[nodiscard]] std::filesystem::path find_take(const std::filesystem::path& root,
                                              const Take& take) {
    std::error_code error;
    std::filesystem::recursive_directory_iterator entry(root / take.pass / take.hz, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && entry != end) {
        if (entry->path().extension() == ".sigmf-data") {
            return entry->path();
        }
        entry.increment(error);
    }
    return {};
}

[[nodiscard]] bool holds_station(const View& off, double hz) {
    const double noise = off.noise_beside(hz);
    for (const double low : {hz - 3'500.0, hz + 1'500.0}) {
        const auto [from, to] = off.bins(low, low + 2'000.0);
        const double mean = off.sum(low, low + 2'000.0) / static_cast<double>(to - from);
        if (mean > from_db(1.0) * noise) {
            return true;
        }
    }
    for (double away = 150.0; away <= 1'500.0; away += off.bin_width_hz) {
        const double above = off.mean[static_cast<std::size_t>(off.bin(hz + away))];
        const double below = off.mean[static_cast<std::size_t>(off.bin(hz - away))];
        const double more = std::max(above, below);
        if (more > 10.0 * noise && more > 10.0 * std::min(above, below)) {
            return true;
        }
    }
    return false;
}

TEST_CASE("the comb stage on what was recorded", "[.][gpu][engine][combrecordings]") {
    REVENANT_NEEDS_GPU();
    const char* root = std::getenv("REVENANT_COMB_RECORDINGS");
    if (root == nullptr) {
        SKIP("set REVENANT_COMB_RECORDINGS to the folder holding the takes");
    }
    const auto index = GENERATE(range(std::size_t{0}, kTakes.size()));
    const Take& take = kTakes[index];
    INFO("take: " << take.pass << "/" << take.hz);
    const std::filesystem::path path = find_take(root, take);
    REQUIRE_FALSE(path.empty());

    // The takes run thirty seconds; the second half is measured.
    constexpr double kFrom = 15.0;
    const Grid grid(std::strtod(take.hz, nullptr), take.comb ? kHalfSpacingHz : kOtherSpacingHz);
    const std::string uri = "file:///" + path.generic_string();
    const View off = run_engine(uri, false, kFrom, false, false);
    std::vector<double> stations;
    std::size_t judged = 0;
    for (const Line& line : grid.lines) {
        if (std::abs(line.hz) <= kJudgedHz) {
            ++judged;
            if (take.comb && holds_station(off, line.hz)) {
                stations.push_back(line.hz);
            }
        }
    }
    std::printf("\n%s/%s: %zu of %zu lines hold stations\n", take.pass, take.hz, stations.size(),
                judged);
    print_reading(" stage off", off, read_lines(off, grid, stations), grid, stations);
    CHECK(stations.size() * 4 <= judged);

    for (int replay = 1; replay <= take.replays; ++replay) {
        INFO("replay " << replay);
        const View on = run_engine(uri + "?pace=1", true, kFrom, false, false);
        const Reading after = read_lines(on, grid, stations);
        print_reading(" stage on", on, after, grid, stations);
        print_change("stage", off, on, grid);
        print_status(on);
        const Change change = line_change(off, on, grid);
        CHECK(change.most < kAddedDb);
        if (!take.comb) {
            CHECK(on.comb.status.lock != dsp::CombLock::kLocked);
            CHECK(change.least > -kAddedDb);
            continue;
        }
        CHECK(on.comb.status.lock == dsp::CombLock::kLocked);
        std::vector<double> excess;
        for (const LineReading& line : after.lines) {
            excess.push_back(line.excess_db);
        }
        std::ranges::sort(excess);
        const double median = excess[excess.size() / 2];
        const double ninetieth =
            excess[static_cast<std::size_t>(0.9 * static_cast<double>(excess.size() - 1))];
        std::printf("  residual %.2f dB at the median line, %.2f at the ninetieth percentile\n",
                    median, ninetieth);
        CHECK(median < 1.0);
        CHECK(ninetieth < 1.5);

        const Removed removed = measure_removed(
            [&off](double hz) {
                const auto [from, to] = off.bins(hz - kLineHalfWidthHz, hz + kLineHalfWidthHz);
                return off.noise_beside(hz) * static_cast<double>(to - from);
            },
            off, on, grid, stations);
        std::printf("  measured: comb down %.1f to %.1f dB\n", removed.least_db, removed.most_db);
        CHECK(on.comb.status.suppression_db < removed.most_db + 3.0);
        CHECK(on.comb.status.lines_cancelled <= grid.lines.size());
    }

    if (take.excised_too) {
        const View excised_off = run_engine(uri, false, kFrom, false);
        const View excised_on = run_engine(uri + "?pace=1", true, kFrom, false);
        print_change("with the excision, stage", excised_off, excised_on, grid);
        print_status(excised_on);
        CHECK(most_gained(excised_off, excised_on, grid) < kGainedDb);
    }
}
