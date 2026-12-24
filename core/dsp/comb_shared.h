// The comb stage's canceller: a comb whose lines share a few waveforms, taken
// out line by line, each predicted from the others.
//
// WHY NOT TONES. core/dsp/comb_cancel.h models a comb as steady tones, each
// with mains sidebands at a tracked ripple frequency. The comb a real antenna
// picks up on HF is switched on and off by the mains 120 times a second, with
// edges near 0.3 ms, so a line is hundreds of hertz wide. Its sidebands were
// noise to that tracker, which then could not lock, or their spacing was lost
// and the sideband slots landed on one another and put power in. That tracker
// still holds the spurs, which are steady tones; combs come here.
//
// THE MODEL. Line k sits at c + k d. Mixed to zero and filtered to a narrow
// channel, line n is
//
//     z_n(t) = sum over r of A[n][r] w_r(t)  +  its own noise and stations
//
// with a handful of waveforms w_r common to every line. The supply's bursts,
// the level between them, the wobble all lines share, and the same comb folded
// about the converter's clock when it falls in the same channels are each a
// waveform or two; none has to be named. A and each line's own power s2[n] are
// a factor analysis of the channels' covariance, kept with one time constant.
//
// EACH LINE FROM THE OTHERS. What is subtracted from line n is the estimate of
// A[n] w(t) from every line but n. A signal that only line n carries cannot
// enter it, so it is not taken out, and a station on one line cannot become a
// waveform: the model holds it as that line's own power. The waveforms come
// from the very block being cleaned, not from a prediction, so a burst that
// differs from the last one is still followed.
//
// THE STAGE CHECKS ITSELF. The predict kernel measures each line's power with
// and without the subtraction, on the block at hand, and subtracts nothing
// from a line it would not lower. That holds whatever the host's model is
// doing: acquiring, after a gain change, across dropped samples or losing the
// comb.
//
// WHAT COUNTS AS A COMB. A regular grid of lines is not enough; transmissions
// make those too. A grid is cancelled when its lines are all of one source and
// either
//
//   a harmonic series of a switching supply: the phases of neighbouring lines
//   run in order (their second difference is steady), AND the lines stand on
//   multiples of the spacing counted from 0 Hz on the air. A supply's harmonics
//   must do both. A pulse train with its own carrier is in order but stands
//   anywhere. An image of such a comb, folded about some clock in the receiver,
//   is off the multiples but has the comb's own spacing to the millihertz, and
//   is taken when the comb it copies has been;
//
//   or bare steady carriers whose spacing is moving, each in proportion to its
//   place, as an unregulated supply's does and separate transmitters cannot.
//
// Anything else is left alone. Broadcast carriers stand on multiples of 9 or
// 10 kHz, and many are locked to one time standard, so a quiet band of them is
// bare steady tones on an exact grid: standing on the multiples is not enough,
// and neither is being bare.
//
// The multiples are counted on the receiver's own scale, uncorrected: its
// synthesiser and its sample clock run from one crystal, so an error in that
// scales the spacing and the centre alike and the lines stay on multiples.
//
// THE PASSES, per block, in place on the ring (core/shaders/comb_*.comp):
//
//   channels   z[n][j] = sum over m of h[m] x[jH + m] conj(tone_n(jH + m))
//   waveforms  u[r][j] = sum over n of W[r][n] z[n][j]
//   predict    y[n][j] = sum over r of B[n][r] u[r][j] - own[n] z[n][j],
//              and all of y[n] zero unless that lowers the line's power
//   resynth    x[i] -= sum over n of tone_n(i) sum over j of g[i - jH] y[n][j]
//
// LAG. Frame j reads T = 16 H samples from jH and is subtracted from samples
// at or after jH, so the last T samples of the ring wait for the next block:
// 1.7 ms at 2.4 MS/s. The samples a later frame reads have not been touched. A
// second comb is a second run of the passes over what the first has finished,
// and waits as long again.
//
// PROVENANCE, per docs/clean-room.md: this project's own design from textbook
// parts (factor analysis by expectation maximisation, a windowed-sinc filter
// bank, an alpha-beta-gamma tracker). No other program's source was read.

#pragma once

#include <complex>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/dsp/comb_cancel.h"
#include "core/dsp/types.h"
#include "core/error.h"

namespace revenant::dsp {

// The most lines one comb has channels for, and the most waveforms.
inline constexpr std::uint32_t kCombGridLines = 384;
inline constexpr std::uint32_t kCombWaveforms = 8;

// The most combs cancelled at once, each its own run of the passes: a direct
// comb and its folded copy, twice.
inline constexpr std::uint32_t kCombGrids = 4;

// Hops per filter length: how many frames a sample is rebuilt from.
inline constexpr std::uint32_t kCombFrameSpan = 16;

// The channel filter for a rate and a line spacing. The filter is flat to
// 0.228 of the frame rate and gone by 0.454 of it, so at 2.4 MS/s a line's
// channel is good to 2.1 kHz either side and blind past 4.3 kHz.
struct CombFilter {
    std::uint32_t hop = 0;  // a power of two
    std::vector<float> analysis;   // kCombFrameSpan * hop taps, unit sum
    std::vector<float> synthesis;  // the same shape, hop times as tall

    [[nodiscard]] std::uint32_t taps() const { return static_cast<std::uint32_t>(analysis.size()); }
};

// The hop for a rate and spacing, or zero when the lines stand too close for
// channels wide enough to hold them.
[[nodiscard]] std::uint32_t comb_hop(SampleRate rate, double spacing_hz);
[[nodiscard]] CombFilter design_comb_filter(std::uint32_t hop);

// Every hop comb_hop can return at a rate, finest first; empty when none.
[[nodiscard]] std::vector<std::uint32_t> comb_hops(SampleRate rate);

// ---------------------------------------------------------------------------
// The kernels' contract
// ---------------------------------------------------------------------------

// A line's oscillator at the dispatch's first sample, std430.
struct CombTone {
    std::uint32_t phase0 = 0;
    std::uint32_t step = 0;
};
static_assert(sizeof(CombTone) == 2 * sizeof(std::uint32_t));

// Push constants of all four kernels, nine packed words.
struct CombGridParams {
    std::uint32_t ring_mask = 0;
    std::uint32_t first = 0;       // ring slot of the first frame's first sample
    std::uint32_t frames = 0;
    std::uint32_t lines = 0;
    std::uint32_t hop_log2 = 0;
    std::uint32_t waveforms = 0;
    std::uint32_t frame_first = 0;  // slot of the first frame in the predicted ring
    std::uint32_t frame_mask = 0;   // that ring's frames per line, less one
    std::uint32_t history = 0;      // frames before the first that it holds
};
static_assert(sizeof(CombGridParams) == 9 * sizeof(std::uint32_t),
              "CombGridParams must be nine packed 32-bit words to alias the kernels' push "
              "constant block");

[[nodiscard]] Status validate(const CombGridParams& params);

// The twins, bit for bit. Buffer layouts, all line-major or waveform-major:
//
//   channels  [n * frames + j]
//   weights   gather [r * lines + n] for r < waveforms, then from
//             waveforms * lines: spread [n * waveforms + r], then from
//             2 * waveforms * lines: own [n] in the real part
//   shared    [r * frames + j]
//   predicted [n * (frame_mask + 1) + ((frame_first + j) & frame_mask)]
//   powers    [n] = (before, after)
[[nodiscard]] Status reference_comb_channels(const CombGridParams& params, ConstComplexSpan ring,
                                             std::span<const CombTone> tones,
                                             ConstComplexSpan table, ConstRealSpan analysis,
                                             ComplexSpan channels);
[[nodiscard]] Status reference_comb_waveforms(const CombGridParams& params,
                                              ConstComplexSpan channels, ConstComplexSpan weights,
                                              ComplexSpan shared);
[[nodiscard]] Status reference_comb_predict(const CombGridParams& params,
                                            ConstComplexSpan channels, ConstComplexSpan weights,
                                            ConstComplexSpan shared, ComplexSpan predicted,
                                            ComplexSpan powers);
[[nodiscard]] Status reference_comb_resynth(const CombGridParams& params, ConstComplexSpan ring,
                                            std::span<const CombTone> tones,
                                            ConstComplexSpan table, ConstRealSpan synthesis,
                                            ConstComplexSpan predicted, ComplexSpan cleaned);

// ---------------------------------------------------------------------------
// The factor model
// ---------------------------------------------------------------------------

// Everything the kernels need of the model, in the layout above.
struct CombWeights {
    std::uint32_t lines = 0;
    std::uint32_t waveforms = 0;
    std::vector<Complex32> values;
};

class CombFactorModel {
public:
    // Starts from channels X, lines by frames, line-major.
    void start(std::span<const Complex32> x, std::uint32_t lines, std::uint32_t frames);
    // Folds more channels in, weighted against what is held, and refits.
    void update(std::span<const Complex32> x, std::uint32_t frames, float weight);

    // How far the lines have stepped out of time with the model, in cycles a
    // line, when a step explains them: samples were lost.
    [[nodiscard]] std::optional<double> slipped(std::span<const Complex32> x,
                                                std::uint32_t frames) const;

    [[nodiscard]] CombWeights weights() const;
    // Each line from the others, on the host: x and y lines by frames.
    static void predict(const CombWeights& weights, std::span<const Complex32> x,
                        std::uint32_t frames, std::span<Complex32> y);

    [[nodiscard]] std::uint32_t lines() const { return lines_; }
    [[nodiscard]] std::uint32_t waveforms() const { return waveforms_; }
    // A line's own power, and its share of the common waveforms' power.
    [[nodiscard]] double own_power(std::uint32_t line) const { return own_[line]; }
    [[nodiscard]] double shared_power(std::uint32_t line) const;
    [[nodiscard]] std::complex<double> covariance(std::uint32_t a, std::uint32_t b) const;

private:
    void accumulate(std::span<const Complex32> x, std::uint32_t frames, float keep, float take);
    void refit(int rounds);

    std::uint32_t lines_ = 0;
    std::uint32_t waveforms_ = 0;
    std::vector<float> cov_re_;  // full, lines by lines
    std::vector<float> cov_im_;
    std::vector<std::complex<double>> loads_;  // lines by waveforms
    std::vector<double> own_;
    std::vector<float> scratch_;
};

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------

struct CombIdentity {
    // Mean resultant of the phase's second difference along the lines, zero to
    // one, the better of neighbours and next neighbours, and over how many.
    double order = 0.0;
    std::uint32_t order_count = 0;
    // Distance of the comb's middle frequency from the nearest multiple of the
    // spacing, Hz. Negative: unknown.
    double from_zero_hz = -1.0;
    // The spacing is that of a harmonic series already being cancelled.
    bool image = false;
    // Share of the common waveforms' power that is one steady tone.
    double steady = 0.0;
    // How fast the detected spacing is moving.
    double spacing_drift_hz_per_s = 0.0;
    // What stands at the median line after the subtraction, over the noise, dB.
    double left_db = 0.0;
    // Lines that carry the common waveforms.
    std::uint32_t lines = 0;

    [[nodiscard]] bool ordered() const;
    [[nodiscard]] bool harmonic() const;
    [[nodiscard]] bool bare() const;
    [[nodiscard]] bool comb() const;
};

// ---------------------------------------------------------------------------
// The canceller
// ---------------------------------------------------------------------------

// One comb's work for one block.
struct CombGridPlan {
    std::uint64_t id = 0;
    std::uint32_t slot = 0;  // below kCombGrids, its own while it is held
    std::uint32_t hop = 0;
    std::uint64_t first_frame = 0;  // absolute; its first sample is first_frame * hop
    std::uint32_t frames = 0;
    std::uint32_t history = 0;  // frames before first_frame already predicted
    std::vector<CombTone> tones;
    std::shared_ptr<const CombWeights> weights;  // null: listen, subtract nothing

    // The spacing oscillator's lead over the comb's nominal, cycles a line, at
    // the first frame's middle and its advance per frame.
    double lead = 0.0;
    double lead_per_frame = 0.0;
};

struct CombStagePlan {
    std::vector<CombGridPlan> grids;  // in order, each over what the last finished
    SampleIndex cleaned_end = 0;      // the stage has finished every sample below
};

// The device's answer for one CombGridPlan.
struct CombGridObservation {
    CombGridPlan plan;
    std::vector<Complex32> channels;
    std::vector<Complex32> powers;  // empty when nothing was subtracted
};

// THREADS. detected(), plan() and observe() belong to the recording thread and
// do little; work() does the arithmetic and may run on a thread of its own.
// They share a lock held only to swap results. Called in turn on one thread
// the stage is deterministic.
class CombCanceller {
public:
    explicit CombCanceller(SampleRate rate);
    ~CombCanceller();
    CombCanceller(const CombCanceller&) = delete;
    CombCanceller& operator=(const CombCanceller&) = delete;

    // The most frames one CombGridPlan holds, for sizing buffers: a block of
    // this many samples at the finest hop this rate uses, and what a comb let
    // go hands back.
    [[nodiscard]] static std::uint32_t most_frames(SampleRate rate, std::uint64_t block_samples);
    void set_most_frames(std::uint32_t frames) { most_frames_ = frames; }

    // Forgets every comb. `center_hz` is where the span's middle is on the
    // air, on the receiver's own scale before any correction for its crystal,
    // or nothing when it is not known; without it no comb is known to be a
    // harmonic series.
    void reset(std::optional<double> center_hz);

    // Fresh detections, strongest first. Any on a comb already held, or lately
    // turned down, is ignored.
    void detected(std::span<const CombEstimate> estimates, SampleIndex now);

    // The ring holds every sample below `end`, contiguous from `from`.
    [[nodiscard]] CombStagePlan plan(SampleIndex from, SampleIndex end);

    void observe(CombGridObservation observation);

    // Works through what observe() queued. True when it did anything.
    bool work();

    [[nodiscard]] CombStatus status() const;
    // Whether an offset stands on a line being cancelled.
    [[nodiscard]] bool covers(double offset_hz) const;
    // Whether any grid is held or being judged. The recording thread's.
    [[nodiscard]] bool holding() const { return !grids_.empty(); }
    // The combs held, in the form detect_combs passes over.
    [[nodiscard]] std::vector<CombEstimate> active_estimates() const;

    // What the latest comb judged was found to be. For tests and diagnosis.
    [[nodiscard]] CombIdentity last_identity() const;

private:
    struct Model;  // one comb's arithmetic, the worker's
    struct Grid;   // one comb's oscillators, the planner's, and what they share

    void acquire(Model& model);
    void track(Model& model, const CombGridObservation& observation);
    void judge(Model& model);
    void decide(Model& model);
    void measure(Model& model, const CombGridObservation& observation);
    void publish(Model& model);
    [[nodiscard]] bool held(const CombEstimate& estimate) const;
    // Where a grid's line 0 stands now and how far apart its lines are, Hz.
    [[nodiscard]] std::pair<double, double> standing(const Grid& grid) const;

    SampleRate rate_ = 0;
    std::uint32_t most_frames_ = 1024;
    std::uint64_t next_id_ = 1;
    SampleIndex cleaned_end_ = 0;
    std::vector<std::shared_ptr<Grid>> grids_;  // the recording thread's list

    struct TurnedDown {
        double offset_hz = 0.0;
        double spacing_hz = 0.0;
        SampleIndex until = 0;
        std::uint32_t times = 0;
    };
    std::vector<TurnedDown> turned_down_;

    std::vector<std::unique_ptr<Model>> models_;  // worker only

    mutable std::mutex lock_;
    std::deque<CombGridObservation> queue_;     // lock_
    std::vector<std::shared_ptr<Grid>> live_;   // lock_, grids_ for the worker
    std::optional<double> center_hz_;           // lock_
    CombIdentity last_identity_;                // lock_
};

}  // namespace revenant::dsp
