// The wideband detector, against frames whose contents are known exactly.
//
// Every case here builds its own spectrum frames rather than running the
// engine, and that is deliberate rather than a shortcut. A detector scored
// against a real capture can only be checked for plausibility: the answer to
// "is that 21 kHz wide" is another measurement with its own error. A
// synthetic frame has a true centre, a true bandwidth and a true SNR in the
// reference bandwidth, all three chosen rather than measured, so the
// assertions below are against arithmetic instead of against opinion.
//
// The frames are honest about the one thing that matters for a detector: bin
// power is EXPONENTIALLY distributed, because the power of one bin of a
// transform of complex Gaussian noise is. Filling a frame with a constant
// noise level would make every threshold in this file pass for the wrong
// reason, and the false-alarm cases would prove nothing at all.
//
// Randomness is seeded and the seed is printed with any failure, per
// docs/conventions.md. Nothing here reads a clock, including the detector:
// every interval is a difference of sample indices.
//
// WHAT THE CASES ARE FOR
//
//   The measurement cases check that a known signal comes back at the right
//   centre, the right bandwidth and the right SNR. The bandwidth one is the
//   sharp one: the summing ladder is powers of two, so a 21-bin signal is
//   seeded by a 16-bin window sitting somewhere arbitrary inside it, and only
//   the growth and trim steps turn that back into 21.
//
//   The reference-bandwidth case is the one that would fail silently if the
//   SNR conversion were wrong. A one-bin carrier and a forty-bin block with
//   the same SNR in 2500 Hz differ by about 16 dB at their peak bins. Both
//   must report the same SNR, because that is the whole claim
//   docs/snr-convention.md makes and the reason a single operator threshold
//   means one thing across the span.
//
//   The summed-bin case puts a signal on the frame whose per-bin excess is
//   about a decibel and asserts both that the detector finds it and that its
//   strongest bin is that far down. Passing the second half is what shows the
//   first half was not single-bin thresholding getting lucky.
//
//   The tracker cases drive the five rules docs/detection.md names: one to
//   one assignment, merge and split, birth, a bootstrap hold that is not per
//   classification, and hysteresis at a coarse channel boundary.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <numbers>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/detect/detector.h"
#include "core/detect/label.h"
#include "core/detect/tier_two.h"
#include "core/dsp/types.h"
#include "core/engine/engine.h"

using namespace revenant;
using Catch::Approx;

namespace {

// A small grid, sized so a case can be reasoned about by hand. Eight coarse
// channels at 2x oversampling and a 256-point second-stage transform is 1024
// fine bins across 1.024 MS/s, which works out at exactly 1000 Hz per bin and
// 128 kHz per coarse channel. The shipped configuration is sixty-four
// channels and 2048 points; nothing in the detector is sensitive to either
// number, and the CLI run against the radio covers the real one.
constexpr dsp::SampleRate kRate = 1'024'000;
constexpr std::uint32_t kChannels = 8;
constexpr std::uint32_t kTransform = 256;
constexpr std::size_t kBins = 1024;

// A frame's first half channel is the top of the band, and the detector turns
// the frame by it (core/dsp/band_order.h). So its bin zero is this bin of the
// frame. A Scene counts in the frame's bins and a Candidate in the detector's.
constexpr std::size_t kBandBottom = kTransform / 4;

[[nodiscard]] constexpr std::uint32_t detector_bin(std::size_t frame_bin) {
    return static_cast<std::uint32_t>((frame_bin + kBins - kBandBottom) % kBins);
}

// 8192 source samples between frames is 125 frames a second, which is close
// enough to the engine's 305 that the integration behaves the same and small
// enough that a few seconds of scene is a few hundred frames.
constexpr std::uint64_t kFrameStep = 8192;
constexpr double kFrameSeconds = static_cast<double>(kFrameStep) / static_cast<double>(kRate);

// Built the same way core/engine/graph.cpp builds it, from the same three
// numbers, so a test frequency and an engine frequency mean the same thing.
[[nodiscard]] engine::SpectrumGeometry test_geometry() {
    const auto decimation = static_cast<std::int64_t>(kChannels / 2);
    engine::SpectrumGeometry geometry;
    geometry.transform = kTransform;
    geometry.bins_per_channel = kTransform / 2;
    geometry.channels = kChannels;
    geometry.bins = kChannels * (kTransform / 2);
    geometry.bin_width_numerator = kRate;
    geometry.bin_width_denominator = decimation * static_cast<std::int64_t>(kTransform);
    geometry.bin_zero_numerator = -kRate * (static_cast<std::int64_t>(kChannels) + 1);
    geometry.bin_zero_denominator = 2 * static_cast<std::int64_t>(kChannels);
    return geometry;
}

// What a scene puts on the frame. Bandwidth is in fine bins so a case can
// state the answer it expects without a conversion in the way.
struct Emitter {
    std::size_t centre_bin = 0;
    std::size_t width_bins = 1;
    double snr_2500_db = 20.0;

    // A carrier of constant power rather than a noise-like signal: its power
    // is added to the bin after the noise is drawn instead of being drawn
    // with it, so frame to frame it scatters only by the noise under it.
    bool steady = false;
};

// Produces frames of a scene, one at a time, advancing the sample index.
//
// The noise is drawn from -log(U) with U taken from the top bits of the
// generator rather than from std::exponential_distribution, whose output is
// implementation defined. A seed printed in a failure has to reproduce the
// failure on the machine that reads it.
class Scene {
public:
    Scene(double noise_dbfs, std::uint64_t seed)
        : geometry_(test_geometry()),
          noise_mean_(std::pow(10.0, noise_dbfs / 10.0)),
          generator_(seed),
          seed_(seed) {
        power_db_.assign(kBins, 0.0F);
        mean_.assign(kBins, noise_mean_);
        steady_.assign(kBins, 0.0);
    }

    void set(std::vector<Emitter> emitters) {
        std::fill(mean_.begin(), mean_.end(), noise_mean_);
        std::fill(steady_.begin(), steady_.end(), 0.0);
        for (const Emitter& emitter : emitters) {
            // Total signal power from the SNR in the reference bandwidth.
            // The noise power spectral density is the per-bin mean over the
            // bin width, so the noise inside 2500 Hz is that times 2500 and
            // the signal power that hits a given SNR follows directly.
            const double total = std::pow(10.0, emitter.snr_2500_db / 10.0) * noise_mean_ *
                                 detect::kReferenceBandwidthHz / bin_width();
            const double per_bin = total / static_cast<double>(emitter.width_bins);
            const std::size_t first = emitter.centre_bin - emitter.width_bins / 2;
            std::vector<double>& into = emitter.steady ? steady_ : mean_;
            for (std::size_t i = 0; i < emitter.width_bins; ++i) {
                if (first + i < kBins) {
                    into[first + i] += per_bin;
                }
            }
        }
    }

    void silence() { set({}); }

    [[nodiscard]] engine::SpectrumFrame next() {
        for (std::size_t i = 0; i < kBins; ++i) {
            power_db_[i] =
                static_cast<float>(10.0 * std::log10(mean_[i] * exponential() + steady_[i]));
        }

        engine::SpectrumFrame frame;
        frame.power_db = power_db_;
        frame.geometry = geometry_;
        frame.start = index_;
        frame.count = kFrameStep;
        frame.sequence = sequence_++;
        index_ += kFrameStep;
        return frame;
    }

    [[nodiscard]] const engine::SpectrumGeometry& geometry() const { return geometry_; }
    [[nodiscard]] double bin_width() const { return geometry_.bin_width_hz(); }
    [[nodiscard]] double noise_mean() const { return noise_mean_; }
    [[nodiscard]] std::uint64_t seed() const { return seed_; }
    [[nodiscard]] dsp::SampleIndex index() const { return index_; }

    // Absolute frequency of a bin centre, with no source centre applied,
    // which is the frame the tests work in.
    [[nodiscard]] dsp::Hertz frequency_of(std::size_t bin) const {
        return static_cast<dsp::Hertz>(
            std::llround(geometry_.bin_zero_hz() + static_cast<double>(bin) * bin_width()));
    }

private:
    [[nodiscard]] double exponential() {
        // 53 bits of mantissa out of the generator, shifted off zero so the
        // logarithm is always finite.
        const double uniform =
            (static_cast<double>(generator_() >> 11) + 0.5) * (1.0 / 9007199254740992.0);
        return -std::log(uniform);
    }

    engine::SpectrumGeometry geometry_;
    double noise_mean_ = 0.0;
    std::mt19937_64 generator_;
    std::uint64_t seed_ = 0;

    std::vector<float> power_db_;
    std::vector<double> mean_;
    std::vector<double> steady_;
    dsp::SampleIndex index_ = 0;
    std::uint64_t sequence_ = 0;
};

[[nodiscard]] detect::DetectorConfig base_config() {
    detect::DetectorConfig config;
    config.source_rate = kRate;
    config.source_center = 0;
    config.grid_channels = kChannels;
    config.average_seconds = 0.8;
    config.decision_interval_seconds = 0.08;
    config.detection_threshold_db = 6.0;
    return config;
}

// Feeds whole seconds of the current scene. Returns on the first failure so a
// broken frame is reported where it happened rather than five hundred frames
// later.
void run_for(detect::Detector& detector, Scene& scene, double seconds) {
    const auto frames = static_cast<std::size_t>(std::llround(seconds / kFrameSeconds));
    for (std::size_t i = 0; i < frames; ++i) {
        const engine::SpectrumFrame frame = scene.next();
        auto fed = detector.consume(frame);
        if (!fed) {
            FAIL("consume refused frame " << i << ": " << fed.error().message);
        }
    }
}

[[nodiscard]] const detect::Track* find_near(const detect::Detector& detector, dsp::Hertz centre,
                                             dsp::Hertz tolerance) {
    const detect::Track* best = nullptr;
    for (const detect::Track& track : detector.tracks()) {
        if (std::abs(track.center - centre) > tolerance) {
            continue;
        }
        if (best == nullptr || track.snr_2500_db > best->snr_2500_db) {
            best = &track;
        }
    }
    return best;
}

[[nodiscard]] std::string describe(const detect::Detector& detector) {
    std::string text = std::format("{} tracks", detector.tracks().size());
    for (const detect::Track& track : detector.tracks()) {
        text += std::format("\n  id {} {} at {} Hz, {} Hz wide, {:.1f} dB, confidence {:.2f}, "
                            "channel {}",
                            track.id, detect::track_state_name(track.state), track.center,
                            track.bandwidth, track.snr_2500_db, track.confidence, track.channel);
    }
    return text;
}

}  // namespace

TEST_CASE("the detector refuses a configuration it cannot honour", "[detect]") {
    const engine::SpectrumGeometry geometry = test_geometry();

    SECTION("no spectrum stage") {
        detect::DetectorConfig config = base_config();
        auto made = detect::Detector::create(config, engine::SpectrumGeometry{});
        REQUIRE_FALSE(made);
        CHECK(made.error().message.find("no bins") != std::string::npos);
    }

    SECTION("no source rate, which is the only clock it has") {
        detect::DetectorConfig config = base_config();
        config.source_rate = 0;
        auto made = detect::Detector::create(config, geometry);
        REQUIRE_FALSE(made);
        CHECK(made.error().message.find("source rate") != std::string::npos);
    }

    SECTION("a birth rule of zero, which is the false-alarm knob switched off") {
        detect::DetectorConfig config = base_config();
        config.birth_hits = 0;
        auto made = detect::Detector::create(config, geometry);
        REQUIRE_FALSE(made);
    }

    SECTION("a threshold that is not a number") {
        detect::DetectorConfig config = base_config();
        config.detection_threshold_db = std::nan("");
        auto made = detect::Detector::create(config, geometry);
        REQUIRE_FALSE(made);
    }
}

// A confidence bar of one is refused exactly when it cannot be cleared, and
// where that line falls is a fact about IEEE double rather than about the
// rule.
//
// Confidence rises by confidence_rise of its remaining distance to one, so in
// exact arithmetic one is a limit and nothing reaches it. create() refused a
// bar of one for any rise below one on that reasoning, and the reasoning does
// not survive contact with the arithmetic: from one ulp below one the
// increment rounds UP to one for every rise of 0.5 or more, so the guard was
// turning away bars those configurations clear.
//
// The shape of this case is the point. It does not check the guard against a
// constant, which would only prove that two lines of this repository were
// typed by the same person. It runs the real iteration to its fixed point for
// each rise and then asks whether create() agrees with what the iteration
// did. A rise whose saturated confidence is one must be accepted with a bar
// of one, and a rise that stalls below must be refused.
//
// A run that has not reached the fixed point measures nothing, so the cap is
// a REQUIRE rather than a break: a rise that needs more decisions than the
// cap allows fails this case instead of being recorded as a stall.
TEST_CASE("a confidence bar of one is refused only when it is unreachable", "[detect]") {
    constexpr std::uint64_t kSeed = 60451;
    INFO("seed " << kSeed);

    const engine::SpectrumGeometry geometry = test_geometry();

    // Where the increment from one ulp below one stops rounding up. See
    // kConfidenceRiseReachingOne in detector.cpp.
    constexpr double kBreak = 0.5;

    // Deciding on every frame, so the cap is decisions and not seconds. The
    // slowest rise below needs about 1030 of them to settle.
    constexpr std::size_t kFrameCap = 2000;

    // Runs a steady signal until the track's confidence stops changing and
    // returns the value it settled on, or -1 if it had not settled by the
    // cap.
    const auto saturate = [&](double rise) {
        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = 480, .width_bins = 21, .snr_2500_db = 30.0}});

        detect::DetectorConfig config = base_config();
        config.confidence_rise = rise;
        config.decision_interval_seconds = kFrameSeconds;

        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        detect::Detector detector = std::move(*made);

        std::uint64_t id = 0;
        std::uint64_t seen_decisions = 0;
        double previous = -1.0;
        unsigned stable = 0;
        for (std::size_t i = 0; i < kFrameCap; ++i) {
            auto fed = detector.consume(scene.next());
            if (!fed) {
                FAIL("consume refused a frame: " << fed.error().message);
            }
            if (detector.stats().decisions == seen_decisions) {
                continue;
            }
            seen_decisions = detector.stats().decisions;
            if (detector.tracks().empty()) {
                continue;
            }
            const detect::Track& track = detector.tracks()[0];
            if (track.id != id) {
                // A fresh track restarts the iteration, so the count of
                // stable decisions restarts with it.
                id = track.id;
                previous = -1.0;
                stable = 0;
            }
            if (track.confidence == previous) {
                ++stable;
                if (stable >= 4) {
                    return track.confidence;
                }
            } else {
                stable = 0;
            }
            previous = track.confidence;
        }
        return -1.0;
    };

    const double rises[] = {0.05, 0.2,  0.35, 0.45, std::nextafter(kBreak, 0.0),
                            kBreak, 0.6, 0.9,  1.0};

    for (const double rise : rises) {
        INFO("confidence_rise " << std::format("{:.17g}", rise));

        const double settled = saturate(rise);
        REQUIRE(settled >= 0.0);

        const bool reaches_one = settled == 1.0;
        CHECK(reaches_one == (rise >= kBreak));

        detect::DetectorConfig config = base_config();
        config.confidence_rise = rise;
        config.confidence_threshold = 1.0;
        auto made = detect::Detector::create(config, geometry);

        // The guard and the arithmetic, tied together rather than agreeing by
        // coincidence. Every consumer of the bar compares with >=, so a track
        // that lands on one clears a bar of one.
        CHECK(made.has_value() == reaches_one);
        if (!made) {
            CHECK(made.error().message.find("confidence_threshold") != std::string::npos);
        }

        // set_thresholds takes the same pair at runtime and has to answer the
        // same way, or the CLI and the RPC surface disagree with create().
        detect::DetectorConfig live = base_config();
        live.confidence_rise = rise;
        auto running = detect::Detector::create(live, geometry);
        REQUIRE(running);
        CHECK(running->set_thresholds(live.detection_threshold_db, 1.0).has_value() ==
              reaches_one);
    }
}

TEST_CASE("a frame from another geometry is refused rather than misread", "[detect]") {
    Scene scene(-90.0, 20260919);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);

    engine::SpectrumFrame frame = scene.next();
    frame.geometry.channels = 64;
    auto fed = made->consume(frame);
    REQUIRE_FALSE(fed);
    CHECK(made->stats().frames_rejected == 1);
}

TEST_CASE("noise alone at a sane threshold produces no tracks", "[detect]") {
    constexpr std::uint64_t kSeed = 4242;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    scene.silence();

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    CHECK(detector.tracks().empty());
    CHECK(detector.candidates().empty());
    CHECK(detector.stats().tracks_born == 0);

    // The floor has to be the floor. A detector that reported nothing because
    // its noise estimate had drifted twenty decibels high would pass the
    // check above and fail everything else, so the estimate is checked
    // directly against the level the scene was built at.
    const std::span<const double> floor = detector.noise_floor();
    REQUIRE(floor.size() == kBins);
    double worst = 0.0;
    for (const double estimate : floor) {
        worst = std::max(worst, std::abs(10.0 * std::log10(estimate / scene.noise_mean())));
    }
    INFO("worst noise floor error " << worst << " dB");
    CHECK(worst < 1.0);
}

TEST_CASE("a known signal comes back at the right centre and bandwidth", "[detect]") {
    constexpr std::uint64_t kSeed = 90210;
    INFO("seed " << kSeed);

    constexpr std::size_t kCentreBin = 300;
    constexpr std::size_t kWidthBins = 21;
    constexpr double kSnrDb = 20.0;

    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = kCentreBin, .width_bins = kWidthBins, .snr_2500_db = kSnrDb}});

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 1);
    const detect::Track& track = detector.tracks()[0];

    CHECK(track.state == detect::TrackState::Live);

    // Within a bin of the truth on both. The ladder seeds this with a 16-bin
    // window somewhere inside a 21-bin signal, so anything less than the
    // growth and trim steps working lands two or three bins out on the centre
    // and five short on the bandwidth.
    const dsp::Hertz expected_centre = scene.frequency_of(kCentreBin);
    const auto expected_width = static_cast<dsp::Hertz>(
        std::llround(static_cast<double>(kWidthBins) * scene.bin_width()));
    CHECK(std::abs(track.center - expected_centre) <= 1000);
    CHECK(std::abs(track.bandwidth - expected_width) <= 2000);

    CHECK(track.snr_2500_db == Approx(kSnrDb).margin(1.5));
    CHECK(track.confidence > 0.9);
    CHECK(track.age_samples() > 0);
    CHECK(track.silent_samples() == 0);
    CHECK(track.channel_valid);
}

// The width a weak signal comes back at, swept down through the level the
// growth rule stops at.
//
// This is the dimension the growth rule's sweep did not have. A flat
// emitter's per-bin excess over the noise floor IS its SNR in its own
// occupied bandwidth, exactly, so the growth level is what the signal's own
// level is measured against and every scene in this tree ran at 20 or 30 dB
// in band, where any plausible level sits far below the signal and can only
// ever stop growth in a skirt. There is no skirt on these rectangles at all,
// so the level either clears the whole emitter or none of it.
//
// Each rung holds the reported SNR at 12 dB and doubles the width, which
// takes the in-band figure down 3 dB a step: 5.2, 2.2, -0.8 and -3.9 dB.
// Every one of them is a plainly detectable signal, 12 dB over an operator
// threshold of 6, and the last two sit under their own noise floor per bin.
//
// Measured before the level was stated in the noise's ripple rather than its
// power, with edge_floor_fraction at 1.0: the 48-bin rung grew by exactly
// zero bins and came back at 32 kHz against 48 kHz of truth, a coverage of
// 0.67 against the 0.70 the scene bar enforces, and the 96-bin rung was worse.
// The crossover was 12.8 dB reported at 48 bins and 17.8 dB for a 149.85 kHz
// station on the shipped grid, so the whole weak-and-wide corner was lost.
TEST_CASE("a signal under its own noise floor per bin still comes back at its width",
          "[detect]") {
    constexpr std::uint64_t kSeed = 31337;
    INFO("seed " << kSeed);

    for (const std::size_t width : {std::size_t{12}, std::size_t{24}, std::size_t{48},
                                    std::size_t{96}}) {
        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = 500, .width_bins = width, .snr_2500_db = 12.0}});

        auto made = detect::Detector::create(base_config(), scene.geometry());
        REQUIRE(made);
        detect::Detector& detector = *made;
        run_for(detector, scene, 4.0);

        const auto truth =
            static_cast<dsp::Hertz>(std::llround(static_cast<double>(width) * scene.bin_width()));
        const double in_band =
            12.0 - 10.0 * std::log10(static_cast<double>(width) * scene.bin_width() /
                                     detect::kReferenceBandwidthHz);

        INFO(std::format("{} bins, {} Hz of truth, {:.1f} dB in the occupied bandwidth", width,
                         truth, in_band));
        INFO(describe(detector));

        const detect::Track* track = find_near(detector, scene.frequency_of(500), truth);
        REQUIRE(track != nullptr);

        // The same coverage floor the scene bar uses, stated here as a
        // fraction of the truth width because a rectangle has no skirt to
        // lose to the 99 percent trim.
        CHECK(static_cast<double>(track->bandwidth) >= 0.70 * static_cast<double>(truth));
        CHECK(static_cast<double>(track->bandwidth) <= 1.30 * static_cast<double>(truth));
    }
}

TEST_CASE("three signals at once come back as three", "[detect]") {
    constexpr std::uint64_t kSeed = 13579;
    INFO("seed " << kSeed);

    Scene scene(-88.0, kSeed);
    scene.set({
        Emitter{.centre_bin = 150, .width_bins = 3, .snr_2500_db = 25.0},
        Emitter{.centre_bin = 470, .width_bins = 17, .snr_2500_db = 18.0},
        Emitter{.centre_bin = 820, .width_bins = 33, .snr_2500_db = 14.0},
    });

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    CHECK(detector.tracks().size() == 3);
    for (const std::size_t bin : {std::size_t{150}, std::size_t{470}, std::size_t{820}}) {
        const detect::Track* track = find_near(detector, scene.frequency_of(bin), 2000);
        INFO("looking for the emitter at bin " << bin);
        REQUIRE(track != nullptr);
        CHECK(track->state == detect::TrackState::Live);
    }
}

TEST_CASE("a wide signal survives a peak budget too small to hold the narrow ones",
          "[detect]") {
    constexpr std::uint64_t kSeed = 20260919;
    INFO("seed " << kSeed);

    // One wide signal and four strong narrow ones. The narrow ones are what
    // floods the scale-space search: every bin of every signal that clears
    // the width-one threshold is a local maximum somewhere, and the ladder is
    // walked narrowest rung first, so the narrow rungs produce their peaks
    // before the wide rungs are ever reached.
    //
    // This is the case the budget used to lose. It kept the first max_peaks
    // peaks, which on a busy frame means only the narrowest rungs, and the
    // wide signal came back as a row of fragments a rung wide each. Measured
    // against an RTL-SDR at 98.1 MHz the same week: 103 tracks born in eight
    // seconds, a 164 kHz broadcast station read as about thirty tracks of
    // 5 kHz, and ids past two hundred. It keeps the STRONGEST max_peaks now,
    // and the widest rung that fits a signal is where its deflection peaks,
    // so the wide one can no longer be crowded out by narrow ones.
    // Wide for this frame, and no wider, for two reasons that both belong to
    // the 1024-bin test geometry rather than to the detector.
    //
    // The summing ladder's widest rung is an eighth of the frame, 128 bins
    // here, so a signal past that has no rung that fits it. And the noise
    // floor's window is noise_knots by noise_window_knots, 256 bins here, so
    // a signal filling much over half of one hides its own floor: at 201 bins
    // this reported 13.8 dB for a 40 dB signal and came back in three pieces,
    // which is the estimator behaving exactly as detector.h says it will.
    // Both limits scale with the frame, and on the shipped 65536-bin one they
    // land at 300 kHz and about 360 kHz, well past a broadcast station.
    constexpr std::size_t kWideCentre = 512;
    constexpr std::size_t kWideWidth = 97;

    Scene scene(-90.0, kSeed);
    scene.set({
        Emitter{.centre_bin = kWideCentre, .width_bins = kWideWidth, .snr_2500_db = 40.0},
        Emitter{.centre_bin = 80, .width_bins = 1, .snr_2500_db = 20.0},
        Emitter{.centre_bin = 200, .width_bins = 1, .snr_2500_db = 20.0},
        Emitter{.centre_bin = 850, .width_bins = 1, .snr_2500_db = 20.0},
        Emitter{.centre_bin = 950, .width_bins = 1, .snr_2500_db = 20.0},
    });

    const dsp::Hertz wide_centre = scene.frequency_of(kWideCentre);
    const auto wide_width =
        static_cast<dsp::Hertz>(std::llround(static_cast<double>(kWideWidth) * scene.bin_width()));

    SECTION("with a budget that cannot hold the frame") {
        detect::DetectorConfig config = base_config();
        config.max_peaks = 8;

        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        detect::Detector& detector = *made;
        run_for(detector, scene, 4.0);

        INFO(describe(detector));

        // The budget binds, which is what makes this case mean anything: a
        // frame that never reached the bound would pass under either rule.
        CHECK(detector.stats().peaks_overflowed > 0);

        const detect::Track* wide = find_near(detector, wide_centre, wide_width);
        REQUIRE(wide != nullptr);

        // Most of its real width, rather than a fragment of it. Under the old
        // rule this came back at a rung's width or less.
        CHECK(wide->bandwidth > wide_width / 2);
    }

    SECTION("with the budget the frame size derives") {
        auto made = detect::Detector::create(base_config(), scene.geometry());
        REQUIRE(made);
        detect::Detector& detector = *made;
        run_for(detector, scene, 4.0);

        INFO(describe(detector));

        // A budget of one per bin does not bind on a frame with five signals
        // on it, so everything is found and the wide one is one track.
        CHECK(detector.stats().peaks_overflowed == 0);
        CHECK(detector.tracks().size() == 5);

        const detect::Track* wide = find_near(detector, wide_centre, wide_width);
        REQUIRE(wide != nullptr);
        CHECK(std::abs(wide->bandwidth - wide_width) <= 4000);

        for (const std::size_t bin : {std::size_t{80}, std::size_t{200}, std::size_t{850},
                                      std::size_t{950}}) {
            INFO("looking for the narrow emitter at bin " << bin);
            CHECK(find_near(detector, scene.frequency_of(bin), 2000) != nullptr);
        }
    }
}

TEST_CASE("SNR is reported in the reference bandwidth and compares across widths", "[detect]") {
    constexpr std::uint64_t kSeed = 24680;
    INFO("seed " << kSeed);
    constexpr double kSnrDb = 15.0;

    Scene scene(-90.0, kSeed);
    scene.set({
        Emitter{.centre_bin = 200, .width_bins = 1, .snr_2500_db = kSnrDb},
        Emitter{.centre_bin = 700, .width_bins = 41, .snr_2500_db = kSnrDb},
    });

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    const detect::Track* carrier = find_near(detector, scene.frequency_of(200), 2000);
    const detect::Track* block = find_near(detector, scene.frequency_of(700), 4000);
    REQUIRE(carrier != nullptr);
    REQUIRE(block != nullptr);

    // The claim. Same SNR in 2500 Hz, reported the same, from two signals
    // whose loudest bins are sixteen decibels apart.
    CHECK(carrier->snr_2500_db == Approx(kSnrDb).margin(1.5));
    CHECK(block->snr_2500_db == Approx(kSnrDb).margin(1.5));

    const detect::Candidate* carrier_candidate = nullptr;
    const detect::Candidate* block_candidate = nullptr;
    for (const detect::Candidate& candidate : detector.candidates()) {
        if (std::abs(candidate.center - scene.frequency_of(200)) <= 2000) {
            carrier_candidate = &candidate;
        }
        if (std::abs(candidate.center - scene.frequency_of(700)) <= 4000) {
            block_candidate = &candidate;
        }
    }
    REQUIRE(carrier_candidate != nullptr);
    REQUIRE(block_candidate != nullptr);

    const double peak_gap = carrier_candidate->peak_dbfs - block_candidate->peak_dbfs;
    INFO("peak bins differ by " << peak_gap << " dB at equal reference-bandwidth SNR");
    CHECK(peak_gap > 12.0);
}

TEST_CASE("a signal no single bin could have found is found", "[detect]") {
    constexpr std::uint64_t kSeed = 31415;
    INFO("seed " << kSeed);

    // 32 bins at 6 dB in the reference bandwidth puts about 1.2 dB of excess
    // in each bin. docs/detection.md: thresholding the fine bins themselves
    // gives away the difference, and this case is the difference.
    constexpr std::size_t kCentreBin = 512;
    constexpr std::size_t kWidthBins = 32;

    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = kCentreBin, .width_bins = kWidthBins, .snr_2500_db = 6.0}});

    detect::DetectorConfig config = base_config();
    config.detection_threshold_db = 0.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 6.0);

    INFO(describe(detector));
    const detect::Track* track = find_near(detector, scene.frequency_of(kCentreBin), 6000);
    REQUIRE(track != nullptr);
    CHECK(track->snr_2500_db == Approx(6.0).margin(2.0));

    // The other half of the claim: the strongest fine bin in the whole frame
    // is barely above the floor, so nothing that looked at one bin at a time
    // could have produced the detection above.
    const std::span<const double> average = detector.averaged_power();
    const std::span<const double> floor = detector.noise_floor();
    double worst = 0.0;
    for (std::size_t i = 0; i < kBins; ++i) {
        worst = std::max(worst, 10.0 * std::log10(average[i] / floor[i]));
    }
    INFO("strongest single bin sits " << worst << " dB over the floor");
    CHECK(worst < 3.0);
}

TEST_CASE("the operator's threshold is what decides", "[detect]") {
    constexpr std::uint64_t kSeed = 27182;
    INFO("seed " << kSeed);

    const auto run = [&](double threshold_db) {
        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = 400, .width_bins = 9, .snr_2500_db = 12.0}});
        detect::DetectorConfig config = base_config();
        config.detection_threshold_db = threshold_db;
        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        run_for(*made, scene, 3.0);
        return made->tracks().size();
    };

    CHECK(run(6.0) == 1);
    CHECK(run(20.0) == 0);

    // And it moves while running, because an operator turns a knob rather
    // than restarting an engine.
    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = 400, .width_bins = 9, .snr_2500_db = 12.0}});
    detect::DetectorConfig config = base_config();
    config.detection_threshold_db = 20.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    run_for(*made, scene, 3.0);
    CHECK(made->tracks().empty());

    REQUIRE(made->set_thresholds(6.0, 0.5));
    run_for(*made, scene, 3.0);
    CHECK(made->tracks().size() == 1);

    CHECK_FALSE(made->set_thresholds(std::nan(""), 0.5));
    CHECK_FALSE(made->set_thresholds(6.0, 4.0));
}

TEST_CASE("birth takes consecutive decisions", "[detect]") {
    constexpr std::uint64_t kSeed = 55555;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    scene.silence();

    detect::DetectorConfig config = base_config();
    config.birth_hits = 5;
    // A tenth of a decision's worth of averaging, so a burst that lasts one
    // decision is gone from the average by the next one. With the ordinary
    // second of integration a one-decision burst is still visible several
    // decisions later, which would be the average being tested rather than
    // the birth rule. The threshold goes up to match: two frames of
    // averaging is noisy enough that six decibels would produce detections
    // of its own, and that is a property of the integration rather than of
    // the rule under test.
    config.average_seconds = 0.02;
    config.decision_interval_seconds = 0.08;
    config.detection_threshold_db = 20.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 1.0);
    REQUIRE(detector.tracks().empty());

    // One decision's worth of signal. A candidate appears, a pending track is
    // created, and the silence that follows discards it before it is born.
    scene.set({Emitter{.centre_bin = 600, .width_bins = 9, .snr_2500_db = 30.0}});
    run_for(detector, scene, 0.08);
    scene.silence();
    run_for(detector, scene, 1.0);

    INFO(describe(detector));
    CHECK(detector.tracks().empty());
    CHECK(detector.stats().tracks_born == 0);

    // Long enough to clear the bar, and now it is a track.
    scene.set({Emitter{.centre_bin = 600, .width_bins = 9, .snr_2500_db = 30.0}});
    run_for(detector, scene, 1.5);

    INFO(describe(detector));
    CHECK(detector.tracks().size() == 1);
    CHECK(detector.stats().tracks_born == 1);
}

TEST_CASE("a track holds through a gap and decays after one", "[detect]") {
    constexpr std::uint64_t kSeed = 76543;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    const Emitter emitter{.centre_bin = 350, .width_bins = 13, .snr_2500_db = 25.0};
    scene.set({emitter});

    detect::DetectorConfig config = base_config();
    // Short enough that the average follows a transmission stopping within a
    // fraction of the hold, which is what makes the hold observable at all.
    // The threshold goes up with it: a tenth of a second of integration is
    // eight times noisier than a second of it, and six decibels there is
    // under five standard deviations across eight thousand trials a
    // decision. That is a property of the shortened average rather than of
    // the hold, and pinning it here keeps this case about the hold.
    config.average_seconds = 0.15;
    config.detection_threshold_db = 12.0;
    config.bootstrap_hold_seconds = 1.5;
    config.confidence_half_life_seconds = 1.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 1.5);
    REQUIRE(detector.tracks().size() == 1);
    const std::uint64_t id = detector.tracks()[0].id;
    const double live_confidence = detector.tracks()[0].confidence;
    CHECK(detector.tracks()[0].state == detect::TrackState::Live);

    // The gap. FT8 is silent for 2.4 seconds in every 15 and the hold exists
    // so a track survives that; here the hold is 1.5 s and the gap is 0.8.
    scene.silence();
    run_for(detector, scene, 0.8);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 1);
    CHECK(detector.tracks()[0].id == id);
    CHECK(detector.tracks()[0].state == detect::TrackState::Held);
    CHECK(detector.tracks()[0].confidence < live_confidence);
    CHECK(detector.tracks()[0].silent_samples() > 0);
    CHECK(detector.stats().tracks_dropped == 0);

    // It comes back on the same id rather than as a new signal, which is the
    // whole point: a click that lands on a keyed CW signal must not be a
    // different object between dits.
    scene.set({emitter});
    run_for(detector, scene, 1.0);
    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 1);
    CHECK(detector.tracks()[0].id == id);
    CHECK(detector.tracks()[0].state == detect::TrackState::Live);

    // And then a silence past the hold, which is what decay is for.
    scene.silence();
    run_for(detector, scene, 3.0);
    INFO(describe(detector));
    CHECK(detector.tracks().empty());
    CHECK(detector.stats().tracks_dropped >= 1);
}

// What a track reports after its signal stops, and for how long.
//
// The case above proves the hold survives a gap, which is what it is for.
// This one asks the opposite question, which nothing asked before it: once
// the signal is gone for good, how long does the row stay on the wire and
// what geometry does it carry while it is there.
//
// Measured 2026-09-20 before the residual rule existed, on this fixture at
// average_seconds 0.8: the row stayed LIVE for 6.08 s after the emitter
// stopped, then Held for 2.96 s, and went at 9.04 s. Nine seconds of
// published row against a three second hold. It was Live because the
// exponential average's residual keeps clearing the detection bar, so
// last_detected kept advancing, silent_samples() read 0.00 s throughout and
// confidence stayed at one: nothing on the published surface said the row
// was stale, and a client that sizes a click target and a waterfall
// rectangle from it had no way to know. Halving average_seconds to 0.4
// halved the Live tail to 3.04 s and left the hold at 2.96, which is the
// signature that separates the two clocks.
//
// A 40 dB emitter is deliberate. The tail is (snr - threshold) over the
// decay rate, so the loudest signals produce the longest ghosts, which is
// the opposite of how a defect usually scales and is why a marginal
// detection would have hidden this.
TEST_CASE("a track stops being published soon after its signal stops", "[detect]") {
    constexpr std::uint64_t kSeed = 24680;
    INFO("seed " << kSeed);

    constexpr std::size_t kCentreBin = 500;
    constexpr std::size_t kWidthBins = 64;

    Scene scene(-90.0, kSeed);
    const Emitter emitter{
        .centre_bin = kCentreBin, .width_bins = kWidthBins, .snr_2500_db = 40.0};
    scene.set({emitter});

    detect::DetectorConfig config = base_config();
    config.bootstrap_hold_seconds = 3.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 3.0);
    REQUIRE(detector.tracks().size() == 1);
    const std::uint64_t id = detector.tracks()[0].id;
    const auto on_centre = static_cast<double>(detector.tracks()[0].center);
    const auto on_bandwidth = static_cast<double>(detector.tracks()[0].bandwidth);

    const auto low = static_cast<double>(scene.frequency_of(kCentreBin - kWidthBins / 2));
    const auto high = static_cast<double>(scene.frequency_of(kCentreBin + kWidthBins / 2));

    scene.silence();
    const dsp::SampleIndex stopped = scene.index();

    double live_seconds = 0.0;
    double held_seconds = 0.0;
    double life_seconds = 0.0;
    double worst_centre_error = 0.0;
    double worst_bandwidth_ratio = 1.0;
    double last_centre_error = 0.0;
    double last_bandwidth_ratio = 1.0;
    std::size_t new_ids = 0;
    bool gone = false;

    // Twelve seconds, which is four times the hold and twice the Live tail
    // this produced before the fix, so a failure reports a number rather
    // than running out of scene.
    for (int step = 0; step < 150 && !gone; ++step) {
        run_for(detector, scene, config.decision_interval_seconds);
        const double since =
            static_cast<double>(scene.index() - stopped) / static_cast<double>(kRate);

        const detect::Track* found = nullptr;
        for (const detect::Track& track : detector.tracks()) {
            if (track.id == id) {
                found = &track;
                continue;
            }
            const double half = 0.5 * static_cast<double>(track.bandwidth);
            if (static_cast<double>(track.center) + half > low &&
                static_cast<double>(track.center) - half < high) {
                ++new_ids;
            }
        }
        if (found == nullptr) {
            gone = true;
            break;
        }

        life_seconds = since;
        if (found->state == detect::TrackState::Live) {
            live_seconds = since;
        } else {
            held_seconds = since - live_seconds;
        }
        last_centre_error = static_cast<double>(found->center) - on_centre;
        last_bandwidth_ratio = static_cast<double>(found->bandwidth) / on_bandwidth;
        worst_centre_error = std::max(worst_centre_error, std::abs(last_centre_error));
        worst_bandwidth_ratio = std::max(worst_bandwidth_ratio, last_bandwidth_ratio);
        worst_bandwidth_ratio = std::max(worst_bandwidth_ratio, 1.0 / last_bandwidth_ratio);
    }

    INFO(std::format("after the stop: live {:.2f} s, held {:.2f} s, last published at {:.2f} s, "
                     "worst centre error {:.0f} Hz, worst bandwidth ratio {:.2f}, "
                     "last centre error {:.0f} Hz, last bandwidth ratio {:.2f}, "
                     "{} new ids in the band, {} candidates withheld as residual",
                     live_seconds, held_seconds, life_seconds, worst_centre_error,
                     worst_bandwidth_ratio, last_centre_error, last_bandwidth_ratio, new_ids,
                     detector.stats().candidates_residual));

    CHECK(gone);

    // The bar, and where each number comes from.
    //
    // The row may outlive its signal by the hold, plus the decisions the
    // residual rule needs to be sure. That rule wants residual_decisions
    // consecutive falls and the first of them cannot be judged until a
    // second decision exists, so the floor is (residual_decisions + 1)
    // intervals; two more are allowed for the decision that straddles the
    // stop and for a run reset on noise. Anything past that is the row
    // outliving its evidence, which is the defect.
    const double allowed =
        config.bootstrap_hold_seconds +
        static_cast<double>(config.residual_decisions + 3) * config.decision_interval_seconds;
    CHECK(life_seconds <= allowed);

    // And the Live part of it is what a consumer cannot see through:
    // silent_samples() is zero and confidence is rising for as long as the
    // row is Live, so that window is the one with no signal on the wire at
    // all. It has to be the short end of the split, not the long one.
    CHECK(live_seconds < config.bootstrap_hold_seconds);

    // Geometry a client can act on has to come from a decision that saw the
    // signal. A tenth of the emitter's own bandwidth is the same figure the
    // scene bar uses for centre error, and the band may neither double nor
    // halve.
    CHECK(worst_centre_error <= 0.10 * on_bandwidth);
    CHECK(worst_bandwidth_ratio <= 2.0);

    // Nothing may be born from the residual after the track is dropped. This
    // is what forced the suppression to sit on the candidate rather than on
    // the track: a track-level rule leaves the candidate free and a fresh id
    // appears in the same band a few decisions later, forever.
    CHECK(new_ids == 0);
}

// A signal that fades keeps its track, and what actually decides is how long
// the rule starves it for.
//
// The residual rule withholds a candidate whose band is falling at the rate
// an emptying exponential average falls at, because that is what a stopped
// transmission looks like on the way out. A withheld candidate is a track
// that is not fed, so the cost of a false positive is paid in the one
// currency update_tracks spends: seconds without a detection, against
// bootstrap_hold_seconds. Reach the hold and the track is DROPPED, and
// because the suppression sits on the candidate nothing is reborn from it
// either, so a transmitter still tens of decibels over the noise leaves the
// list entirely.
//
// 8 dB over 3 s is the case the rule used to lose, and it is ordinary: mobile
// VHF driving behind a building, an aeronautical signal at low elevation, an
// HF path at dusk. At the shipped second of averaging that is 2.67 dB/s
// against the 4.343 the average falls at with no input, so it cleared the old
// one-sided 2.606 bar with room to spare.
//
// This case is the one point, asserted at the mechanism. The surface it sits
// on is the sweep below, which is where a fade budget comes from.
//
// Nothing here reads a clock. The fade is a function of the sample index the
// scene has reached, exactly like everything else in this file.
TEST_CASE("a fading signal keeps its track", "[detect]") {
    constexpr std::uint64_t kSeed = 19283;
    INFO("seed " << kSeed);

    constexpr std::size_t kCentreBin = 480;
    constexpr std::size_t kWidthBins = 33;
    constexpr double kStartDb = 60.0;
    constexpr double kFadeSeconds = 3.0;

    // Eight seconds and not one. Suppression that begins during a fade
    // outlasts the fade, because the average is left sitting far above the
    // input and goes on emptying at its own rate afterwards, so a run that
    // stops while the candidate is still withheld has measured nothing: the
    // track it still holds is a track whose hold has not expired YET. The
    // scene bar gave itself two seconds for exactly this reason and the unit
    // case gave itself one, which is how a 30 dB section that was 0.2 s from
    // flipping read as a comfortable pass.
    constexpr double kTailSeconds = 8.0;

    // Feeds one frame at a time with the emitter at whatever level the ramp
    // has reached.
    const auto fade = [](detect::Detector& detector, Scene& scene, double from_db, double to_db,
                         double seconds) {
        const auto frames = static_cast<std::size_t>(std::llround(seconds / kFrameSeconds));
        for (std::size_t i = 0; i < frames; ++i) {
            const double t =
                static_cast<double>(i) / static_cast<double>(std::max<std::size_t>(1, frames));
            scene.set({Emitter{.centre_bin = kCentreBin,
                               .width_bins = kWidthBins,
                               .snr_2500_db = from_db + t * (to_db - from_db)}});
            auto fed = detector.consume(scene.next());
            if (!fed) {
                FAIL("consume refused a frame: " << fed.error().message);
            }
        }
    };

    const auto run = [&](double start_db, double fall_db, double tolerance) {
        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = kCentreBin,
                           .width_bins = kWidthBins,
                           .snr_2500_db = start_db}});

        detect::DetectorConfig config = base_config();
        // The shipped pair, so the rate in the comment is the rate under test.
        config.average_seconds = 1.0;
        config.decision_interval_seconds = 0.1;
        config.residual_rate_tolerance = tolerance;

        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        detect::Detector detector = std::move(*made);

        run_for(detector, scene, 3.0);
        REQUIRE(detector.tracks().size() == 1);
        const std::uint64_t id = detector.tracks()[0].id;
        const std::uint64_t residual_before = detector.stats().candidates_residual;

        fade(detector, scene, start_db, start_db - fall_db, kFadeSeconds);
        run_for(detector, scene, kTailSeconds);

        struct Outcome {
            std::uint64_t id = 0;
            std::size_t tracks = 0;
            std::uint64_t dropped = 0;
            std::uint64_t born = 0;
            std::uint64_t residual = 0;
            detect::TrackState state = detect::TrackState::Pending;
            std::string text;
        };
        Outcome outcome;
        outcome.tracks = detector.tracks().size();
        outcome.dropped = detector.stats().tracks_dropped;
        outcome.born = detector.stats().tracks_born;
        outcome.residual = detector.stats().candidates_residual - residual_before;
        outcome.text = describe(detector);
        for (const detect::Track& track : detector.tracks()) {
            if (track.id == id) {
                outcome.id = id;
                outcome.state = track.state;
            }
        }
        return outcome;
    };

    const double shipped = detect::DetectorConfig{}.residual_rate_tolerance;

    SECTION("8 dB over 3 s, which is 0.61 of the rate an emptying average falls at") {
        const auto outcome = run(kStartDb, 8.0, shipped);
        INFO(outcome.text);
        CHECK(outcome.tracks == 1);
        CHECK(outcome.id != 0);
        CHECK(outcome.dropped == 0);
        CHECK(outcome.born == 1);

        // The mechanism and not the outcome. Surviving says only that the
        // hold had not expired when the frames ran out; these two say the
        // rule never fired, so there was no hold being spent and no margin
        // to run out of.
        CHECK(outcome.residual == 0);
        CHECK(outcome.state == detect::TrackState::Live);
    }

    SECTION("the same fade, with the window opened to its far end") {
        // A tolerance of one puts the window's lower edge at zero, so every
        // fall inside a run qualifies and the rule fires on direction alone.
        // That is the shape the rule had, and this is what it cost: the
        // track is dropped and nothing replaces it, while the signal is
        // still 52 dB over the operator's threshold.
        const auto outcome = run(kStartDb, 8.0, 1.0);
        INFO(outcome.text);
        CHECK(outcome.dropped >= 1);
        CHECK(outcome.id == 0);
        CHECK(outcome.residual > 0);
    }
}

// THE SURFACE: how long the residual rule starves a fade, swept over depth
// and rate, against the hold that the starvation is spent against.
//
// This case exists because two attempts to state the rule's cost as ONE
// number were both wrong, in the same way, and the bar in front of each of
// them could not see it.
//
// The first said the cost was bounded: a false positive puts the track in
// Held for a moment and the next non-falling decision publishes it again. The
// second said the bar was 13.3 dB/s, read off a ladder of fades that all ran
// for three seconds. Both are single points read as a rule, and the second
// was worse than the first because it looked measured.
//
// Rate alone cannot answer it, because rate alone does not say when the
// starvation ENDS. Feed an exponential average of time constant tau an input
// falling at b nepers per second and it solves to
//
//     A(t) = k P0 exp(-b t) - (k - 1) P0 exp(-t / tau),   k = 1 / (1 - b tau)
//
// so A sits above P throughout and the measured fall TRAILS the input's,
// rising towards it rather than starting there. Two things follow, and they
// are the two axes:
//
//   RATE decides whether the measured rate can reach the window at all. It
//   converges to the input rate when b tau < 1 and to 1/tau when b tau >= 1,
//   so a fade slower than the window's lower edge never reaches it at any
//   depth. Past that edge it converges, but converging takes several time
//   constants and a fade only lasts depth/rate. The 8 dB row of the sweep
//   below is 0.00 s starved at 3.60, 4.34 and 6.00 dB/s, all past the edge,
//   because at 6.00 the fade ends after 1.33 s with the measured rate still
//   at 3.07 dB/s.
//
//   DEPTH decides how long it stays fired. When the fade stops, the average
//   is left above the input by however far it lagged, which grows with the
//   depth, and it goes on emptying at its own rate: dead centre of the
//   window. So suppression continues past the end of the fade until the
//   average has come back down to the input, and THAT is what is measured
//   against the three second hold.
//
// What the sweep prints is the starved stretch in seconds, which is the
// quantity a fade budget is sized in. The single assertion per cell is that
// the track is lost exactly when that stretch exceeds the hold, which is the
// mechanism rather than an outcome: it holds at every cell rather than
// certifying the handful somebody thought to write down.
//
// Every cell ends at least 20 dB over the detection threshold, so a decision
// that published nothing published nothing because of the residual rule and
// not because the signal went under the bar. starvation_was_residual checks
// that rather than assuming it.
TEST_CASE("how long the residual rule starves a fade", "[detect]") {
    constexpr std::uint64_t kSeed = 19283;
    INFO("seed " << kSeed);

    constexpr std::size_t kCentreBin = 480;
    constexpr std::size_t kWidthBins = 33;
    constexpr double kStartDb = 60.0;
    constexpr double kSteadySeconds = 3.0;

    // Past the hold with room, so a stretch that is going to close, closes
    // inside the run. A stretch still open at the last frame is a lower
    // bound on itself and is rejected below rather than counted as survival.
    constexpr double kTailSeconds = 8.0;

    const double hold_seconds = detect::DetectorConfig{}.bootstrap_hold_seconds;

    struct Cell {
        double depth_db = 0.0;
        double rate_db_per_s = 0.0;
        double fade_seconds = 0.0;
        double longest_starved_seconds = 0.0;
        bool starved_at_end = false;
        bool starvation_was_residual = true;
        std::uint64_t born = 0;
        std::uint64_t dropped = 0;
        bool kept = false;
    };

    const auto measure = [&](double depth_db, double rate_db_per_s, double tail_seconds) {
        Cell cell;
        cell.depth_db = depth_db;
        cell.rate_db_per_s = rate_db_per_s;
        cell.fade_seconds = depth_db / rate_db_per_s;

        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = kCentreBin,
                           .width_bins = kWidthBins,
                           .snr_2500_db = kStartDb}});

        detect::DetectorConfig config = base_config();
        config.average_seconds = 1.0;
        config.decision_interval_seconds = 0.1;

        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        detect::Detector detector = std::move(*made);

        std::uint64_t id = 0;
        std::uint64_t seen_decisions = 0;
        std::uint64_t seen_candidates = 0;
        std::uint64_t seen_residual = 0;

        // Source seconds at the last decision that published a candidate,
        // which is what Track::last_detected holds and what the hold is
        // measured from. Starvation is now minus this, exactly as
        // update_tracks computes it.
        double last_fed_seconds = 0.0;
        bool starving = false;

        const double total = kSteadySeconds + cell.fade_seconds + tail_seconds;
        const auto frames = static_cast<std::size_t>(std::llround(total / kFrameSeconds));
        for (std::size_t i = 0; i < frames; ++i) {
            const double start = static_cast<double>(i) * kFrameSeconds;
            const double through =
                std::clamp((start - kSteadySeconds) / cell.fade_seconds, 0.0, 1.0);
            scene.set({Emitter{.centre_bin = kCentreBin,
                               .width_bins = kWidthBins,
                               .snr_2500_db = kStartDb - through * depth_db}});
            auto fed = detector.consume(scene.next());
            if (!fed) {
                FAIL("consume refused a frame: " << fed.error().message);
            }
            if (detector.stats().decisions == seen_decisions) {
                continue;
            }
            seen_decisions = detector.stats().decisions;

            const std::uint64_t published = detector.stats().candidates - seen_candidates;
            const std::uint64_t withheld = detector.stats().candidates_residual - seen_residual;
            seen_candidates = detector.stats().candidates;
            seen_residual = detector.stats().candidates_residual;

            // The frame's end in source seconds, which is the instant the
            // decision is stamped with.
            const double now = static_cast<double>(i + 1) * kFrameSeconds;
            if (published > 0) {
                last_fed_seconds = now;
                starving = false;
            } else {
                if (withheld == 0) {
                    cell.starvation_was_residual = false;
                }
                cell.longest_starved_seconds =
                    std::max(cell.longest_starved_seconds, now - last_fed_seconds);
                starving = true;
            }

            if (id == 0) {
                for (const detect::Track& track : detector.tracks()) {
                    if (track.state == detect::TrackState::Live) {
                        id = track.id;
                        break;
                    }
                }
            }
        }

        cell.starved_at_end = starving;
        cell.born = detector.stats().tracks_born;
        cell.dropped = detector.stats().tracks_dropped;
        for (const detect::Track& track : detector.tracks()) {
            if (id != 0 && track.id == id) {
                cell.kept = true;
            }
        }
        return cell;
    };

    // Two rates under the window's lower edge, two straddling it, and three
    // above. The depths reach 40 dB, which leaves the emitter 20 dB over the
    // detection threshold at the bottom of the deepest fade.
    // 13.3 dB/s is in the list because it is the number the header used to
    // carry as the bar, so the row for 30 dB at 10 dB/s and the column for
    // 13.3 both sit where a reader can check the retraction against the
    // measurement instead of taking it on trust.
    constexpr double kRates[] = {2.0, 3.0, 3.2, 3.3, 3.6, 4.343, 6.0, 10.0, 13.3};
    constexpr double kDepths[] = {8.0, 13.0, 16.0, 20.0, 25.0, 30.0, 40.0};

    std::println("");
    std::println("residual suppression against the {:.1f} s hold, at the shipped second of "
                 "averaging",
                 hold_seconds);
    std::println("  columns are fade rate in dB/s, rows are fade depth in dB, cells are the "
                 "longest");
    std::println("  stretch in seconds with no candidate published; * marks a lost track");
    std::string header = std::format("{:>7}", "depth");
    for (const double rate : kRates) {
        header += std::format("{:>9.2f}", rate);
    }
    std::println("{}", header);

    for (const double depth : kDepths) {
        std::string row = std::format("{:>7.0f}", depth);
        for (const double rate : kRates) {
            const Cell cell = measure(depth, rate, kTailSeconds);
            row += std::format("{:>8.2f}{}", cell.longest_starved_seconds,
                               cell.kept ? ' ' : '*');

            INFO("depth " << depth << " dB at " << rate << " dB/s, fade " << cell.fade_seconds
                          << " s, starved " << cell.longest_starved_seconds << " s, born "
                          << cell.born << ", dropped " << cell.dropped);

            // Starvation is the residual rule's doing and not the signal
            // sinking under the detection threshold, which would make the
            // whole measurement about something else.
            CHECK(cell.starvation_was_residual);

            // The mechanism. A track is dropped at the first decision where
            // it has gone longer than the hold without a detection, so the
            // starved stretch and the hold decide it between them and
            // nothing else does. Confidence cannot reach drop_confidence
            // first: at the shipped half life a saturated track needs 4.3 s
            // of silence to fall to 0.05 and the hold is 3.0.
            const bool over_hold = cell.longest_starved_seconds > hold_seconds;
            CHECK(cell.kept == !over_hold);
            CHECK((cell.dropped > 0) == over_hold);

            if (cell.kept) {
                // Survival only means something if the stretch CLOSED. Still
                // starving at the last frame means the hold had not expired
                // yet, which is a shorter run rather than a surviving track.
                CHECK_FALSE(cell.starved_at_end);
                CHECK(cell.born == 1);
            }
        }
        std::println("{}", row);
    }

    // AND THE TAIL IS PART OF THE MEASUREMENT, not a detail of how long the
    // case happens to run for.
    //
    // 30 dB over three seconds is 10 dB/s, and it is the cell the header
    // called a survivor. The ladder that certified it gave itself one second
    // after the fade, which stops the frames 0.2 s before the hold expires,
    // so it recorded a track that had not been dropped YET and read that as a
    // track that was kept. The same cell with a tail long enough to let the
    // hold run loses it.
    //
    // This pair stays here so that shortening the tail fails a case instead
    // of quietly making the rest of this file agree with itself again.
    const Cell truncated = measure(30.0, 10.0, 1.0);
    const Cell honest = measure(30.0, 10.0, kTailSeconds);
    std::println("  30 dB at 10 dB/s: starved {:.2f} s with a 1 s tail ({}), {:.2f} s with a "
                 "{:.0f} s tail ({})",
                 truncated.longest_starved_seconds, truncated.kept ? "kept" : "lost",
                 honest.longest_starved_seconds, kTailSeconds, honest.kept ? "kept" : "lost");

    CHECK(truncated.kept);
    CHECK(truncated.starved_at_end);
    CHECK(truncated.longest_starved_seconds < hold_seconds);
    CHECK_FALSE(honest.kept);
    CHECK(honest.longest_starved_seconds > hold_seconds);
}

// THE TWO-EMITTER CASE, which the surface above cannot reach at all.
//
// Every cell of that sweep is ONE emitter, so the band the rule measures holds
// nothing but the thing that is fading and the whole cost of the rule is the
// starvation that surface prints. Two emitters closer together than
// split_gap_bins are one candidate, and that is a different question with a
// different answer.
//
// The mean per-bin excess over a band follows whichever emitter carries the
// power. When the loud one stops, the mean falls at exactly the rate an
// emptying average falls at, and goes on doing so until the loud one's
// residual has come down to the quiet one's level: the separation in
// decibels, at 4.343 dB/s. The candidate withheld through all of that is the
// one describing the quiet emitter, which never stopped.
//
// So what this costs is not starvation of a fading signal. It is a
// transmitter at full strength, never interrupted, withheld for as long as
// its dead neighbour takes to empty, while candidates_residual increments the
// whole time and reads as the rule working. Measured here without the part
// test: 5.51 s with no candidate over the quiet emitter and 2.81 s with no
// track over it, against a 3.00 s hold.
//
// The two numbers this prints are the measurement. The assertions are that
// neither reaches the hold, which is the mechanism: what loses the track is
// going longer than the hold with no detection, and nothing else.
TEST_CASE("a transmitter beside one that stopped is not withheld with it", "[detect]") {
    constexpr std::uint64_t kSeed = 41209;
    INFO("seed " << kSeed);

    // Two bins of bare noise between them, under the eight split_gap_bins
    // needs, so the search hands back one band across the pair rather than
    // two and the splitter leaves it alone until the loud one is far enough
    // down for the gap to show. Twenty decibels of separation, so the loud
    // one's residual takes 4.6 s to reach the quiet one's level against a
    // 3.0 s hold.
    constexpr std::size_t kLoudCentre = 480;   // bins 464..496
    constexpr std::size_t kLoudWidth = 33;
    constexpr std::size_t kQuietCentre = 502;  // bins 499..505
    constexpr std::size_t kQuietWidth = 7;
    constexpr std::uint32_t kQuietFirstBin = 499;
    constexpr std::uint32_t kQuietLastBin = 505;

    constexpr Emitter kLoud{
        .centre_bin = kLoudCentre, .width_bins = kLoudWidth, .snr_2500_db = 60.0};
    constexpr Emitter kQuiet{
        .centre_bin = kQuietCentre, .width_bins = kQuietWidth, .snr_2500_db = 40.0};

    // Under the hold, so the child of a merge is not dropped for being merged
    // too long, which is a different rule and would mask this one.
    constexpr double kTogetherSeconds = 1.5;
    constexpr double kAfterSeconds = 10.0;

    Scene scene(-90.0, kSeed);
    detect::DetectorConfig config = base_config();
    config.average_seconds = 1.0;
    config.decision_interval_seconds = 0.1;

    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector detector = std::move(*made);

    // The quiet one alone first, so it has an id before the loud one arrives
    // and the pair becomes one band.
    scene.set({kQuiet});
    run_for(detector, scene, 3.0);
    const detect::Track* alone = find_near(detector, scene.frequency_of(kQuietCentre), 6000);
    REQUIRE(alone != nullptr);
    const std::uint64_t id = alone->id;

    scene.set({kLoud, kQuiet});
    run_for(detector, scene, kTogetherSeconds);

    // The loud one stops. The quiet one does not, and nothing below touches
    // the scene again.
    scene.set({kQuiet});

    const double quiet_low_hz = static_cast<double>(scene.frequency_of(kQuietFirstBin));
    const double quiet_high_hz = static_cast<double>(scene.frequency_of(kQuietLastBin));

    const std::uint64_t residual_before = detector.stats().candidates_residual;
    std::uint64_t seen_decisions = detector.stats().decisions;
    double last_candidate = 0.0;
    double last_track = 0.0;
    double longest_blank = 0.0;
    double longest_unlisted = 0.0;
    bool covered_at_end = false;

    const auto frames = static_cast<std::size_t>(std::llround(kAfterSeconds / kFrameSeconds));
    for (std::size_t i = 0; i < frames; ++i) {
        auto fed = detector.consume(scene.next());
        if (!fed) {
            FAIL("consume refused a frame: " << fed.error().message);
        }
        if (detector.stats().decisions == seen_decisions) {
            continue;
        }
        seen_decisions = detector.stats().decisions;

        const double now = static_cast<double>(i + 1) * kFrameSeconds;

        covered_at_end = false;
        for (const detect::Candidate& candidate : detector.candidates()) {
            if (candidate.last_bin >= detector_bin(kQuietFirstBin) &&
                candidate.first_bin <= detector_bin(kQuietLastBin)) {
                covered_at_end = true;
                break;
            }
        }
        if (covered_at_end) {
            last_candidate = now;
        } else {
            longest_blank = std::max(longest_blank, now - last_candidate);
        }

        bool listed = false;
        for (const detect::Track& track : detector.tracks()) {
            const double half = 0.5 * static_cast<double>(track.bandwidth);
            if (static_cast<double>(track.center) + half >= quiet_low_hz &&
                static_cast<double>(track.center) - half <= quiet_high_hz) {
                listed = true;
                break;
            }
        }
        if (listed) {
            last_track = now;
        } else {
            longest_unlisted = std::max(longest_unlisted, now - last_track);
        }
    }

    const double hold_seconds = config.bootstrap_hold_seconds;
    const detect::Track* after = find_near(detector, scene.frequency_of(kQuietCentre), 6000);

    std::println("");
    std::println("a 40 dB emitter 2 bins from a 60 dB one that stops, against the {:.1f} s hold",
                 hold_seconds);
    std::println("  longest stretch with no candidate over it: {:.2f} s", longest_blank);
    std::println("  longest stretch with no track over it:     {:.2f} s", longest_unlisted);
    std::println("  candidates withheld after the stop:        {}",
                 detector.stats().candidates_residual - residual_before);

    INFO(describe(detector));
    INFO("longest stretch with no candidate over the quiet emitter: " << longest_blank
                                                                      << " s against a "
                                                                      << hold_seconds << " s hold");
    INFO("longest stretch with no track over it: " << longest_unlisted << " s");
    INFO("candidates withheld after the stop: "
         << detector.stats().candidates_residual - residual_before);
    INFO("the quiet emitter's id before the loud one arrived: " << id);

    // The measurement the rest follows from: the quiet emitter is never left
    // without a candidate for anything like the hold, so the loud one's
    // residual cannot take its track with it. Measured 0.00 s, because the
    // part of the band that is the quiet emitter alone never falls and the
    // rule never fires on the pair.
    CHECK(longest_blank < hold_seconds);
    CHECK(covered_at_end);

    // And the consequence, which is the one an operator sees. The row over
    // the quiet emitter is never gone for anything like the hold: measured
    // 0.10 s, a single decision at the handover described below.
    CHECK(longest_unlisted < hold_seconds);
    REQUIRE(after != nullptr);
    CHECK(after->state == detect::TrackState::Live);

    // The id is NOT asserted, and the reason is a different rule. When the
    // band finally splits, the merged track's id goes to whichever piece
    // matches its width best, which is the loud one's remnant, and the quiet
    // emitter takes a fresh id: that is the merge and split rule the case
    // below covers, it happens with a track over the emitter at every
    // decision, and it is not this rule withholding anything.
}

// THE BOTTOM OF THE SPAN, which the part test above could not reach at all.
//
// The part test splits a run's support into kResidualParts equal parts and
// asks whether each of them fell. A support narrower than the part count
// gives one-bin parts, several of them naming the same bin, and that is
// documented and intended. What was not intended is what the arithmetic did
// at bin 0: the high edge of a part was computed as
// first + span*(p+1)/kResidualParts - 1 in uint32, which is first - 1 when
// the quotient is zero, and at first == 0 that is 0xFFFFFFFF rather than
// something std::max could pull back up. level_of clamps it to the last bin,
// so part zero of a narrow candidate at the bottom of the span was the mean
// over the WHOLE spectrum.
//
// That reads as a part that never falls, because a mean over a thousand bins
// of noise does not move when six of them empty out, so the uniformity test
// could never pass and the residual rule could never fire. The bug is a rule
// switched off at one edge of the span and nowhere else, which is the
// hardest kind to see: the detector goes on publishing a station that
// stopped, at full confidence, and everything about the output looks like a
// station that is still transmitting.
//
// The case is written as a pair, same emitter at two positions, because a
// single position measures the rule and not the edge. The bottom one has to
// behave like the middle one; asserting an absolute suppression time instead
// would pass the day someone broke the rule in both places.
//
// Measured 2026-09-20 with the underflow in place: the emitter at bin 0 kept
// producing a candidate for 2.68 s after it stopped and kept a published row
// for 5.59 s, against 0.29 s and 3.20 s for the same emitter mid-span. Two
// and a half seconds of a station that had stopped, past a 3.0 s hold, at
// one end of the span only. With it fixed, 0.39 s and 3.30 s.
TEST_CASE("a narrow candidate at bin zero is measured in parts of itself", "[detect]") {
    constexpr std::uint64_t kSeed = 7719;
    INFO("seed " << kSeed);

    // Six bins, under the eight kResidualParts wants, which is what puts
    // part zero's quotient at zero and reaches the underflow. Centred so the
    // emitter occupies the detector's bins 0..5 at the edge, and the frame's
    // 497..502 in the middle.
    constexpr std::size_t kWidth = 6;
    constexpr std::size_t kEdgeCentre = kBandBottom + 3;
    constexpr std::size_t kMiddleCentre = 500;
    constexpr double kSnrDb = 18.0;

    // A wide station at the top of the span that never stops, and the reason
    // it is here is the arithmetic rather than realism.
    //
    // The band the underflow reaches is bin 0 to the last bin, so what the
    // broken part measures is the mean excess over the WHOLE span. On an
    // otherwise empty span that mean is mostly the test emitter's own power,
    // it falls with it, and the broken part passes the uniformity test for
    // the wrong reason: measured at 30 dB on an empty span, the left and
    // right columns agreed to within one decision with the underflow still
    // in place. The bug needs a span whose total excess is not the emitter
    // under test, which is every real span an operator points a radio at.
    //
    // Far enough from both positions that neither the splitter nor growth
    // can join them: 128 bins of seed at bin 850 reaches 128 bins each way,
    // which stops at 658 against the middle emitter's 502.
    constexpr std::size_t kBallastCentre = 850;
    constexpr std::size_t kBallastWidth = 128;
    constexpr double kBallastSnrDb = 35.0;

    constexpr double kOnSeconds = 3.0;
    constexpr double kAfterSeconds = 8.0;
    constexpr double kDecisionSeconds = 0.1;

    struct Outcome {
        std::uint32_t narrowest_first_bin = 0xFFFF'FFFFU;
        std::uint32_t widest_span = 0;
        std::uint64_t degenerate = 0;
        double candidate_seconds = 0.0;
        double published_seconds = 0.0;
        bool saw_candidate = false;
    };

    const auto measure = [](std::size_t centre_bin) {
        Outcome outcome;

        Scene scene(-90.0, kSeed);
        detect::DetectorConfig config = base_config();
        config.average_seconds = 1.0;
        config.decision_interval_seconds = kDecisionSeconds;

        auto made = detect::Detector::create(config, scene.geometry());
        REQUIRE(made);
        detect::Detector detector = std::move(*made);

        constexpr Emitter kBallast{.centre_bin = kBallastCentre,
                                   .width_bins = kBallastWidth,
                                   .snr_2500_db = kBallastSnrDb};
        const Emitter emitter{
            .centre_bin = centre_bin, .width_bins = kWidth, .snr_2500_db = kSnrDb};
        scene.set({kBallast, emitter});
        run_for(detector, scene, kOnSeconds);

        const auto first_bin = static_cast<std::uint32_t>(centre_bin - kWidth / 2);
        const auto last_bin = static_cast<std::uint32_t>(first_bin + kWidth - 1);

        // The geometry the rule will run on, read while the emitter is still
        // transmitting. This is the half of the case that says the shape is
        // reachable rather than hypothetical.
        for (const detect::Candidate& candidate : detector.candidates()) {
            if (candidate.last_bin < detector_bin(first_bin) ||
                candidate.first_bin > detector_bin(last_bin)) {
                continue;
            }
            outcome.saw_candidate = true;
            outcome.narrowest_first_bin =
                std::min(outcome.narrowest_first_bin, candidate.first_bin);
            outcome.widest_span =
                std::max(outcome.widest_span, candidate.last_bin - candidate.first_bin + 1U);
        }

        const std::uint64_t degenerate_before = detector.stats().residual_parts_degenerate;

        // Only the narrow one stops. The ballast carries on, which is what
        // keeps the whole-span mean the broken part reads from following the
        // emitter under test down.
        scene.set({kBallast});

        std::uint64_t seen_decisions = detector.stats().decisions;
        const auto frames = static_cast<std::size_t>(std::llround(kAfterSeconds / kFrameSeconds));
        const double low_hz = static_cast<double>(scene.frequency_of(first_bin));
        const double high_hz = static_cast<double>(scene.frequency_of(last_bin));

        for (std::size_t i = 0; i < frames; ++i) {
            auto fed = detector.consume(scene.next());
            if (!fed) {
                FAIL("consume refused a frame: " << fed.error().message);
            }
            if (detector.stats().decisions == seen_decisions) {
                continue;
            }
            seen_decisions = detector.stats().decisions;

            const double now = static_cast<double>(i + 1) * kFrameSeconds;

            // candidates() is what survived reject_residual, so the last
            // decision one covers the band is the decision the rule caught
            // up with the residual. That is the mechanism, measured on this
            // band and not on the global counter, which a noise crossing
            // anywhere in the span also increments.
            for (const detect::Candidate& candidate : detector.candidates()) {
                if (candidate.last_bin >= detector_bin(first_bin) &&
                    candidate.first_bin <= detector_bin(last_bin)) {
                    outcome.candidate_seconds = now;
                    break;
                }
            }

            for (const detect::Track& track : detector.tracks()) {
                const double half = 0.5 * static_cast<double>(track.bandwidth);
                if (static_cast<double>(track.center) + half >= low_hz &&
                    static_cast<double>(track.center) - half <= high_hz) {
                    outcome.published_seconds = now;
                    break;
                }
            }
        }

        outcome.degenerate = detector.stats().residual_parts_degenerate - degenerate_before;
        return outcome;
    };

    const Outcome edge = measure(kEdgeCentre);
    const Outcome middle = measure(kMiddleCentre);

    std::println("");
    std::println("a {} bin emitter at {:.0f} dB, stopped, at two positions in the span", kWidth,
                 kSnrDb);
    std::println("  at bin 0:  first_bin {}, span {}, {} one-bin part tests, last candidate "
                 "{:.2f} s after the stop, last published row {:.2f} s",
                 edge.narrowest_first_bin, edge.widest_span, edge.degenerate,
                 edge.candidate_seconds, edge.published_seconds);
    std::println("  mid-span:  first_bin {}, span {}, {} one-bin part tests, last candidate "
                 "{:.2f} s after the stop, last published row {:.2f} s",
                 middle.narrowest_first_bin, middle.widest_span, middle.degenerate,
                 middle.candidate_seconds, middle.published_seconds);

    INFO("edge first_bin " << edge.narrowest_first_bin << " span " << edge.widest_span
                           << " last candidate " << edge.candidate_seconds << " s published "
                           << edge.published_seconds << " s");
    INFO("middle first_bin " << middle.narrowest_first_bin << " span " << middle.widest_span
                             << " last candidate " << middle.candidate_seconds << " s published "
                             << middle.published_seconds << " s");

    // The shape exists. A candidate that starts at bin 0 and is narrower than
    // kResidualParts is what the search hands back for an emitter at the
    // bottom of the span, so the arithmetic above runs on real input.
    REQUIRE(edge.saw_candidate);
    REQUIRE(middle.saw_candidate);
    CHECK(edge.narrowest_first_bin == 0);
    CHECK(edge.widest_span < detect::kResidualParts);
    CHECK(middle.widest_span < detect::kResidualParts);

    // Both are narrower than the part count, so both run the degenerate
    // one-bin part test and both say so. A count of zero on either side would
    // mean the case stopped exercising the arithmetic it was written for.
    CHECK(edge.degenerate > 0);
    CHECK(middle.degenerate > 0);

    // And the rule reaches the edge. Both columns are compared against each
    // other rather than against a constant, so the assertion is about the
    // edge and not about how long the rule takes: a constant would also pass
    // the day somebody switched the rule off in both places.
    //
    // Two decisions of slack on each, because the two positions sit under
    // different noise and a run can start one decision apart.
    CHECK(edge.candidate_seconds <= middle.candidate_seconds + 2.0 * kDecisionSeconds);
    CHECK(edge.published_seconds <= middle.published_seconds + 2.0 * kDecisionSeconds);

    // Neither may still be there when the window closes, or the figures above
    // are lower bounds and the comparison between them means nothing.
    CHECK(edge.published_seconds < kAfterSeconds);
    CHECK(middle.published_seconds < kAfterSeconds);
}

TEST_CASE("two signals merge into one track and split back into two", "[detect]") {
    constexpr std::uint64_t kSeed = 86420;
    INFO("seed " << kSeed);

    // Far enough apart that the gap between them is real noise, which is what
    // keeps the summed-bin search from preferring the pair. 60 bins of centre
    // separation at 1 kHz bins with two 15-bin signals leaves 45 bins of
    // silence between them.
    constexpr std::size_t kLeftBin = 420;
    constexpr std::size_t kRightBin = 480;
    const Emitter left{.centre_bin = kLeftBin, .width_bins = 15, .snr_2500_db = 22.0};
    const Emitter right{.centre_bin = kRightBin, .width_bins = 15, .snr_2500_db = 20.0};

    // One signal across both of them and the gap, which is what a wideband
    // transmission starting up on top of two narrow ones looks like.
    const Emitter merged{.centre_bin = (kLeftBin + kRightBin) / 2,
                         .width_bins = 91,
                         .snr_2500_db = 26.0};

    Scene scene(-90.0, kSeed);
    scene.set({left, right});

    detect::DetectorConfig config = base_config();
    // A short average so the scene changing is over inside two decisions.
    // With a longer one the transition itself lasts longer than the birth
    // rule and throws off a short-lived track of its own, which is real
    // behaviour and is not what this case is about. The threshold rises with
    // the shortened average for the reason the hold case gives.
    config.average_seconds = 0.05;
    config.detection_threshold_db = 14.0;
    config.bootstrap_hold_seconds = 2.0;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 1.5);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 2);
    const std::uint64_t left_id = detector.tracks()[0].id;
    const std::uint64_t right_id = detector.tracks()[1].id;
    CHECK(left_id != right_id);
    CHECK(detector.tracks()[0].center < detector.tracks()[1].center);

    // The merge. One candidate now covers both bands, so the assignment has
    // two tracks wanting one candidate. Without a one-to-one rule both claim
    // it and both look confirmed; with one, the older keeps it and the other
    // becomes its child rather than being dropped and losing its id.
    scene.set({merged});
    run_for(detector, scene, 1.0);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 2);
    CHECK(detector.stats().merges >= 1);

    std::size_t live = 0;
    std::size_t merged_count = 0;
    std::uint64_t parent = 0;
    for (const detect::Track& track : detector.tracks()) {
        if (track.state == detect::TrackState::Live) {
            ++live;
            parent = track.id;
        }
        if (track.state == detect::TrackState::Merged) {
            ++merged_count;
        }
    }
    CHECK(live == 1);
    CHECK(merged_count == 1);
    for (const detect::Track& track : detector.tracks()) {
        if (track.state == detect::TrackState::Merged) {
            CHECK(track.merged_into == parent);
            // The hold clock runs the same as a held track's, so a merge
            // cannot keep a ghost alive indefinitely. What it suspends is
            // the confidence decay, because the parent's detection is
            // evidence that something is in the child's band.
            CHECK(track.silent_samples() > 0);
            CHECK(track.confidence > 0.9);
        }
    }
    // The older of the two is the one that kept the candidate.
    CHECK(parent == std::min(left_id, right_id));
    CHECK(detector.stats().tracks_dropped == 0);

    // The split. Both ids come back rather than one surviving and the other
    // being reborn with a number the operator has never seen.
    scene.set({left, right});
    run_for(detector, scene, 1.0);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 2);
    CHECK(detector.stats().splits >= 1);
    for (const detect::Track& track : detector.tracks()) {
        CHECK(track.state == detect::TrackState::Live);
        CHECK(track.merged_into == 0);
    }
    CHECK(detector.tracks()[0].id == left_id);
    CHECK(detector.tracks()[1].id == right_id);
}

TEST_CASE("assignment is one to one", "[detect]") {
    constexpr std::uint64_t kSeed = 11223;
    INFO("seed " << kSeed);

    // Six signals close enough together that several tracks are gated to
    // several candidates at once, which is where a rule that only tests
    // overlap hands the same candidate to two tracks.
    Scene scene(-90.0, kSeed);
    std::vector<Emitter> emitters;
    for (std::size_t i = 0; i < 6; ++i) {
        emitters.push_back(Emitter{.centre_bin = 300 + i * 60,
                                   .width_bins = 11,
                                   .snr_2500_db = 18.0 + static_cast<double>(i)});
    }
    scene.set(emitters);

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 6);

    // No two tracks on the same frequency, and every id distinct. Two tracks
    // both claiming one candidate shows up as exactly this.
    std::vector<std::uint64_t> ids;
    for (std::size_t i = 0; i < detector.tracks().size(); ++i) {
        ids.push_back(detector.tracks()[i].id);
        if (i > 0) {
            CHECK(detector.tracks()[i].center > detector.tracks()[i - 1].center);
        }
    }
    std::sort(ids.begin(), ids.end());
    CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end());

    for (std::size_t i = 0; i < 6; ++i) {
        const detect::Track* track = find_near(detector, scene.frequency_of(300 + i * 60), 2000);
        INFO("emitter " << i);
        REQUIRE(track != nullptr);
        CHECK(track->state == detect::TrackState::Live);
    }
}

TEST_CASE("a track at a coarse channel boundary does not flip channel on noise", "[detect]") {
    constexpr std::uint64_t kSeed = 99887;
    INFO("seed " << kSeed);

    // Channel spacing is 128 kHz on this grid, so the boundary between
    // channel 0 and channel 1 is at 64 kHz. bin_zero is -576 kHz and bins are
    // 1 kHz, so 64 kHz is bin 640. place() rounds to the nearest channel, so
    // a track sitting here flips every time the measurement crosses, and each
    // flip is a different tap table and a half-megabyte upload.
    constexpr std::size_t kBoundaryBin = 640;
    // Wide against the steps it is walked in. A signal that moves further
    // than a fraction of its own bandwidth between decisions leaves the tail
    // of the average behind it as a detection of its own, which is real and
    // is not what this case is measuring.
    constexpr std::size_t kWidthBins = 41;

    Scene scene(-90.0, kSeed);
    REQUIRE(scene.frequency_of(kBoundaryBin) == 64'000);

    detect::DetectorConfig config = base_config();
    config.average_seconds = 0.2;
    config.detection_threshold_db = 14.0;
    config.centre_smoothing = 1.0;  // no smoothing, so only the hysteresis is under test
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;

    const auto place = [&](std::size_t bin, double seconds) {
        scene.set({Emitter{.centre_bin = bin, .width_bins = kWidthBins, .snr_2500_db = 30.0}});
        run_for(detector, scene, seconds);
    };

    place(kBoundaryBin, 1.5);
    REQUIRE(detector.tracks().size() == 1);
    const std::uint32_t settled = detector.tracks()[0].channel;
    const std::uint64_t id = detector.tracks()[0].id;
    CHECK(detector.tracks()[0].channel_valid);
    CHECK(settled == 1);

    // Wobble across the boundary and back. Three bins is 3 kHz against a
    // 128 kHz channel, which is the size of move a measurement makes on its
    // own, and place() rounding alone flips the channel at every crossing:
    // 61 kHz rounds to channel 0 and 67 kHz to channel 1.
    for (int step = 0; step < 8; ++step) {
        place(step % 2 == 0 ? kBoundaryBin + 3 : kBoundaryBin - 3, 0.4);
        INFO(describe(detector));
        REQUIRE(detector.tracks().size() == 1);
        CHECK(detector.tracks()[0].id == id);
        CHECK(detector.tracks()[0].channel == settled);
    }

    // A real drift does change it, and the same track carries the change
    // rather than the old one being dropped and a new one born. Walked down
    // six bins at a time, because a signal that jumps further than its own
    // bandwidth in one decision is not a drift and is not what the
    // association rule is for.
    for (std::size_t bin = kBoundaryBin - 3; bin >= 596; bin -= 6) {
        place(bin, 0.3);
    }
    place(596, 0.8);
    INFO(describe(detector));
    REQUIRE(detector.tracks().size() == 1);
    CHECK(detector.tracks()[0].id == id);
    CHECK(detector.tracks()[0].channel != settled);
    CHECK(detector.tracks()[0].channel == 0);
}

TEST_CASE("the detector reads a sample index and never a clock", "[detect]") {
    constexpr std::uint64_t kSeed = 60606;
    INFO("seed " << kSeed);

    // The same scene fed twice, once with the frames arriving at their own
    // indices and once with the whole stream started an hour in. Everything
    // but the absolute indices has to match, because a capture replayed from
    // the middle is the case retroactive tuning exists for.
    const auto run = [&](dsp::SampleIndex offset) {
        Scene scene(-90.0, kSeed);
        scene.set({Emitter{.centre_bin = 260, .width_bins = 17, .snr_2500_db = 19.0},
                   Emitter{.centre_bin = 730, .width_bins = 7, .snr_2500_db = 23.0}});
        auto made = detect::Detector::create(base_config(), scene.geometry());
        REQUIRE(made);
        std::vector<detect::Track> out;
        const auto frames = static_cast<std::size_t>(std::llround(3.0 / kFrameSeconds));
        for (std::size_t i = 0; i < frames; ++i) {
            engine::SpectrumFrame frame = scene.next();
            frame.start += offset;
            REQUIRE(made->consume(frame));
        }
        for (const detect::Track& track : made->tracks()) {
            out.push_back(track);
        }
        return out;
    };

    const std::vector<detect::Track> plain = run(0);
    const std::vector<detect::Track> shifted = run(dsp::SampleIndex{kRate} * 3600);

    REQUIRE(plain.size() == 2);
    REQUIRE(plain.size() == shifted.size());
    for (std::size_t i = 0; i < plain.size(); ++i) {
        CHECK(plain[i].id == shifted[i].id);
        CHECK(plain[i].center == shifted[i].center);
        CHECK(plain[i].bandwidth == shifted[i].bandwidth);
        CHECK(plain[i].snr_2500_db == shifted[i].snr_2500_db);
        CHECK(plain[i].confidence == shifted[i].confidence);
        CHECK(plain[i].age_samples() == shifted[i].age_samples());
    }
}

TEST_CASE("the source centre puts tracks on absolute frequency", "[detect]") {
    constexpr std::uint64_t kSeed = 70707;
    INFO("seed " << kSeed);

    constexpr dsp::Hertz kSourceCentre = 98'100'000;
    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = 600, .width_bins = 11, .snr_2500_db = 24.0}});

    detect::DetectorConfig config = base_config();
    config.source_center = kSourceCentre;
    auto made = detect::Detector::create(config, scene.geometry());
    REQUIRE(made);
    run_for(*made, scene, 3.0);

    INFO(describe(*made));
    REQUIRE(made->tracks().size() == 1);
    // docs/detection.md: the track carries absolute and converts at the call,
    // so that the detector and the command line cannot disagree about what a
    // number means.
    CHECK(std::abs(made->tracks()[0].center - (kSourceCentre + scene.frequency_of(600))) <= 1000);
}

// ---------------------------------------------------------------------------
// The margin measure, which is the calibrated number confidence is not
// ---------------------------------------------------------------------------

// Rejects the property that made confidence useless to threshold on. A column
// that reads the same for every detection is a bar with two positions, off and
// everything, and tests/rpc/test_rpc_detect.cpp had to raise the DETECTION
// threshold to manufacture any spread in it at all. This number has to order
// two signals that differ only in strength.
TEST_CASE("the margin measure orders two signals by how far they stood up",
          "[detect][margin]") {
    constexpr std::uint64_t kSeed = 5150;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = 200, .width_bins = 21, .snr_2500_db = 10.0},
               Emitter{.centre_bin = 600, .width_bins = 21, .snr_2500_db = 34.0}});

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;
    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    const detect::Track* weak = find_near(detector, scene.frequency_of(200), 5000);
    const detect::Track* strong = find_near(detector, scene.frequency_of(600), 5000);
    REQUIRE(weak != nullptr);
    REQUIRE(strong != nullptr);

    // Both have been detected in every decision, so the stopwatch cannot tell
    // them apart and says so here. That is not a defect in confidence, it is
    // the whole reason a second number exists.
    CHECK(weak->confidence == Approx(strong->confidence));

    // The margin can, and by a wide enough gap to put a bar between them.
    CHECK(weak->margin_confidence < strong->margin_confidence);
    CHECK(strong->margin_confidence - weak->margin_confidence > 0.2);

    // Both are above the threshold, so both are above a half.
    CHECK(weak->margin_confidence > 0.5);
    CHECK(strong->margin_confidence < 1.0);
}

// Rejects a margin taken against a constant rather than against the threshold
// the operator actually set. Raising the bar to 20 dB does not make a 34 dB
// signal weaker; it means what survived cleared a harder test, and the number
// has to fall to say so.
TEST_CASE("the margin is measured against the threshold in force",
          "[detect][margin]") {
    constexpr std::uint64_t kSeed = 60606;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = 400, .width_bins = 21, .snr_2500_db = 34.0}});

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;
    run_for(detector, scene, 4.0);

    const detect::Track* at_six = find_near(detector, scene.frequency_of(400), 5000);
    REQUIRE(at_six != nullptr);
    const double lenient = at_six->margin_confidence;

    REQUIRE(detector.set_thresholds(20.0, base_config().confidence_threshold));
    run_for(detector, scene, 4.0);

    INFO(describe(detector));
    const detect::Track* at_twenty = find_near(detector, scene.frequency_of(400), 5000);
    REQUIRE(at_twenty != nullptr);

    CHECK(at_twenty->margin_confidence < lenient);
}

// Rejects a margin that decays with the track. Confidence already answers "is
// this still here"; if both numbers fell together there would be nothing left
// answering "how strong was it when it was there".
//
// MEASURED BETWEEN TWO POINTS THAT ARE BOTH ALREADY HELD, which the first
// draft of this case got wrong and is worth writing down. Taking the reading
// the moment the signal stops compares a live track against a held one, and
// the margin has moved by then for a correct reason: the averaged spectrum
// drains over average_seconds, so for several decisions after the transmission
// ends the band is still detected, at a falling SNR, and the margin follows it
// down exactly as it should. What must not change is the margin of a track
// that is no longer being detected at all.
TEST_CASE("the margin does not decay while a track holds", "[detect][margin]") {
    constexpr std::uint64_t kSeed = 24601;
    INFO("seed " << kSeed);

    Scene scene(-90.0, kSeed);
    scene.set({Emitter{.centre_bin = 500, .width_bins = 21, .snr_2500_db = 30.0}});

    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;
    run_for(detector, scene, 4.0);

    const detect::Track* live = find_near(detector, scene.frequency_of(500), 5000);
    REQUIRE(live != nullptr);
    const double confidence_while_live = live->confidence;

    // The signal stops, and the average is given long enough to drain that the
    // band has stopped being detected.
    scene.silence();
    run_for(detector, scene, 1.2);

    const detect::Track* first = find_near(detector, scene.frequency_of(500), 5000);
    REQUIRE(first != nullptr);
    INFO(describe(detector));
    REQUIRE(first->state == detect::TrackState::Held);
    const double held_margin = first->margin_confidence;
    const double held_confidence = first->confidence;

    // More silence, still inside the hold.
    run_for(detector, scene, 0.4);

    const detect::Track* later = find_near(detector, scene.frequency_of(500), 5000);
    REQUIRE(later != nullptr);
    REQUIRE(later->state == detect::TrackState::Held);

    // The stopwatch has run down further and the margin has not moved at all.
    CHECK(later->confidence < held_confidence);
    CHECK(held_confidence < confidence_while_live);
    CHECK(later->margin_confidence == Approx(held_margin));
}

// ---- tier two: what a probe's answer may and may not change ---------------
//
// core/detect/tier_two.h hands every probe core/engine/probe.h finishes to
// Detector::record_probe. The rule docs/detection.md asks of that seam is the
// one characterise::may_drive_detection states: an answer it refuses is kept
// and changes nothing the detector reports. These cases hold both halves of
// that, with the family written by hand so the rule is what is under test and
// not the characteriser.

namespace {

[[nodiscard]] detect::ProbeFinding finding(detect::Classification family, double confidence,
                                           double symbol_rate_hz, bool drives) {
    detect::ProbeFinding out;
    out.family = family;
    out.confidence = confidence;
    out.symbol_rate_hz = symbol_rate_hz;
    out.may_drive_detection = drives;
    out.psk_without_symbol_rate =
        family == detect::Classification::Psk && symbol_rate_hz == 0.0;
    return out;
}

}  // namespace

TEST_CASE("a probe answer the characteriser refuses is kept and changes nothing reported",
          "[detect][tier-two]") {
    constexpr std::uint64_t kSeed = 31337;
    INFO("seed " << kSeed);

    // Two detectors on bit-identical frames: one is told what probes found and
    // the control is not. Everything the detector decides has to come out the
    // same in both, which is the whole of "a family does not drive anything".
    Scene probed_scene(-90.0, kSeed);
    Scene control_scene(-90.0, kSeed);
    const std::vector<Emitter> emitters = {
        Emitter{.centre_bin = 300, .width_bins = 5, .snr_2500_db = 25.0},
        Emitter{.centre_bin = 700, .width_bins = 21, .snr_2500_db = 25.0},
    };
    probed_scene.set(emitters);
    control_scene.set(emitters);

    auto probed_made = detect::Detector::create(base_config(), probed_scene.geometry());
    auto control_made = detect::Detector::create(base_config(), control_scene.geometry());
    REQUIRE(probed_made);
    REQUIRE(control_made);
    detect::Detector& probed = *probed_made;
    detect::Detector& control = *control_made;

    run_for(probed, probed_scene, 3.0);
    run_for(control, control_scene, 3.0);

    const detect::Track* narrow = find_near(probed, probed_scene.frequency_of(300), 5000);
    const detect::Track* wide = find_near(probed, probed_scene.frequency_of(700), 5000);
    REQUIRE(narrow != nullptr);
    REQUIRE(wide != nullptr);
    const std::uint64_t narrow_id = narrow->id;
    const std::uint64_t wide_id = wide->id;

    // A PSK call with no symbol rate, which may_drive_detection refuses, on
    // one; an unmodulated carrier it accepts, on the other.
    REQUIRE(probed.record_probe(narrow_id,
                                finding(detect::Classification::Psk, 0.5, 0.0, false)));
    REQUIRE(probed.record_probe(wide_id,
                                finding(detect::Classification::Unmodulated, 0.87, 0.0, true)));

    // Visible at once, before another decision.
    narrow = find_near(probed, probed_scene.frequency_of(300), 5000);
    wide = find_near(probed, probed_scene.frequency_of(700), 5000);
    REQUIRE(narrow != nullptr);
    REQUIRE(wide != nullptr);
    CHECK(narrow->classification == detect::Classification::Unknown);
    CHECK(narrow->classified_at == 0);
    CHECK(narrow->probes == 1);
    CHECK(narrow->last_probe.family == detect::Classification::Psk);
    CHECK(narrow->last_probe.psk_without_symbol_rate);
    CHECK(wide->classification == detect::Classification::Unmodulated);
    CHECK(wide->classification_confidence == Approx(0.87));
    CHECK(wide->classified_at == probed.last_decision());

    // And carried through the decisions after it.
    run_for(probed, probed_scene, 2.0);
    run_for(control, control_scene, 2.0);
    wide = find_near(probed, probed_scene.frequency_of(700), 5000);
    REQUIRE(wide != nullptr);
    CHECK(wide->id == wide_id);
    CHECK(wide->classification == detect::Classification::Unmodulated);

    // A later refused answer leaves the accepted family alone; a later
    // accepted one replaces it.
    REQUIRE(probed.record_probe(wide_id, finding(detect::Classification::Unknown, 0.0, 0.0, false)));
    wide = find_near(probed, probed_scene.frequency_of(700), 5000);
    REQUIRE(wide != nullptr);
    CHECK(wide->classification == detect::Classification::Unmodulated);
    CHECK(wide->last_probe.family == detect::Classification::Unknown);
    CHECK(wide->probes == 2);
    REQUIRE(probed.record_probe(wide_id, finding(detect::Classification::Psk, 0.99, 1200.0, true)));
    wide = find_near(probed, probed_scene.frequency_of(700), 5000);
    REQUIRE(wide != nullptr);
    CHECK(wide->classification == detect::Classification::Psk);
    CHECK(wide->symbol_rate_hz == Approx(1200.0));

    // Nothing the detector decided moved.
    INFO("probed: " << describe(probed));
    INFO("control: " << describe(control));
    REQUIRE(probed.tracks().size() == control.tracks().size());
    for (std::size_t i = 0; i < probed.tracks().size(); ++i) {
        const detect::Track& a = probed.tracks()[i];
        const detect::Track& b = control.tracks()[i];
        CHECK(a.id == b.id);
        CHECK(a.state == b.state);
        CHECK(a.center == b.center);
        CHECK(a.bandwidth == b.bandwidth);
        CHECK(a.confidence == b.confidence);
        CHECK(a.margin_confidence == b.margin_confidence);
    }
    CHECK(probed.stats().tracks_born == control.stats().tracks_born);
    CHECK(probed.stats().tracks_dropped == control.stats().tracks_dropped);

    // A probe that outlived its track is refused rather than filed anywhere.
    CHECK_FALSE(probed.record_probe(999'999, finding(detect::Classification::Fsk, 1.0, 0.0, true)));
}

TEST_CASE("tier two probes the oldest unclassified live track first", "[detect][tier-two]") {
    constexpr dsp::SampleRate kScheduleRate = 1'000'000;
    const auto track = [](std::uint64_t id, dsp::SampleIndex born, detect::TrackState state,
                          detect::Classification family) {
        detect::Track out;
        out.id = id;
        out.state = state;
        out.first_seen = born;
        out.classification = family;
        return out;
    };

    const std::vector<detect::Track> tracks = {
        track(1, 5'000'000, detect::TrackState::Live, detect::Classification::Unknown),
        track(2, 1'000'000, detect::TrackState::Live, detect::Classification::Unknown),
        track(3, 2'000'000, detect::TrackState::Held, detect::Classification::Unknown),
        track(4, 500'000, detect::TrackState::Live, detect::Classification::Psk),
        track(5, 3'000'000, detect::TrackState::Merged, detect::Classification::Unknown),
        track(6, 4'000'000, detect::TrackState::Live, detect::Classification::Unknown),
        track(7, 100'000, detect::TrackState::Live, detect::Classification::Unknown),
    };

    SECTION("never probed, oldest first; held, merged and named tracks are left alone") {
        const auto chosen =
            detect::TierTwo::pick(tracks, {}, {}, 8, 10'000'000, kScheduleRate, 10.0);
        CHECK(chosen == std::vector<std::uint64_t>{7, 2, 6, 1});
    }
    SECTION("no more than the pool has free, and not what is already in flight") {
        const std::uint64_t in_flight[] = {7};
        const std::unordered_map<std::uint64_t, dsp::SampleIndex> attempts = {{7, 9'000'000}};
        const auto chosen =
            detect::TierTwo::pick(tracks, attempts, in_flight, 2, 10'000'000, kScheduleRate, 10.0);
        CHECK(chosen == std::vector<std::uint64_t>{2, 6});
    }
    SECTION("a track already asked about waits out the interval, behind every new one") {
        const std::unordered_map<std::uint64_t, dsp::SampleIndex> attempts = {
            {7, 1'000'000}, {2, 5'000'000}, {6, 12'000'000}};
        // At 16 s: 7 was asked at 1 s and is due, 2 at 5 s and is due, 6 at
        // 12 s and is not. 1 has never been asked and goes before both.
        const auto chosen =
            detect::TierTwo::pick(tracks, attempts, {}, 8, 16'000'000, kScheduleRate, 10.0);
        CHECK(chosen == std::vector<std::uint64_t>{1, 7, 2});
    }
}

// REJECTS: a schedule that hands the pool to the oldest track while a
// stronger or viewed one waits, that re-looks before a first look, or that
// lets a weak track wait past the starvation bound. The 2026-11-03 change,
// docs/detection.md "Which detection tier two looks at first".
TEST_CASE("tier two looks at viewed, strong and new tracks first, and starves none",
          "[detect][tier-two]") {
    constexpr dsp::SampleRate kPickRate = 1'000'000;
    const auto track = [](std::uint64_t id, dsp::SampleIndex born, double snr,
                          dsp::Hertz center) {
        detect::Track out;
        out.id = id;
        out.state = detect::TrackState::Live;
        out.first_seen = born;
        out.snr_2500_db = snr;
        out.center = center;
        out.bandwidth = 2'000;
        return out;
    };

    SECTION("strong before weak, whatever their age") {
        const std::vector<detect::Track> tracks = {
            track(1, 1'000'000, 3.0, 100'000), track(2, 2'000'000, 30.0, 200'000),
            track(3, 3'000'000, 12.0, 300'000)};
        CHECK(detect::TierTwo::pick(tracks, {}, {}, 8, 5'000'000, kPickRate, 10.0) ==
              std::vector<std::uint64_t>{2, 3, 1});
    }
    SECTION("viewed before unviewed, even when weaker") {
        const std::vector<detect::Track> tracks = {
            track(1, 1'000'000, 30.0, 100'000), track(2, 2'000'000, 5.0, 500'000)};
        const detect::ViewedSpan view[] = {{450'000, 550'000}};
        CHECK(detect::TierTwo::pick(tracks, {}, {}, 8, 5'000'000, kPickRate, 10.0, 15.0, view) ==
              std::vector<std::uint64_t>{2, 1});
    }
    SECTION("a never-probed track before a stronger re-look") {
        const std::vector<detect::Track> tracks = {
            track(1, 1'000'000, 30.0, 100'000), track(2, 2'000'000, 5.0, 200'000)};
        const std::unordered_map<std::uint64_t, dsp::SampleIndex> attempts = {{1, 1'000'000}};
        CHECK(detect::TierTwo::pick(tracks, attempts, {}, 8, 12'000'000, kPickRate, 10.0) ==
              std::vector<std::uint64_t>{2, 1});
    }
    SECTION("a track eligible past the bound goes ahead of stronger and viewed ones") {
        const std::vector<detect::Track> tracks = {
            track(1, 1'000'000, 3.0, 100'000), track(2, 15'000'000, 30.0, 500'000)};
        const detect::ViewedSpan view[] = {{450'000, 550'000}};
        // At 15.9 s the weak track has waited 14.9 s, inside the bound.
        CHECK(detect::TierTwo::pick(tracks, {}, {}, 8, 15'900'000, kPickRate, 10.0, 15.0, view) ==
              std::vector<std::uint64_t>{2, 1});
        // At 16 s it has waited 15 s and goes first.
        CHECK(detect::TierTwo::pick(tracks, {}, {}, 1, 16'000'000, kPickRate, 10.0, 15.0, view) ==
              std::vector<std::uint64_t>{1});
    }
    SECTION("a re-look starves from when it fell due, not from its last look") {
        const std::vector<detect::Track> tracks = {
            track(1, 0, 3.0, 100'000), track(2, 20'000'000, 30.0, 200'000)};
        // 1 was looked at 2 s in and fell due at 12 s. At 26 s it has waited
        // 14 s and the new strong track goes first; at 27 s it is starved.
        const std::unordered_map<std::uint64_t, dsp::SampleIndex> attempts = {{1, 2'000'000}};
        CHECK(detect::TierTwo::pick(tracks, attempts, {}, 1, 26'000'000, kPickRate, 10.0) ==
              std::vector<std::uint64_t>{2});
        CHECK(detect::TierTwo::pick(tracks, attempts, {}, 1, 27'000'000, kPickRate, 10.0) ==
              std::vector<std::uint64_t>{1});
    }
}

// REJECTS: a merged schedule that puts a re-look ahead of an owed dwell or a
// dwell ahead of a first look, that lets a dwell wait past the starvation
// bound, that drops a starved look's wait when its dwell replaces it, or that
// loses which entries are dwells when it cuts the list to the pool.
TEST_CASE("tier two ranks identification dwells with the classification looks",
          "[detect][tier-two]") {
    constexpr dsp::SampleIndex kSecond = 1'000'000;
    constexpr dsp::SampleIndex kStarve = 15 * kSecond;
    const auto entry = [](std::uint64_t tag, int tier, double snr, dsp::SampleIndex since) {
        return detect::ScheduleEntry{
            .tag = tag, .tier = tier, .snr_db = snr, .key = since, .waiting_since = since};
    };
    const auto tags = [](const std::vector<detect::ScheduleEntry>& list) {
        std::vector<std::uint64_t> out;
        for (const detect::ScheduleEntry& one : list) {
            out.push_back(one.tag);
        }
        return out;
    };
    const dsp::SampleIndex now = 20 * kSecond;

    SECTION("never probed, then a first dwell, then a re-look, whatever their SNR") {
        const std::vector<detect::ScheduleEntry> looks = {entry(1, 2, 40.0, 18 * kSecond),
                                                          entry(2, 0, 3.0, 18 * kSecond)};
        const detect::ScheduleEntry dwells[] = {entry(3, 1, 10.0, 18 * kSecond)};
        const auto chosen = detect::TierTwo::merge_schedule(looks, dwells, 8, now, kStarve);
        CHECK(tags(chosen) == std::vector<std::uint64_t>{2, 3, 1});
        CHECK_FALSE(chosen[0].identify);
        CHECK(chosen[1].identify);
        CHECK_FALSE(chosen[2].identify);
    }
    SECTION("a dwell replaces its own track's look") {
        const std::vector<detect::ScheduleEntry> looks = {entry(1, 2, 20.0, 18 * kSecond),
                                                          entry(2, 2, 10.0, 18 * kSecond)};
        const detect::ScheduleEntry dwells[] = {entry(1, 1, 20.0, 19 * kSecond)};
        const auto chosen = detect::TierTwo::merge_schedule(looks, dwells, 8, now, kStarve);
        REQUIRE(tags(chosen) == std::vector<std::uint64_t>{1, 2});
        CHECK(chosen[0].identify);
    }
    SECTION("a dwell owed past the bound goes ahead of a never-probed track") {
        const std::vector<detect::ScheduleEntry> looks = {entry(1, 0, 40.0, 19 * kSecond)};
        const detect::ScheduleEntry fresh[] = {entry(2, 1, 3.0, 6 * kSecond)};
        CHECK(tags(detect::TierTwo::merge_schedule(looks, fresh, 8, now, kStarve)) ==
              std::vector<std::uint64_t>{1, 2});
        const detect::ScheduleEntry starved[] = {entry(2, 1, 3.0, 5 * kSecond)};
        CHECK(tags(detect::TierTwo::merge_schedule(looks, starved, 1, now, kStarve)) ==
              std::vector<std::uint64_t>{2});
    }
    SECTION("a dwell replacing a starved look keeps the look's wait") {
        const std::vector<detect::ScheduleEntry> looks = {entry(1, 2, 3.0, 2 * kSecond),
                                                          entry(2, 0, 40.0, 19 * kSecond)};
        const detect::ScheduleEntry dwells[] = {entry(1, 1, 3.0, now)};
        const auto chosen = detect::TierTwo::merge_schedule(looks, dwells, 1, now, kStarve);
        REQUIRE(tags(chosen) == std::vector<std::uint64_t>{1});
        CHECK(chosen[0].identify);
    }
    SECTION("cut to the pool, each entry still says whether it is a dwell") {
        const std::vector<detect::ScheduleEntry> looks = {
            entry(1, 0, 30.0, 18 * kSecond), entry(2, 0, 20.0, 18 * kSecond),
            entry(3, 2, 30.0, 18 * kSecond)};
        const detect::ScheduleEntry dwells[] = {entry(4, 1, 5.0, 18 * kSecond),
                                                entry(5, 2, 5.0, 18 * kSecond)};
        const auto chosen = detect::TierTwo::merge_schedule(looks, dwells, 3, now, kStarve);
        REQUIRE(tags(chosen) == std::vector<std::uint64_t>{1, 2, 4});
        CHECK_FALSE(chosen[0].identify);
        CHECK_FALSE(chosen[1].identify);
        CHECK(chosen[2].identify);
    }
}

// REJECTS: an identification schedule that spends the long dwell on a wide
// track, on one never probed, on one already identified, or on one that has
// had detect::kIdentifyDwells. WHAT THIS USED TO SAY at its end: "or twice on
// one", until an unverified dwell was given retries for GitHub issue #2.
TEST_CASE("tier two gives each narrow probed track a long dwell, oldest first",
          "[detect][tier-two]") {
    const auto track = [](std::uint64_t id, dsp::SampleIndex born, dsp::Hertz width,
                          std::uint32_t probes, identify::Protocol protocol) {
        detect::Track out;
        out.id = id;
        out.state = detect::TrackState::Live;
        out.first_seen = born;
        out.bandwidth = width;
        out.probes = probes;
        out.protocol = protocol;
        return out;
    };
    const std::vector<detect::Track> tracks = {
        track(1, 3'000, 250, 1, identify::Protocol::None),
        track(2, 1'000, 60, 1, identify::Protocol::None),
        track(3, 500, 8'000, 1, identify::Protocol::None),     // too wide
        track(4, 200, 60, 0, identify::Protocol::None),        // not probed yet
        track(5, 100, 60, 1, identify::Protocol::Psk31),       // already identified
        track(6, 50, 700, 2, identify::Protocol::None),
    };
    const std::unordered_map<std::uint64_t, std::uint32_t> spent = {{6, detect::kIdentifyDwells}};
    const std::uint64_t already[] = {1};
    const auto chosen = detect::TierTwo::pick_identify(tracks, spent, {}, already, 8);
    CHECK(chosen == std::vector<std::uint64_t>{2});

    const auto all = detect::TierTwo::pick_identify(tracks, {}, {}, {}, 8);
    CHECK(all == std::vector<std::uint64_t>{6, 2, 1});
    CHECK(detect::TierTwo::pick_identify(tracks, {}, {}, {}, 1) == std::vector<std::uint64_t>{6});
}

// REJECTS: a long dwell that came back unverified settling a narrow track's
// label for good, which is GitHub issue #2's RTTY reading 2FSK; and the
// opposite failure, a track that verified, or one that has had its bound,
// being dwelt on again.
TEST_CASE("tier two retries an unverified long dwell up to the bound and never a verified one",
          "[detect][tier-two]") {
    const auto track = [](std::uint64_t id, dsp::SampleIndex born, identify::Protocol protocol) {
        detect::Track out;
        out.id = id;
        out.state = detect::TrackState::Live;
        out.first_seen = born;
        out.bandwidth = 600;
        out.probes = 2;
        out.protocol = protocol;
        return out;
    };
    // 1 and 2 have had a dwell that verified nothing, 3 has had none, 4
    // verified RTTY on its first.
    const std::vector<detect::Track> tracks = {
        track(1, 100, identify::Protocol::None),
        track(2, 200, identify::Protocol::None),
        track(3, 300, identify::Protocol::None),
        track(4, 50, identify::Protocol::Rtty),
    };

    SECTION("a retry goes behind every first dwell, oldest first among retries") {
        const std::unordered_map<std::uint64_t, std::uint32_t> dwells = {{1, 1}, {2, 1}, {4, 1}};
        CHECK(detect::TierTwo::pick_identify(tracks, dwells, {}, {}, 8) ==
              std::vector<std::uint64_t>{3, 1, 2});
        CHECK(detect::TierTwo::pick_identify(tracks, dwells, {}, {}, 1) ==
              std::vector<std::uint64_t>{3});
    }
    SECTION("each unverified track is retried until it has had the bound, then never again") {
        for (std::uint32_t given = 1; given < detect::kIdentifyDwells; ++given) {
            const std::unordered_map<std::uint64_t, std::uint32_t> dwells = {{1, given},
                                                                             {3, 1}};
            const auto chosen = detect::TierTwo::pick_identify(tracks, dwells, {}, {}, 8);
            CHECK(std::find(chosen.begin(), chosen.end(), 1) != chosen.end());
        }
        const std::unordered_map<std::uint64_t, std::uint32_t> spent = {
            {1, detect::kIdentifyDwells}, {2, detect::kIdentifyDwells},
            {3, detect::kIdentifyDwells}};
        CHECK(detect::TierTwo::pick_identify(tracks, spent, {}, {}, 8).empty());
    }
    SECTION("a track that verified is not dwelt on again, however few it has had") {
        const std::unordered_map<std::uint64_t, std::uint32_t> dwells = {{4, 1}};
        const auto chosen = detect::TierTwo::pick_identify(tracks, dwells, {}, {}, 8);
        CHECK(std::find(chosen.begin(), chosen.end(), 4) == chosen.end());
    }
    SECTION("a retry waits for the dwell still collecting") {
        const std::unordered_map<std::uint64_t, std::uint32_t> dwells = {{1, 1}};
        const std::uint64_t in_flight[] = {1};
        const auto chosen = detect::TierTwo::pick_identify(tracks, dwells, in_flight, {}, 8);
        CHECK(std::find(chosen.begin(), chosen.end(), 1) == chosen.end());
    }
}

// ---- refinement across keyups: core/detect/refine.h ----------------------
//
// A repeater is a new track at every keyup. What one keyup's probe learned has
// to be there when the next track is born on the same frequency, or the label
// starts from nothing every time and never drills down.

TEST_CASE("a track born on a remembered emitter inherits its refinement",
          "[detect][refine]") {
    constexpr std::uint64_t kSeed = 4242;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;
    const Emitter repeater{.centre_bin = 500, .width_bins = 9, .snr_2500_db = 25.0};
    const dsp::Hertz where = scene.frequency_of(500);

    // A weak reading per keyup, which no single keyup confirms.
    const detect::ProbeFinding weak = finding(detect::Classification::AnalogueFm, 0.45, 0.0, true);

    std::uint64_t previous_id = 0;
    for (int keyup = 0; keyup < 2; ++keyup) {
        scene.set({repeater});
        run_for(detector, scene, 2.0);
        const detect::Track* track = find_near(detector, where, 3000);
        REQUIRE(track != nullptr);
        CHECK(track->id != previous_id);
        CHECK(track->refinement.observations == static_cast<std::uint32_t>(keyup));
        previous_id = track->id;
        REQUIRE(detector.record_probe(track->id, weak));

        scene.silence();
        run_for(detector, scene, 5.0);
        CHECK(find_near(detector, where, 3000) == nullptr);
    }
    CHECK(detector.remembered_emitters() == 1);

    scene.set({repeater});
    run_for(detector, scene, 2.0);
    const detect::Track* track = find_near(detector, where, 3000);
    REQUIRE(track != nullptr);
    CHECK(track->refinement.observations == 2);
    CHECK(track->refinement.deepest() == detect::refine::Node::Nfm);
}

// ---- spurs: an unkeyed carrier, and what is not one ------------------------
//
// Detector::mark_spurs, against carriers whose keying and level are chosen.
// Each runs seven and a half seconds, past refine::kContinuousSeconds, with a
// probe recorded once the track exists, as tier two would: the family is
// written by hand so the rule is what is under test, not the characteriser.

namespace {

constexpr std::size_t kSpurBin = 700;

// "PARIS " in units of a dit, '=' key down: fifty units, the word a speed is
// counted in, so at 20 WPM a unit is 60 ms.
constexpr std::string_view kParis = "=.===.===.=...=.===...=.===.=...=.=...=.=.=.......";

// Feeds `seconds` of frames with the emitters `at` gives for each frame's
// time, probing the track at kSpurBin once, as soon as it exists, with
// `probe`. Returns the track there at the end, or nullptr.
template <class At>
const detect::Track* run_spur_scene(detect::Detector& detector, Scene& scene, double seconds,
                                    const At& at, const detect::ProbeFinding& probe) {
    const auto frames = static_cast<std::size_t>(std::llround(seconds / kFrameSeconds));
    const dsp::Hertz where = scene.frequency_of(kSpurBin) + detector.config().source_center;
    bool probed = false;
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) * kFrameSeconds;
        scene.set(at(t));
        auto fed = detector.consume(scene.next());
        if (!fed) {
            FAIL("consume refused a frame: " << fed.error().message);
        }
        if (!probed && t > 1.0) {
            if (const detect::Track* track = find_near(detector, where, 3000); track != nullptr) {
                REQUIRE(detector.record_probe(track->id, probe));
                probed = true;
            }
        }
    }
    return find_near(detector, where, 3000);
}

[[nodiscard]] detect::ProbeFinding carrier_finding(bool double_sideband) {
    detect::ProbeFinding out = finding(detect::Classification::Unmodulated, 0.9, 0.0, true);
    out.double_sideband = double_sideband;
    return out;
}

[[nodiscard]] Emitter spur_carrier(double snr_db) {
    return Emitter{.centre_bin = kSpurBin, .width_bins = 1, .snr_2500_db = snr_db, .steady = true};
}

}  // namespace

TEST_CASE("a constant carrier is a spur", "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5150;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    const detect::Track* track = run_spur_scene(
        *made, scene, 7.5, [](double) { return std::vector<Emitter>{spur_carrier(20.0)}; },
        carrier_finding(false));
    INFO(describe(*made));
    REQUIRE(track != nullptr);
    INFO("level sigma " << track->level_sigma_db() << " dB over " << track->level_frames
                        << " frames, held spells " << track->held_spells);
    CHECK(track->spur);
    CHECK_FALSE(track->lo_spur);
    CHECK(std::string(detect::label_track(*track).name) == "spur");
}

TEST_CASE("keyed CW at 20 WPM is not a spur", "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5151;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    const auto keyed = [](double t) {
        const auto unit = static_cast<std::size_t>(std::floor(t / 0.06)) % kParis.size();
        return kParis[unit] == '=' ? std::vector<Emitter>{spur_carrier(20.0)}
                                   : std::vector<Emitter>{};
    };
    const detect::Track* track = run_spur_scene(*made, scene, 7.5, keyed, carrier_finding(false));
    INFO(describe(*made));
    REQUIRE(track != nullptr);
    INFO("level sigma " << track->level_sigma_db() << " dB over " << track->level_frames
                        << " frames, held spells " << track->held_spells);
    CHECK_FALSE(track->spur);
}

TEST_CASE("a slowly fading carrier is not a spur", "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5152;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    const auto fading = [](double t) {
        return std::vector<Emitter>{
            spur_carrier(22.0 + 6.0 * std::sin(2.0 * std::numbers::pi * t / 4.0))};
    };
    const detect::Track* track = run_spur_scene(*made, scene, 7.5, fading, carrier_finding(false));
    INFO(describe(*made));
    REQUIRE(track != nullptr);
    INFO("level sigma " << track->level_sigma_db() << " dB over " << track->level_frames
                        << " frames");
    CHECK_FALSE(track->spur);
}

TEST_CASE("an AM carrier is not a spur", "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5153;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    // The carrier is as steady as a spur's; what rules it out is the probe
    // hearing sidebands.
    const detect::Track* track = run_spur_scene(
        *made, scene, 7.5, [](double) { return std::vector<Emitter>{spur_carrier(20.0)}; },
        carrier_finding(true));
    INFO(describe(*made));
    REQUIRE(track != nullptr);
    CHECK_FALSE(track->spur);
    CHECK(std::string(detect::label_track(*track).name) != "spur");
}

// A carrier that keeps its baseband offset when the front end retunes is the
// receiver's own, and is a spur at once, unprobed. One that keeps its absolute
// frequency is a station.
TEST_CASE("a carrier that stays at its baseband offset across a retune is a spur",
          "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5154;
    INFO("seed " << kSeed);
    constexpr dsp::Hertz kRetune = 50'000;
    const auto bins = static_cast<std::size_t>(kRetune / 1000);

    // Before the retune, a carrier that passes the rule, so it is remembered.
    Scene before(-90.0, kSeed);
    auto first = detect::Detector::create(base_config(), before.geometry());
    REQUIRE(first);
    const detect::Track* was = run_spur_scene(
        *first, before, 7.5, [](double) { return std::vector<Emitter>{spur_carrier(20.0)}; },
        carrier_finding(false));
    REQUIRE(was != nullptr);
    REQUIRE(was->spur);
    const detect::SpurBook book = first->spur_book();
    REQUIRE(book.size() > 0);

    // An unprobed carrier never passed the rule and is not remembered.
    {
        Scene quiet(-90.0, kSeed + 2);
        auto unprobed = detect::Detector::create(base_config(), quiet.geometry());
        REQUIRE(unprobed);
        quiet.set({spur_carrier(20.0)});
        run_for(*unprobed, quiet, 7.5);
        CHECK(unprobed->spur_book().size() == 0);
    }

    detect::DetectorConfig retuned = base_config();
    retuned.source_center = kRetune;

    SECTION("same baseband offset after the retune") {
        Scene after(-90.0, kSeed + 1);
        auto second = detect::Detector::create(retuned, after.geometry());
        REQUIRE(second);
        second->adopt_spur_book(book);
        after.set({spur_carrier(20.0)});
        run_for(*second, after, 1.5);
        const detect::Track* track =
            find_near(*second, after.frequency_of(kSpurBin) + kRetune, 3000);
        INFO(describe(*second));
        REQUIRE(track != nullptr);
        CHECK(track->lo_spur);
        CHECK(track->spur);
    }
    SECTION("same absolute frequency after the retune") {
        Scene after(-90.0, kSeed + 1);
        auto second = detect::Detector::create(retuned, after.geometry());
        REQUIRE(second);
        second->adopt_spur_book(book);
        after.set({Emitter{.centre_bin = kSpurBin - bins,
                           .width_bins = 1,
                           .snr_2500_db = 20.0,
                           .steady = true}});
        run_for(*second, after, 1.5);
        const detect::Track* track =
            find_near(*second, after.frequency_of(kSpurBin - bins) + kRetune, 3000);
        INFO(describe(*second));
        REQUIRE(track != nullptr);
        CHECK_FALSE(track->lo_spur);
        CHECK_FALSE(track->spur);
    }
    SECTION("the old frequency still occupied: a station, and another carrier at the offset") {
        // The carrier seen before the retune is still on its frequency, so a
        // second carrier landing on its old offset proves nothing.
        Scene after(-90.0, kSeed + 1);
        auto second = detect::Detector::create(retuned, after.geometry());
        REQUIRE(second);
        second->adopt_spur_book(book);
        after.set({spur_carrier(20.0), Emitter{.centre_bin = kSpurBin - bins,
                                               .width_bins = 1,
                                               .snr_2500_db = 20.0,
                                               .steady = true}});
        run_for(*second, after, 1.5);
        const detect::Track* track =
            find_near(*second, after.frequency_of(kSpurBin) + kRetune, 3000);
        INFO(describe(*second));
        REQUIRE(track != nullptr);
        CHECK_FALSE(track->lo_spur);
        CHECK_FALSE(track->spur);
    }
}

// A spur a probe later names as something else, while it is still there, is
// withdrawn so the engine stops cancelling it.
TEST_CASE("a spur a probe renames is withdrawn", "[detect][spur]") {
    constexpr std::uint64_t kSeed = 5155;
    INFO("seed " << kSeed);
    Scene scene(-90.0, kSeed);
    auto made = detect::Detector::create(base_config(), scene.geometry());
    REQUIRE(made);
    detect::Detector& detector = *made;
    const detect::Track* track = run_spur_scene(
        detector, scene, 7.5, [](double) { return std::vector<Emitter>{spur_carrier(20.0)}; },
        carrier_finding(false));
    REQUIRE(track != nullptr);
    REQUIRE(track->spur);
    const dsp::Hertz where = track->center;
    REQUIRE(detector.record_probe(track->id, finding(detect::Classification::Fsk, 0.9, 0.0, true)));

    bool withdrawn = false;
    const auto frames = static_cast<std::size_t>(std::llround(0.5 / kFrameSeconds));
    for (std::size_t i = 0; i < frames && !withdrawn; ++i) {
        REQUIRE(detector.consume(scene.next()));
        for (const dsp::Hertz gone : detector.withdrawn_spurs()) {
            withdrawn = withdrawn || std::abs(gone - where) < 1000;
        }
    }
    CHECK(withdrawn);
    track = find_near(detector, where, 3000);
    REQUIRE(track != nullptr);
    CHECK_FALSE(track->spur);
}

// REJECTS: a watch that listens to a track nobody has named, that asks again
// at once, that never slows down on a music station, or that listens to a
// track off the air.
TEST_CASE("the listening watch looks again soon, then slowly once it is settled",
          "[detect][tier-two][speech]") {
    detect::TierTwoConfig config;
    config.source_rate = 1'000'000;
    const auto at = [](double seconds) {
        return static_cast<dsp::SampleIndex>(seconds * 1'000'000.0);
    };

    detect::Track track;
    track.state = detect::TrackState::Live;
    CHECK_FALSE(detect::TierTwo::due_listen(track, at(10.0), config));

    detect::refine::Reading nfm;
    nfm.family = characterise::ModulationFamily::AnalogueFm;
    nfm.family_confidence = 0.9;
    nfm.bandwidth_hz = 11'000.0;
    for (int i = 0; i < 4; ++i) {
        detect::refine::observe(track.refinement, nfm);
    }
    CHECK(detect::TierTwo::due_listen(track, at(10.0), config));

    track.state = detect::TrackState::Held;
    CHECK_FALSE(detect::TierTwo::due_listen(track, at(10.0), config));
    track.state = detect::TrackState::Live;

    track.listened_at = at(10.0);
    detect::refine::observe_speech(track.refinement.speech, 0.9);
    CHECK_FALSE(detect::TierTwo::due_listen(track, at(10.0 + config.listen_seconds - 0.5), config));
    CHECK(detect::TierTwo::due_listen(track, at(10.0 + config.listen_seconds), config));

    SECTION("settled by hearing speech") {
        detect::refine::observe_speech(track.refinement.speech, 0.9);
    }
    SECTION("settled by not hearing it for long enough") {
        track.refinement.speech = {};
        for (std::uint32_t i = 0; i < detect::kListenPatience; ++i) {
            detect::refine::observe_speech(track.refinement.speech, 0.1);
        }
    }
    CHECK_FALSE(detect::TierTwo::due_listen(track, at(10.0 + config.listen_seconds), config));
    CHECK(detect::TierTwo::due_listen(track, at(10.0 + config.listen_settled_seconds), config));
}

// REJECTS: a talker who starts up on a frequency that has carried a bare
// carrier for ten minutes and waits half a minute for each look.
TEST_CASE("a look that hears speech brings the short wait back until one does not",
          "[detect][tier-two][speech]") {
    detect::TierTwoConfig config;
    config.source_rate = 1'000'000;
    const auto at = [](double seconds) {
        return static_cast<dsp::SampleIndex>(seconds * 1'000'000.0);
    };
    detect::Track track;
    track.state = detect::TrackState::Live;
    detect::refine::Reading nfm;
    nfm.family = characterise::ModulationFamily::AnalogueFm;
    nfm.family_confidence = 0.9;
    nfm.bandwidth_hz = 11'000.0;
    detect::refine::observe(track.refinement, nfm);
    detect::refine::observe(track.refinement, nfm);
    REQUIRE(detect::refine::listenable(track.refinement) == characterise::SpeechDemod::Fm);
    for (std::uint32_t i = 0; i < 4 * detect::kListenPatience; ++i) {
        detect::refine::observe_speech(track.refinement.speech, 0.1);
    }
    track.listened_at = at(600.0);
    const auto soon = at(600.0 + config.listen_seconds);
    CHECK_FALSE(detect::TierTwo::due_listen(track, soon, config));

    detect::refine::observe_speech(track.refinement.speech, 0.9);
    REQUIRE(track.refinement.speech.confidence() < detect::refine::kSpeechConfirmed);
    CHECK(detect::TierTwo::due_listen(track, soon, config));

    detect::refine::observe_speech(track.refinement.speech, 0.1);
    CHECK_FALSE(detect::TierTwo::due_listen(track, soon, config));
}

// REJECTS: a watch that waits for ever on a talker's one half-sure reading,
// which is all the ordinary schedule takes of an emitter it has named, and one
// that asks again about a signal that is confirmed, or is no voice.
TEST_CASE("the watch asks signal ID again about a voice mode it has not confirmed",
          "[detect][tier-two][speech]") {
    detect::TierTwoConfig config;
    config.source_rate = 1'000'000;
    const auto at = [](double seconds) {
        return static_cast<dsp::SampleIndex>(seconds * 1'000'000.0);
    };
    detect::Track track;
    track.state = detect::TrackState::Live;
    CHECK_FALSE(detect::TierTwo::due_confirm(track, at(10.0), config));

    detect::refine::Reading nfm;
    nfm.family = characterise::ModulationFamily::AnalogueFm;
    nfm.family_confidence = 0.5;
    nfm.bandwidth_hz = 11'000.0;
    detect::refine::observe(track.refinement, nfm);
    track.last_probe.at = at(10.0);
    REQUIRE(track.refinement.deepest() == detect::refine::Node::Root);
    CHECK_FALSE(detect::TierTwo::due_confirm(track, at(11.0), config));
    CHECK(detect::TierTwo::due_confirm(track, at(10.0 + config.listen_seconds), config));
    CHECK_FALSE(detect::TierTwo::due_listen(track, at(20.0), config));

    detect::refine::observe(track.refinement, nfm);
    REQUIRE(track.refinement.deepest() == detect::refine::Node::Nfm);
    CHECK_FALSE(detect::TierTwo::due_confirm(track, at(20.0), config));
    CHECK(detect::TierTwo::due_listen(track, at(20.0), config));

    detect::Track data;
    data.state = detect::TrackState::Live;
    detect::refine::Reading psk;
    psk.family = characterise::ModulationFamily::Psk;
    psk.family_confidence = 0.4;
    psk.bandwidth_hz = 3'000.0;
    psk.order = 2;
    detect::refine::observe(data.refinement, psk);
    CHECK_FALSE(detect::TierTwo::due_confirm(data, at(20.0), config));
}
