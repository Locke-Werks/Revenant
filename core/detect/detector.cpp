#include "core/detect/detector.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <string_view>
#include <tuple>
#include <utility>

// For margin_confidence. The formula is written down and tested there, and
// docs/detection.md names it as the calibrated shape a confidence has to have,
// so restating it here would be a second copy to keep in step rather than a
// saved dependency. core/engine/vrx.h already crosses into characterise for
// its vocabulary; both are in revenant_core and neither pulls in an engine.
#include "core/characterise/transform.h"
#include "core/dsp/band_order.h"
#include "core/dsp/spectrum_reference.h"

namespace revenant::detect {

namespace {

// log2(10)/10. Converts a decibel figure straight into an exp2 argument,
// which is the cheapest correctly-rounded exponential in the standard
// library and is called once per bin per frame.
constexpr float kDbToLog2 = 0.332192809488736234787F;

constexpr std::uint32_t kNoAssignment = 0xFFFF'FFFFU;

[[nodiscard]] double db_to_linear(double db) { return std::exp2(db * static_cast<double>(kDbToLog2)); }

[[nodiscard]] double linear_to_db(double linear) {
    const double floored = linear > static_cast<double>(dsp::kSpectrumPowerFloor)
                               ? linear
                               : static_cast<double>(dsp::kSpectrumPowerFloor);
    return 10.0 * std::log10(floored);
}

// The standard normal quantile, so a percentile of the averaged spectrum can
// be read as a distance from its mean in standard deviations.
//
// Acklam's rational approximation, which is accurate to about 1.15e-9 across
// the open unit interval and is published mathematics rather than anybody's
// implementation. Called twice, at construction, so nothing here is on a
// per-frame path and the tail refinement Acklam describes is left out.
[[nodiscard]] double normal_quantile(double probability) {
    constexpr double a[6] = {-3.969683028665376e+01, 2.209460984245205e+02,
                             -2.759285104469687e+02, 1.383577518672690e+02,
                             -3.066479806614716e+01, 2.506628277459239e+00};
    constexpr double b[5] = {-5.447609879822406e+01, 1.615858368580409e+02,
                             -1.556989798598866e+02, 6.680131188771972e+01,
                             -1.328068155288572e+01};
    constexpr double c[6] = {-7.784894002430293e-03, -3.223964580411365e-01,
                             -2.400758277161838e+00, -2.549732539343734e+00,
                             4.374664141464968e+00,  2.938163982698783e+00};
    constexpr double d[4] = {7.784695709041462e-03, 3.224671290700398e-01,
                             2.445134137142996e+00, 3.754408661907416e+00};
    constexpr double kLowBreak = 0.02425;

    if (probability <= 0.0 || probability >= 1.0) {
        return 0.0;
    }
    if (probability < kLowBreak) {
        const double q = std::sqrt(-2.0 * std::log(probability));
        return (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
               ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
    }
    if (probability > 1.0 - kLowBreak) {
        const double q = std::sqrt(-2.0 * std::log(1.0 - probability));
        return -(((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
               ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0);
    }
    const double q = probability - 0.5;
    const double r = q * q;
    return (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q /
           (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1.0);
}

// The same rounding place() uses, so a track's channel and a receiver's
// channel are the same integer rather than two answers that agree most of the
// time. Halves away from zero.
[[nodiscard]] std::int64_t divide_nearest(std::int64_t numerator, std::int64_t denominator) {
    if (denominator == 0) {
        return 0;
    }
    const std::int64_t half = denominator / 2;
    return numerator >= 0 ? (numerator + half) / denominator : (numerator - half) / denominator;
}

[[nodiscard]] Status require_finite(double value, std::string_view what) {
    if (!std::isfinite(value)) {
        return fail(std::format("Detector: {} is not a finite number", what));
    }
    return {};
}

[[nodiscard]] Status require_range(double value, double low, double high, std::string_view what) {
    if (auto finite = require_finite(value, what); !finite) {
        return finite;
    }
    if (value < low || value > high) {
        return fail(std::format("Detector: {} is {}, outside {} to {}", what, value, low, high));
    }
    return {};
}

// The smallest confidence_rise whose iteration lands on exactly 1.0.
//
// Confidence rises by rise of its remaining distance to one, c += (1 - c) *
// rise, so in exact arithmetic one is a limit and not a value. In IEEE double
// it is a value, and the break point is here rather than at a rise of one.
//
// From c one ulp below one, (1 - c) is 2^-53 exactly and the sum is
// 1 - 2^-53 * (1 - rise). The two nearest doubles are 1 - 2^-53 and 1.0, so
// the result rounds up to one when (1 - rise) < 0.5, and at rise exactly 0.5
// it lands on the midpoint and ties to even, which is also one. Below that it
// rounds back down and the iteration stalls one ulp short forever.
//
// Measured, not reasoned: 0.5 lands after 53 detections, 0.6 after 40, 0.9
// after 16, and std::nextafter(0.5, 0.0) never lands. Rounding is
// round-to-nearest-even under /fp:precise, and the last step needs no
// rounding of the product, since 2^-53 * rise is exact, so a contracted
// multiply-add gives the same answer.
constexpr double kConfidenceRiseReachingOne = 0.5;

// A confidence bar the rise can never reach hides every track and reports
// nothing about why, which is the worst shape a bad threshold can take: the
// list is empty and an empty list is also what a quiet band looks like. Both
// places that accept a threshold refuse that pair here rather than take a
// filter that can only ever be empty.
//
// WHAT THIS FUNCTION USED TO DO. It refused a threshold of one for any rise
// below one, on the claim that "one is a limit rather than a value, and it is
// reached only when a single detection closes the whole gap". That is the
// exact-arithmetic answer, and this runs in IEEE double, so the guard refused
// every rise in [0.5, 1.0) as well: a bar those configurations clear on the
// 53rd detection or sooner. Every consumer compares with >=, so a track at
// exactly one passes a bar of exactly one.
[[nodiscard]] Status require_reachable_confidence(double threshold, double rise) {
    if (threshold >= 1.0 && rise < kConfidenceRiseReachingOne) {
        return fail(std::format(
            "Detector: confidence_threshold is {} and confidence_rise is {}, so a track's "
            "confidence stalls one ulp below one and nothing would ever clear the bar. Use a "
            "threshold below one, or a rise of {} or more",
            threshold, rise, kConfidenceRiseReachingOne));
    }
    return {};
}

}  // namespace

const char* track_state_name(TrackState state) {
    switch (state) {
        case TrackState::Pending: return "pending";
        case TrackState::Live: return "live";
        case TrackState::Held: return "held";
        case TrackState::Merged: return "merged";
    }
    return "unknown";
}

const char* classification_name(Classification classification) {
    switch (classification) {
        case Classification::Unknown: return "unknown";
        case Classification::Unmodulated: return "carrier";
        case Classification::AnalogueFm: return "analogue fm";
        case Classification::Fsk: return "fsk";
        case Classification::Psk: return "psk";
        case Classification::Ofdm: return "ofdm";
    }
    return "unknown";
}

Classification classification_of(characterise::ModulationFamily family) {
    switch (family) {
        case characterise::ModulationFamily::Unknown: return Classification::Unknown;
        case characterise::ModulationFamily::Unmodulated: return Classification::Unmodulated;
        case characterise::ModulationFamily::AnalogueFm: return Classification::AnalogueFm;
        case characterise::ModulationFamily::Fsk: return Classification::Fsk;
        case characterise::ModulationFamily::Psk: return Classification::Psk;
        case characterise::ModulationFamily::Ofdm: return Classification::Ofdm;
    }
    return Classification::Unknown;
}

Expected<Detector> Detector::create(const DetectorConfig& config,
                                    const engine::SpectrumGeometry& geometry) {
    if (!geometry.enabled()) {
        return fail("Detector::create was given a spectrum geometry with no bins in it. The "
                    "spectrum stage is built with the coarse chain when the source is opened, "
                    "so EngineConfig::spectrum_transform has to be non-zero before this");
    }
    if (geometry.bin_width_hz() <= 0.0 || !std::isfinite(geometry.bin_width_hz())) {
        return fail(std::format("Detector::create was given a bin width of {} Hz",
                                geometry.bin_width_hz()));
    }
    if (config.source_rate <= 0) {
        return fail(std::format("Detector::create needs the source rate to turn a difference of "
                                "sample indices into seconds, and got {} S/s",
                                config.source_rate));
    }

    if (auto ok = require_range(config.detection_threshold_db, -200.0, 200.0,
                                "detection_threshold_db");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.confidence_threshold, 0.0, 1.0, "confidence_threshold");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.average_seconds, 1.0e-6, 3600.0, "average_seconds"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.decision_interval_seconds, 1.0e-6, 3600.0,
                                "decision_interval_seconds");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.noise_percentile, 0.001, 0.998, "noise_percentile"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.noise_percentile_high, 0.002, 0.999, "noise_percentile_high");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (config.noise_percentile_high <= config.noise_percentile) {
        return fail(std::format("Detector::create: noise_percentile_high is {} and must be above "
                                "noise_percentile, which is {}. The two are differenced to get "
                                "the noise spread, and an inverted pair gives a negative one",
                                config.noise_percentile_high, config.noise_percentile));
    }
    if (auto ok = require_range(config.noise_excision_sigma, 0.0, 100.0, "noise_excision_sigma");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.occupied_power_fraction, 0.01, 1.0,
                                "occupied_power_fraction");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.edge_floor_fraction, 0.0, 100.0, "edge_floor_fraction");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.edge_floor_sigma, 0.0, 100.0, "edge_floor_sigma"); !ok) {
        return std::unexpected(ok.error());
    }
    // One is the far end and not a wide margin: it puts the window's lower
    // edge at zero, so every fall inside a run qualifies and the rule fires
    // on any decaying band whatever its rate. See residual_rate_tolerance.
    if (auto ok = require_range(config.residual_rate_tolerance, 0.0, 1.0,
                                "residual_rate_tolerance");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.split_gap_db, 0.0, 60.0, "split_gap_db"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.association_overlap, 0.001, 1.0, "association_overlap");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.confidence_rise, 0.001, 1.0, "confidence_rise"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_reachable_confidence(config.confidence_threshold, config.confidence_rise);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.confidence_half_life_seconds, 1.0e-6, 3600.0,
                                "confidence_half_life_seconds");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.drop_confidence, 0.0, 0.999, "drop_confidence"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.centre_smoothing, 0.001, 1.0, "centre_smoothing"); !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.bootstrap_hold_seconds, 1.0e-6, 3600.0,
                                "bootstrap_hold_seconds");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = require_range(config.channel_hysteresis, 0.0, 10.0, "channel_hysteresis"); !ok) {
        return std::unexpected(ok.error());
    }
    if (config.noise_knots == 0 || config.noise_window_knots == 0) {
        return fail("Detector::create needs at least one noise knot and a window of at least one "
                    "knot spacing");
    }
    if (config.birth_hits == 0) {
        return fail("Detector::create: birth_hits of zero would make every noise excursion a "
                    "track, which is the one thing that knob exists to prevent");
    }
    if (config.max_tracks == 0) {
        return fail("Detector::create: max_tracks must be at least one");
    }

    Detector detector;
    detector.config_ = config;
    detector.geometry_ = geometry;
    detector.bins_ = geometry.bins;
    detector.bin_width_hz_ = geometry.bin_width_hz();
    detector.below_band_ = dsp::bins_below_band(geometry.bin_zero_hz(), detector.bin_width_hz_,
                                                detector.bins_);
    detector.bin_zero_hz_ = detector.below_band_ == 0
                                ? geometry.bin_zero_hz()
                                : -0.5 * static_cast<double>(detector.bins_) *
                                      detector.bin_width_hz_;

    detector.threshold_linear_ = db_to_linear(config.detection_threshold_db);
    detector.gap_ratio_ = db_to_linear(config.split_gap_db);

    // The standard normal quantiles at the two percentiles, so a spread
    // measured between them converts to a standard deviation. Computed once
    // here rather than per window, and from the configured percentiles rather
    // than from the defaults, because an operator moving them must not
    // silently keep the old scaling.
    const double low_quantile = normal_quantile(config.noise_percentile);
    const double high_quantile = normal_quantile(config.noise_percentile_high);
    detector.quantile_span_ = high_quantile - low_quantile;
    detector.high_quantile_ = high_quantile;

    // No more often than one window, which is a transform's own duration and
    // the reciprocal of its bin width. See decision_interval_seconds in
    // detector.h for why and for what it measured.
    detector.window_seconds_ = 1.0 / detector.bin_width_hz_;
    detector.decision_seconds_ =
        std::max(config.decision_interval_seconds, detector.window_seconds_);
    const double interval = detector.decision_seconds_ * static_cast<double>(config.source_rate);
    detector.decision_interval_samples_ =
        interval < 1.0 ? 1ULL : static_cast<std::uint64_t>(std::llround(interval));

    const double warmup = config.average_seconds * static_cast<double>(config.source_rate);
    detector.warmup_samples_ =
        warmup < 1.0 ? 1ULL : static_cast<std::uint64_t>(std::llround(warmup));

    // Knots cannot outnumber bins, and the window cannot outrun the span.
    const std::size_t knots =
        std::min<std::size_t>(config.noise_knots, detector.bins_);
    const std::size_t spacing = std::max<std::size_t>(1, detector.bins_ / knots);
    detector.noise_window_bins_ =
        std::min<std::size_t>(detector.bins_, spacing * config.noise_window_knots);

    // The summing ladder. Powers of two, because the deflection is a broad
    // function of width near its maximum: the loss from being a factor of two
    // off the true bandwidth is 0.5 dB, and a finer ladder costs a full pass
    // over the frame for each extra rung.
    std::uint32_t widest = config.max_sum_bins;
    if (widest == 0) {
        widest = static_cast<std::uint32_t>(std::bit_floor(std::max<std::size_t>(1, detector.bins_ / 8)));
    }
    widest = std::min<std::uint32_t>(widest, static_cast<std::uint32_t>(detector.bins_));
    for (std::uint32_t width = 1; width <= widest; width *= 2) {
        detector.widths_.push_back(width);
    }

    // Zero derives one peak per fine bin. See the note on max_peaks: the
    // ladder cannot report more than about twice the bin count of distinct
    // positions, so this keeps over half of everything it could produce and
    // it tracks the transform size rather than being right at one of them.
    detector.peak_budget_ = config.max_peaks != 0
                                ? config.max_peaks
                                : static_cast<std::uint32_t>(detector.bins_);

    detector.average_.assign(detector.bins_, 0.0);
    detector.floor_.assign(detector.bins_, static_cast<double>(dsp::kSpectrumPowerFloor));
    detector.sigma_.assign(detector.bins_, 0.0);
    detector.excess_.assign(detector.bins_, 0.0);
    detector.excess_cumulative_.assign(detector.bins_ + 1, 0.0);
    detector.floor_cumulative_.assign(detector.bins_ + 1, 0.0);
    detector.sigma_cumulative_.assign(detector.bins_ + 1, 0.0);
    detector.deflection_.assign(detector.bins_, 0.0F);
    detector.window_.reserve(detector.noise_window_bins_);
    detector.knot_floor_.assign(knots, static_cast<double>(dsp::kSpectrumPowerFloor));
    detector.knot_sigma_.assign(knots, 0.0);
    detector.knot_position_.assign(knots, 0.0);
    detector.separator_.reserve(detector.bins_);
    detector.peaks_.reserve(detector.peak_budget_);

    for (std::size_t k = 0; k < knots; ++k) {
        detector.knot_position_[k] = (static_cast<double>(2 * k + 1) *
                                      static_cast<double>(detector.bins_)) /
                                     static_cast<double>(2 * knots);
    }

    return detector;
}

Status Detector::set_thresholds(double detection_threshold_db, double confidence_threshold) {
    if (auto ok = require_range(detection_threshold_db, -200.0, 200.0, "detection_threshold_db");
        !ok) {
        return ok;
    }
    if (auto ok = require_range(confidence_threshold, 0.0, 1.0, "confidence_threshold"); !ok) {
        return ok;
    }
    if (auto ok = require_reachable_confidence(confidence_threshold, config_.confidence_rise);
        !ok) {
        return ok;
    }
    config_.detection_threshold_db = detection_threshold_db;
    config_.confidence_threshold = confidence_threshold;
    threshold_linear_ = db_to_linear(detection_threshold_db);
    return {};
}

void Detector::refine_track(Track& track, const ProbeFinding& finding) {
    refine::EmitterMemory* emitter = emitters_.find(track.emitter);
    if (emitter == nullptr) {
        emitter = &emitters_.remember(track.center, track.bandwidth, last_decision_);
        emitter->refinement = track.refinement;
        track.emitter = emitter->id;
    }

    refine::Reading reading;
    if (finding.may_drive_detection) {
        switch (finding.family) {
            case Classification::Unknown: break;
            case Classification::Unmodulated:
                reading.family = characterise::ModulationFamily::Unmodulated;
                break;
            case Classification::AnalogueFm:
                reading.family = characterise::ModulationFamily::AnalogueFm;
                break;
            case Classification::Fsk: reading.family = characterise::ModulationFamily::Fsk; break;
            case Classification::Psk: reading.family = characterise::ModulationFamily::Psk; break;
            case Classification::Ofdm: reading.family = characterise::ModulationFamily::Ofdm; break;
        }
        reading.family_confidence = finding.confidence;
    }
    reading.tones = finding.tone_count;
    reading.order = finding.order;
    reading.symbol_rate_hz = finding.symbol_rate_hz;
    reading.bandwidth_hz =
        finding.occupied_hz > 0.0 ? finding.occupied_hz : static_cast<double>(track.bandwidth);
    reading.double_sideband = finding.double_sideband;
    reading.voice_sideband = finding.voice_sideband;
    reading.protocol = finding.protocol;
    reading.protocol_confidence = finding.protocol_confidence;
    reading.protocols_unverified = finding.protocols_unverified;
    reading.p25 = finding.p25;

    // Continuous: up kContinuousSeconds without a gap, and no earlier keyup
    // on this frequency. Intermittent: two gaps in this track, or two keyups.
    // One of either is a fade as often as a keyup, so it decides nothing.
    const double age_seconds =
        config_.source_rate > 0
            ? static_cast<double>(last_decision_ - track.first_seen) /
                  static_cast<double>(config_.source_rate)
            : 0.0;
    if (track.held_spells >= 2 || emitter->keyups >= 2) {
        reading.continuity = refine::Continuity::Intermittent;
    } else if (track.held_spells == 0 && emitter->keyups == 0 &&
               age_seconds >= refine::kContinuousSeconds) {
        reading.continuity = refine::Continuity::Continuous;
    }

    refine::observe(track.refinement, reading);
    emitter->refinement = track.refinement;
    emitter->center = track.center;
    emitter->bandwidth = track.bandwidth;
    emitter->last_live = std::max(emitter->last_live, last_decision_);
}

Status Detector::record_probe(std::uint64_t track_id, const ProbeFinding& finding) {
    ProbeFinding stamped = finding;
    stamped.at = last_decision_;

    // Both copies, because tracks() is a snapshot of all_ taken at the last
    // decision and a caller reading it before the next one should see this.
    const auto apply = [&](Track& track) {
        track.last_probe = stamped;
        ++track.probes;

        // Before the family's gate, because a verified sync does not rest on
        // the family: see Track::protocol.
        if (stamped.protocol != identify::Protocol::None) {
            track.protocol = stamped.protocol;
            track.protocol_confidence = stamped.protocol_confidence;
        }

        // Before the gate too: a talker on single sideband is refused a
        // family by construction. See Track::voice_sideband.
        if (stamped.voice_sideband != characterise::VoiceSideband::Unknown) {
            track.voice_sideband = stamped.voice_sideband;
        }

        if (!stamped.may_drive_detection) {
            return;
        }
        if (track.classification == Classification::Unknown) {
            track.classified_at = stamped.at;
        }
        track.classification = stamped.family;
        track.classification_confidence = stamped.confidence;
        track.symbol_rate_hz = stamped.symbol_rate_hz;
        track.classification_order = stamped.order;
        track.classification_tones = stamped.tone_count;
        track.classification_double_sideband = stamped.double_sideband;
    };

    Track* owner = nullptr;
    for (Track& track : all_) {
        if (track.id == track_id) {
            apply(track);
            owner = &track;
            break;
        }
    }
    if (owner == nullptr) {
        return fail(std::format("track {} is not a track any more, so there is nothing to "
                                "record a probe against",
                                track_id));
    }
    refine_track(*owner, stamped);
    for (Track& track : tracks_) {
        if (track.id == track_id) {
            apply(track);
            track.refinement = owner->refinement;
            track.emitter = owner->emitter;
            break;
        }
    }
    return {};
}

Status Detector::record_confirmation(std::uint64_t track_id, const ProbeFinding& finding) {
    const auto named = [track_id](const Track& track) { return track.id == track_id; };
    const auto owner = std::find_if(all_.begin(), all_.end(), named);
    if (owner == all_.end()) {
        return fail(std::format("track {} is not a track any more, so there is nothing to "
                                "record a second look against",
                                track_id));
    }
    owner->listened_at = last_decision_;
    const bool pause = finding.may_drive_detection &&
                       finding.family == Classification::Unmodulated && !finding.double_sideband;
    if (!pause) {
        ProbeFinding stamped = finding;
        stamped.at = last_decision_;
        refine_track(*owner, stamped);
    }
    if (const auto shown = std::find_if(tracks_.begin(), tracks_.end(), named);
        shown != tracks_.end()) {
        shown->refinement = owner->refinement;
        shown->emitter = owner->emitter;
        shown->listened_at = owner->listened_at;
    }
    return {};
}

Status Detector::record_speech(std::uint64_t track_id, double confidence) {
    const auto named = [track_id](const Track& track) { return track.id == track_id; };
    const auto owner = std::find_if(all_.begin(), all_.end(), named);
    if (owner == all_.end()) {
        return fail(std::format("track {} is not a track any more, so there is nothing to "
                                "record a listening look against",
                                track_id));
    }
    refine::observe_speech(owner->refinement.speech, confidence);
    owner->listened_at = last_decision_;
    if (refine::EmitterMemory* emitter = emitters_.find(owner->emitter); emitter != nullptr) {
        emitter->refinement.speech = owner->refinement.speech;
    }
    if (const auto shown = std::find_if(tracks_.begin(), tracks_.end(), named);
        shown != tracks_.end()) {
        shown->refinement.speech = owner->refinement.speech;
        shown->listened_at = owner->listened_at;
    }
    return {};
}

Status Detector::consume(const engine::SpectrumFrame& frame) {
    if (frame.geometry.bins != geometry_.bins || frame.geometry.transform != geometry_.transform ||
        frame.geometry.channels != geometry_.channels ||
        frame.power_db.size() != bins_) {
        ++stats_.frames_rejected;
        return fail(std::format(
            "Detector::consume was given a frame of {} bins from a {}-channel, {}-point geometry "
            "and was built for {} bins from a {}-channel, {}-point one. The spectrum stage is "
            "built once with the coarse chain, so this is two engines rather than a resize",
            frame.power_db.size(), frame.geometry.channels, frame.geometry.transform, bins_,
            geometry_.channels, geometry_.transform));
    }

    // The frame's own window length is the bootstrap step: the first frame is
    // the first evidence, and it covers its window. After the first frame the
    // real gap between frame starts is used, the engine's block, so each
    // frame is weighted by the source time it adds whatever that is against
    // the window. A frame the engine skipped advances the average by the right
    // amount rather than by one step, and a frame that OVERLAPS the one before
    // it, which is what a source under 1.97 MS/s gets at 30 rows a second,
    // counts for its hop and not for its window. No rule in this file counts
    // frames, so correlated frames cannot be mistaken for independent ones;
    // docs/detection.md, "Overlapping frames", has the measurement.
    //
    // WHAT THIS PARAGRAPH USED TO SAY: "The frame's own window length is the
    // bootstrap step, because at the engine's defaults a block and a spectrum
    // window are the same number of source samples." Since "Keep the
    // display's row rate when the source is slow" a slow source's block is a
    // fifth of its window at 96 kS/s, and in 65536-sample blocks the two were
    // equal only on a 64-channel grid, which revenant-engine's default of 8
    // channels at 2.4 MS/s is not. The step was right and the reason was not.
    std::uint64_t delta = frame.count;
    if (have_previous_ && frame.start > previous_start_) {
        delta = frame.start - previous_start_;
    }
    if (delta == 0) {
        delta = 1;
    }
    previous_start_ = frame.start;

    const double elapsed = static_cast<double>(delta) / static_cast<double>(config_.source_rate);
    const double alpha =
        std::clamp(1.0 - std::exp(-elapsed / config_.average_seconds), 1.0e-6, 1.0);
    have_previous_ = true;

    // The bias-corrected exponential average, and the correction is not
    // cosmetic.
    //
    // Seeding the average with the first frame and then running the plain
    // recursion leaves that one frame holding (1-alpha)^n of the answer, and
    // at a second of integration with frames eight milliseconds apart that is
    // still 37 percent of it a whole time constant later. The average then
    // looks settled while carrying the variance of about seven frames, which
    // put the detection threshold at under three standard deviations instead
    // of eight and produced twenty false detections per decision.
    //
    // Dividing by the accumulated weight renormalises the early frames down
    // as later ones arrive. The weight is a scalar and the variance at one
    // time constant comes out at ninety-two frames' worth instead of seven.
    weight_ += alpha * (1.0 - weight_);
    accumulate(frame, weight_ > 0.0 ? std::min(1.0, alpha / weight_) : 1.0);
    measure_levels(frame);
    ++stats_.frames;

    samples_since_decision_ += delta;
    samples_accumulated_ += delta;

    // Nothing is decided until the average exists.
    //
    // The threshold is calibrated against an integrated statistic, and an
    // average one frame old is not that statistic: its noise is a factor of
    // sqrt(K) wider, so a threshold that sits at eight standard deviations
    // once the integration is up sits at under three at the first frame. Left
    // ungated that produced twenty false detections per decision for the
    // first second and then held every one of them for the length of the
    // bootstrap hold, which reads as a detector that invents signals rather
    // than as an average that has not filled.
    if (samples_accumulated_ < warmup_samples_) {
        return {};
    }

    if (samples_since_decision_ < decision_interval_samples_) {
        return {};
    }

    const dsp::SampleIndex now = frame.start + frame.count;
    const double since = have_decided_
                             ? static_cast<double>(samples_since_decision_) /
                                   static_cast<double>(config_.source_rate)
                             : decision_seconds_;
    samples_since_decision_ = 0;
    decide(now, since);
    return {};
}

void Detector::accumulate(const engine::SpectrumFrame& frame, double alpha) {
    // Turned here, where the frame enters: see below_band_.
    const std::span<const float> power = frame.power_db;
    const auto add = [&](std::span<const float> from, double* into) {
        for (std::size_t i = 0; i < from.size(); ++i) {
            const double linear = static_cast<double>(std::exp2(from[i] * kDbToLog2));
            into[i] += alpha * (linear - into[i]);
        }
    };
    add(power.subspan(below_band_), average_.data());
    add(power.first(below_band_), average_.data() + (bins_ - below_band_));
}

void Detector::measure_levels(const engine::SpectrumFrame& frame) {
    const std::span<const float> power = frame.power_db;
    for (Track& track : all_) {
        if (track.state != TrackState::Live || !track.level_bins_known ||
            track.level_last_bin >= power.size()) {
            continue;
        }
        double sum = 0.0;
        for (std::uint32_t i = track.level_first_bin; i <= track.level_last_bin; ++i) {
            const std::size_t raw = i + below_band_;
            sum += static_cast<double>(
                std::exp2(power[raw < bins_ ? raw : raw - bins_] * kDbToLog2));
        }
        const double level = 10.0 * std::log10(std::max(sum, 1e-30));
        ++track.level_frames;
        const double delta = level - track.level_mean_db;
        track.level_mean_db += delta / static_cast<double>(track.level_frames);
        track.level_m2 += delta * (level - track.level_mean_db);
    }
}

void SpurBook::note(dsp::Hertz baseband, dsp::Hertz centre, dsp::SampleIndex now) {
    for (Entry& entry : entries_) {
        if (entry.centre == centre &&
            std::abs(static_cast<double>(entry.baseband - baseband)) <= kLoSpurToleranceHz) {
            entry.baseband = baseband;
            entry.last_seen = now;
            return;
        }
    }
    if (entries_.size() >= kCapacity) {
        // The longest unseen goes.
        const auto oldest = std::ranges::min_element(entries_, {}, &Entry::last_seen);
        entries_.erase(oldest);
    }
    entries_.push_back(Entry{baseband, centre, now});
}

bool SpurBook::stayed_at(dsp::Hertz baseband, dsp::Hertz centre,
                         const std::function<bool(dsp::Hertz)>& occupied) const {
    return std::ranges::any_of(entries_, [&](const Entry& entry) {
        return std::abs(static_cast<double>(entry.centre - centre)) >= kLoSpurMinRetuneHz &&
               std::abs(static_cast<double>(entry.baseband - baseband)) <= kLoSpurToleranceHz &&
               !occupied(entry.baseband + entry.centre);
    });
}

bool Detector::cancelling(dsp::Hertz center) const {
    const double near = std::max(kLoSpurToleranceHz, geometry_.bin_width_hz());
    return std::ranges::any_of(cancelling_, [&](const Named& named) {
        return std::abs(static_cast<double>(named.center - center)) <= near;
    });
}

void SpurBook::forget_older_than(dsp::SampleIndex now, dsp::SampleIndex forget_samples) {
    std::erase_if(entries_, [&](const Entry& entry) {
        return now > entry.last_seen && now - entry.last_seen > forget_samples;
    });
}

void Detector::mark_spurs(dsp::SampleIndex now) {
    const double rate = static_cast<double>(std::max<dsp::SampleRate>(1, config_.source_rate));
    const double widest = std::max(kSpurMaxBandwidthHz, kSpurMaxBins * geometry_.bin_width_hz());
    withdrawn_.clear();

    // Whether a live track stands at an absolute frequency now.
    const auto occupied = [&](dsp::Hertz at) {
        return std::ranges::any_of(all_, [&](const Track& other) {
            return other.state == TrackState::Live &&
                   std::abs(static_cast<double>(other.center - at)) <=
                       kLoSpurToleranceHz + 0.5 * static_cast<double>(other.bandwidth);
        });
    };
    const auto withdraw = [&](const Track& track) {
        withdrawn_.push_back(track.center);
        std::erase_if(cancelling_, [&](const Named& named) {
            return std::abs(static_cast<double>(named.center - track.center)) <=
                   std::max(kLoSpurToleranceHz, geometry_.bin_width_hz());
        });
    };

    for (Track& track : all_) {
        const bool was = track.spur;
        // A probe that named a family other than a bare carrier rules it out,
        // whatever else it looks like. Unknown is no answer yet.
        const bool carrier = track.classification == Classification::Unmodulated &&
                             !track.classification_double_sideband;
        const bool unnamed = track.classification == Classification::Unknown;
        const dsp::Hertz baseband = track.center - config_.source_center;
        const bool narrow = static_cast<double>(track.bandwidth) <= widest &&
                            std::abs(static_cast<double>(baseband)) > kSpurDcGuardHz;
        if (!(carrier || unnamed) || !narrow) {
            track.spur = false;
            track.lo_spur = false;
            if (was && track.state != TrackState::Pending) {
                withdraw(track);
            }
            continue;
        }
        if (track.state != TrackState::Live) {
            // Held or merged: not there to name now. Not a withdrawal: a spur
            // being cancelled goes quiet because it is being cancelled.
            track.spur = false;
            continue;
        }

        std::uint32_t keyups = 0;
        if (const refine::EmitterMemory* emitter = emitters_.find(track.emitter);
            emitter != nullptr) {
            keyups = emitter->keyups;
        }
        const double age_seconds = static_cast<double>(now - track.first_seen) / rate;
        const bool unkeyed = track.held_spells == 0 && keyups <= 1 &&
                             age_seconds >= refine::kContinuousSeconds;
        const bool steady =
            track.level_frames >= kSpurMinFrames && track.level_sigma_db() <= kSpurLevelSigmaDb;
        const bool by_rule = carrier && unkeyed && steady;

        // Only a carrier that has already passed the rule is remembered, and
        // an offset matches only where the old sighting's frequency stands
        // empty now: a station seen there before the retune is still there.
        if (!track.lo_spur && steady &&
            spur_book_.stayed_at(baseband, config_.source_center, occupied)) {
            track.lo_spur = true;
        }
        if (by_rule) {
            spur_book_.note(baseband, config_.source_center, now);
        }

        // What is left of a spur being cancelled is measured through the
        // cancellation and proves nothing about keying or level; only a
        // probe's family, above, takes it back.
        const bool kept = was && cancelling(track.center);
        track.spur = kept || by_rule || (track.lo_spur && steady);
        if (was && !track.spur) {
            withdraw(track);
        }
        if (track.spur) {
            auto named = std::ranges::find_if(cancelling_, [&](const Named& n) {
                return std::abs(static_cast<double>(n.center - track.center)) <=
                       std::max(kLoSpurToleranceHz, geometry_.bin_width_hz());
            });
            if (named == cancelling_.end()) {
                cancelling_.push_back(Named{track.center, now});
            } else {
                named->last = now;
            }
        }
    }
    const auto forget = static_cast<dsp::SampleIndex>(kSpurMemorySeconds * rate);
    spur_book_.forget_older_than(now, forget);
    std::erase_if(cancelling_,
                  [&](const Named& n) { return now > n.last && now - n.last > forget; });
}

void Detector::decide(dsp::SampleIndex now, double elapsed_seconds) {
    estimate_noise_floor();
    find_candidates();
    reject_residual(elapsed_seconds);
    update_tracks(now, elapsed_seconds);

    last_decision_ = now;
    have_decided_ = true;
    ++stats_.decisions;
    stats_.candidates += candidates_.size();
}

void Detector::estimate_noise_floor() {
    const std::size_t knots = knot_floor_.size();
    const std::size_t half = noise_window_bins_ / 2;

    for (std::size_t k = 0; k < knots; ++k) {
        const auto centre = static_cast<std::size_t>(knot_position_[k]);
        const std::size_t low = centre > half ? centre - half : 0;
        const std::size_t high = std::min(bins_, centre + half + 1);

        window_.assign(average_.begin() + static_cast<std::ptrdiff_t>(low),
                       average_.begin() + static_cast<std::ptrdiff_t>(high));
        const std::size_t count = window_.size();
        if (count == 0) {
            knot_floor_[k] = static_cast<double>(dsp::kSpectrumPowerFloor);
            knot_sigma_[k] = 0.0;
            continue;
        }

        std::size_t low_rank = static_cast<std::size_t>(config_.noise_percentile *
                                                        static_cast<double>(count));
        std::size_t high_rank = static_cast<std::size_t>(config_.noise_percentile_high *
                                                         static_cast<double>(count));
        low_rank = std::min(low_rank, count - 1);
        high_rank = std::min(std::max(high_rank, low_rank), count - 1);

        std::nth_element(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(low_rank),
                         window_.end());
        const double low_percentile = window_[low_rank];

        // The first call already put everything at or below low_rank on its
        // left, so the second only has to select within what is left. Skipped
        // when the two ranks coincide, which a one-bin window does: nth_element
        // with its nth before its first is undefined rather than a no-op.
        double high_percentile = low_percentile;
        if (high_rank > low_rank) {
            std::nth_element(window_.begin() + static_cast<std::ptrdiff_t>(low_rank) + 1,
                             window_.begin() + static_cast<std::ptrdiff_t>(high_rank),
                             window_.end());
            high_percentile = window_[high_rank];
        }

        // Two percentiles give a level and a spread. Anything more than a few
        // standard deviations over that level is a signal and is left out of
        // the mean; the rest is the floor.
        const double deviation =
            std::max(0.0, (high_percentile - low_percentile) / quantile_span_);
        const double level = high_percentile - high_quantile_ * deviation;
        const double ceiling = level + config_.noise_excision_sigma * deviation;

        double sum = 0.0;
        std::size_t kept = 0;
        for (std::size_t i = low; i < high; ++i) {
            if (average_[i] <= ceiling) {
                sum += average_[i];
                ++kept;
            }
        }
        const double estimate = kept > 0 ? sum / static_cast<double>(kept) : level;
        knot_floor_[k] = std::max(estimate, static_cast<double>(dsp::kSpectrumPowerFloor));

        // The same spread the excision used, kept rather than discarded. It
        // is the averaged noise's own ripple in linear power per bin, which
        // is what a growing edge has to clear: see edge_floor_sigma.
        knot_sigma_[k] = deviation;
    }

    if (knots == 1) {
        std::fill(floor_.begin(), floor_.end(), knot_floor_[0]);
        std::fill(sigma_.begin(), sigma_.end(), knot_sigma_[0]);
    } else {
        std::size_t k = 0;
        for (std::size_t i = 0; i < bins_; ++i) {
            const auto position = static_cast<double>(i);
            while (k + 2 < knots && knot_position_[k + 1] < position) {
                ++k;
            }
            const double span = knot_position_[k + 1] - knot_position_[k];
            const double t = span > 0.0 ? std::clamp((position - knot_position_[k]) / span, 0.0, 1.0)
                                        : 0.0;
            floor_[i] = knot_floor_[k] + t * (knot_floor_[k + 1] - knot_floor_[k]);
            sigma_[i] = knot_sigma_[k] + t * (knot_sigma_[k + 1] - knot_sigma_[k]);
        }
    }
}

void Detector::find_candidates() {
    candidates_.clear();

    excess_cumulative_[0] = 0.0;
    floor_cumulative_[0] = 0.0;
    sigma_cumulative_[0] = 0.0;
    for (std::size_t i = 0; i < bins_; ++i) {
        const double excess = average_[i] - floor_[i];

        // CLAMPED HERE AND SIGNED IN THE PREFIX SUM, on purpose and not by
        // oversight. The sums answer "how much power is in this band", where a
        // bin below its own floor is the floor estimate running a little high
        // and belongs in the total as the negative it is. excess_ answers
        // "what does this band look like", where a negative bin is not a dip
        // in the signal, it is noise, and letting it subtract would make a
        // band's shape depend on which way its floor ripple happened to fall.
        excess_[i] = excess > 0.0 ? excess : 0.0;

        excess_cumulative_[i + 1] = excess_cumulative_[i] + excess;
        floor_cumulative_[i + 1] = floor_cumulative_[i] + floor_[i];
        sigma_cumulative_[i + 1] = sigma_cumulative_[i] + sigma_[i];
    }

    // The summed-bin search, which is the whole reason this is not a per-bin
    // threshold.
    //
    // What comes out of each position and width is the deflection: the summed
    // excess over the standard deviation of a sum of that many noise bins.
    // That is what decides which width fits. A point signal's deflection
    // falls as 1/sqrt(W) and a signal of bandwidth B bins grows as
    // min(W,B)/sqrt(W), so the maximum over width sits at W = B, which is the
    // statement docs/detection.md makes about matching the bin width to the
    // signal bandwidth. It selects the scale and it is never the threshold,
    // because a deflection is not comparable across bandwidths.
    //
    // THE PEAK BUDGET IS A BEST-N SET, NOT A CUTOFF, AND THAT IS THE WHOLE
    // DIFFERENCE BETWEEN FINDING A BROADCAST STATION AND FINDING THIRTY
    // PIECES OF ONE
    //
    // max_peaks bounds the allocation. It used to do that by stopping the
    // search at the first peak past the bound, and the ladder is walked
    // narrowest rung first, so the bound was always spent on the rungs that
    // matter least and the widest rungs were never searched at all. The
    // failure is silent, it only appears once the frame is mostly signal, and
    // it gets worse as the threshold is lowered.
    //
    // Measured against an RTL-SDR at 98.1 MHz, 2.4 MS/s, 65536 bins, this
    // session. At the 6 dB default the four FM stations on that span produced
    // 103 tracks in eight seconds and ids past 200: the 98.1 MHz station came
    // back as about thirty tracks of 5 kHz each, evenly spaced, which is a
    // 128-bin rung tiling a 3000-bin signal because nothing wider was ever
    // reached. At 12 dB, where far fewer narrow windows clear their own
    // threshold and the bound is never reached, the same station came back as
    // ONE track of 106 to 116 kHz with a stable id. The signal did not change.
    //
    // So the bound keeps the strongest max_peaks windows instead of the first
    // max_peaks found. That costs a bounded heap past the bound and nothing
    // before it, it is the same set the greedy pass below was going to work
    // from anyway, and it removes the dependence on which order the rungs
    // happen to be walked in.
    //
    // It costs time, and the cost reads as a regression until you see where
    // it came from: stopping early was a speedup that arrived exactly when
    // the band got busy. The whole ladder is walked now whatever the frame
    // holds. Measured on the same eight seconds of 98.1 MHz, 1.56 ms per
    // frame before and 2.00 ms after, 5.7 percent of one core against 7.3.
    // Four tenths of a millisecond a frame buys the wide rungs, which are
    // the rungs that find a broadcast station.
    peaks_.clear();
    bool bounded = false;

    // Strongest first, with position and width breaking ties, so two equal
    // deflections cannot swap between runs. Shared by the heap and the sort
    // below because an eviction rule that disagreed with the sort order would
    // drop a peak the sort was about to rank first.
    const auto stronger = [](const Peak& a, const Peak& b) {
        if (a.deflection != b.deflection) {
            return a.deflection > b.deflection;
        }
        if (a.start != b.start) {
            return a.start < b.start;
        }
        return a.width < b.width;
    };

    for (const std::uint32_t width : widths_) {
        if (static_cast<std::size_t>(width) > bins_) {
            break;
        }
        const std::size_t last = bins_ - width;
        const double root = std::sqrt(static_cast<double>(width));

        // Only the deflection is computed per position. The SNR in the
        // reference bandwidth is a fixed multiple of it at a given width:
        // with E the summed excess and F the summed floor over W bins, the
        // deflection is E*sqrt(W)/F and the SNR is E*W*bin_width/(F*2500),
        // so the second is the first times sqrt(W)*bin_width/2500. Comparing
        // the deflection against a threshold scaled once per width is the
        // same test, and it takes one division per position where the obvious
        // form takes three. Measured at 65536 bins, that took a decision from
        // 9.3 ms to 7.4 ms.
        const double deflection_threshold =
            threshold_linear_ * kReferenceBandwidthHz / (root * bin_width_hz_);

        for (std::size_t s = 0; s <= last; ++s) {
            const double excess = excess_cumulative_[s + width] - excess_cumulative_[s];
            const double summed_floor = floor_cumulative_[s + width] - floor_cumulative_[s];
            deflection_[s] = summed_floor > 0.0
                                 ? static_cast<float>(excess * root / summed_floor)
                                 : 0.0F;
        }

        for (std::size_t s = 0; s <= last; ++s) {
            if (!(static_cast<double>(deflection_[s]) > deflection_threshold)) {
                continue;
            }
            const float here = deflection_[s];
            if (s > 0 && deflection_[s - 1] > here) {
                continue;
            }
            if (s < last && deflection_[s + 1] > here) {
                continue;
            }
            // A window narrower than the signal scores identically at every
            // position wholly inside it, so a maximum here is a plateau
            // rather than a point. Take its middle, which centres the seed on
            // the signal instead of on whichever end the scan reached last,
            // and emit one peak for the run rather than one per position.
            if (s > 0 && deflection_[s - 1] == here) {
                continue;
            }
            std::size_t end = s;
            while (end < last && deflection_[end + 1] == here) {
                ++end;
            }
            const std::size_t middle = s + (end - s) / 2;

            const Peak found{.start = static_cast<std::uint32_t>(middle),
                             .width = width,
                             .deflection = static_cast<double>(here)};

            if (peaks_.size() < peak_budget_) {
                peaks_.push_back(found);
                if (peaks_.size() == peak_budget_) {
                    // Ordered by `stronger`, so the heap's root is the peak
                    // that sorts LAST: the weakest, which is the one an
                    // eviction has to reach.
                    std::make_heap(peaks_.begin(), peaks_.end(), stronger);
                }
                continue;
            }

            bounded = true;
            if (stronger(found, peaks_.front())) {
                std::pop_heap(peaks_.begin(), peaks_.end(), stronger);
                peaks_.back() = found;
                std::push_heap(peaks_.begin(), peaks_.end(), stronger);
            }
        }
    }
    if (bounded) {
        ++stats_.peaks_overflowed;
    }

    // Strongest deflection first, so the width that fits a signal takes its
    // bins before a wider window that merely contains it can.
    std::sort(peaks_.begin(), peaks_.end(), stronger);

    // Strongest first, and each winner grows onto its own shoulders before
    // the next one is considered.
    //
    // The order matters and the growth has to be inside this loop rather than
    // after it. The ladder is powers of two, so a 21-bin signal is won by a
    // 16-bin window and the five bins it does not cover are still over the
    // threshold. Those bins produce their own narrow peaks, and a greedy pass
    // over ungrown seeds accepts them as separate detections sitting on the
    // shoulders of the real one. Growing the winner first makes them overlap
    // something already taken, which is what removes them.
    //
    // That contract has a precondition the paragraph above did not state and
    // an earlier growth rule did not meet: the winner has to grow all the way
    // to its own shoulders. It cannot suppress what it does not reach. The
    // level below was once a fraction of the seed's own mean excess, which on
    // a loud emitter sits tens of times over the noise, and a root raised
    // cosine at rolloff 0.5 has two thirds of its occupied band below that.
    // The skirt stayed outside accepted_, the clash test at the top of this
    // loop rejects a peak only where it OVERLAPS an accepted band, and each
    // shoulder was duly found again as its own candidate. See
    // edge_floor_fraction in detector.h for the measurements.
    accepted_.clear();
    for (const Peak& peak : peaks_) {
        std::size_t begin = peak.start;
        std::size_t end = begin + peak.width;

        const auto at = std::lower_bound(
            accepted_.begin(), accepted_.end(), begin,
            [](const Peak& held, std::size_t value) { return held.start < value; });

        bool clashes = at != accepted_.end() && static_cast<std::size_t>(at->start) < end;
        if (!clashes && at != accepted_.begin()) {
            const Peak& before = *(at - 1);
            clashes = static_cast<std::size_t>(before.start) + before.width > begin;
        }
        if (clashes) {
            continue;
        }

        // Bounded by the seed's own width on each side, so a detection cannot
        // run away across the span, and by whatever is already accepted
        // either side of it, so the set stays disjoint.
        //
        // The level is the larger of a multiple of the averaged noise's own
        // ripple and a multiple of its power, both per bin and both averaged
        // over the seed. The ripple bar is the working one and the power bar
        // is a backstop; see edge_floor_fraction and edge_floor_sigma for why
        // a level stated only in the second of them loses a weak wide signal.
        const double seed_floor = floor_cumulative_[end] - floor_cumulative_[begin];
        const double seed_sigma = sigma_cumulative_[end] - sigma_cumulative_[begin];
        const double level = std::max(config_.edge_floor_fraction * seed_floor,
                                      config_.edge_floor_sigma * seed_sigma) /
                             static_cast<double>(peak.width);
        const std::size_t reach = peak.width;
        const std::size_t low_limit =
            at == accepted_.begin()
                ? 0
                : static_cast<std::size_t>((at - 1)->start) + (at - 1)->width;
        const std::size_t high_limit = at == accepted_.end() ? bins_ : at->start;

        // Growth steps over a gap shorter than the one that would split the
        // band, which is the same constant read from the other side.
        //
        // A shaped signal has interior nulls. A root-raised-cosine BPSK
        // carrier has one between its main lobe and each sidelobe, two bins
        // wide at this resolution, and growth that stopped dead at the first
        // bin near the floor reported that one transmission as five: a main
        // lobe and four sidelobes, each with its own id and its own age. Two
        // bins is not a boundary between signals, and the rule that decides
        // what is has to be the same rule in both directions or the two
        // disagree about the same gap.
        const std::size_t low_stop = std::max(low_limit, begin > reach ? begin - reach : 0);
        while (begin > low_stop) {
            if (average_[begin - 1] - floor_[begin - 1] > level) {
                --begin;
                continue;
            }
            const std::size_t limit =
                std::min(static_cast<std::size_t>(config_.split_gap_bins), begin - low_stop);
            bool resumed = false;
            for (std::size_t back = 2; back <= limit; ++back) {
                if (average_[begin - back] - floor_[begin - back] > level) {
                    begin -= back;
                    resumed = true;
                    break;
                }
            }
            if (!resumed) {
                break;
            }
        }

        const std::size_t high_stop = std::min(high_limit, std::min(bins_, end + reach));
        while (end < high_stop) {
            if (average_[end] - floor_[end] > level) {
                ++end;
                continue;
            }
            const std::size_t limit =
                std::min(static_cast<std::size_t>(config_.split_gap_bins), high_stop - end);
            bool resumed = false;
            for (std::size_t ahead = 1; ahead < limit; ++ahead) {
                if (average_[end + ahead] - floor_[end + ahead] > level) {
                    end += ahead + 1;
                    resumed = true;
                    break;
                }
            }
            if (!resumed) {
                break;
            }
        }

        accepted_.insert(at, Peak{.start = static_cast<std::uint32_t>(begin),
                                  .width = static_cast<std::uint32_t>(end - begin),
                                  .deflection = peak.deflection});
    }

    // accepted_ is sorted by start and its entries are disjoint, so the
    // candidates come out ascending in frequency and the tracker's sweep can
    // stop early.
    for (std::size_t index = 0; index < accepted_.size(); ++index) {
        const Peak& peak = accepted_[index];
        const std::size_t begin = peak.start;
        const std::size_t end = begin + peak.width;

        // How far outside itself this band may look. accepted_ is sorted by
        // start and its entries are disjoint, so the run between the previous
        // peak's end and the next peak's start is the region this one owns.
        //
        // A BAND THAT STOPS BECAUSE ITS NEIGHBOUR STARTED HAS NOT MEASURED ITS
        // OWN EDGE, and a skirt walk that ran on into the neighbour would
        // report the neighbour's power as this band's tail. BandShape carries
        // how many bins it was given so a reader can tell a sharp edge from no
        // room to look.
        const std::size_t own_low =
            index == 0 ? 0 : accepted_[index - 1].start + accepted_[index - 1].width;
        const std::size_t own_high =
            index + 1 == accepted_.size() ? bins_ : accepted_[index + 1].start;

        // The occupied band: the ITU definition, the span holding
        // occupied_power_fraction of the excess with the rest split evenly
        // between the two tails. This is where fine bins do their job. The
        // summed window is as wide as the ladder rung that won, which for a
        // narrow carrier can be a thousand bins, and trimming it to the power
        // it actually carries is what turns a detection into a bandwidth.
        double total = 0.0;
        for (std::size_t i = begin; i < end; ++i) {
            total += std::max(0.0, average_[i] - floor_[i]);
        }
        if (total <= 0.0) {
            continue;
        }

        const double tail = total * (1.0 - config_.occupied_power_fraction) * 0.5;

        std::size_t low = begin;
        double running = 0.0;
        for (std::size_t i = begin; i < end; ++i) {
            const double excess = std::max(0.0, average_[i] - floor_[i]);
            if (running + excess > tail) {
                low = i;
                break;
            }
            running += excess;
        }

        std::size_t high = end - 1;
        running = 0.0;
        for (std::size_t i = end; i-- > begin;) {
            const double excess = std::max(0.0, average_[i] - floor_[i]);
            if (running + excess > tail) {
                high = i;
                break;
            }
            running += excess;
        }
        if (high < low) {
            high = low;
        }

        // Two adjacent signals deflect more together than either does alone,
        // so the ladder prefers the pair and hands back one band across both.
        // An interior run of bins sitting at the noise floor says that is
        // what happened.
        const std::size_t count = high - low + 1;
        separator_.assign(count, 0);
        std::size_t i = 0;
        while (i < count) {
            if (average_[low + i] > floor_[low + i] * gap_ratio_) {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < count && average_[low + j] <= floor_[low + j] * gap_ratio_) {
                ++j;
            }
            if (j - i >= config_.split_gap_bins) {
                std::fill(separator_.begin() + static_cast<std::ptrdiff_t>(i),
                          separator_.begin() + static_cast<std::ptrdiff_t>(j),
                          std::uint8_t{1});
            }
            i = j;
        }

        bool emitted = false;
        i = 0;
        while (i < count) {
            if (separator_[i] != 0) {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < count && separator_[j] == 0) {
                ++j;
            }
            emitted = emit_candidate(low + i, low + j - 1, own_low, own_high) || emitted;
            i = j;
        }
        if (!emitted) {
            static_cast<void>(emit_candidate(low, high, own_low, own_high));
        }
    }
}

bool Detector::emit_candidate(std::size_t first,
                              std::size_t last,
                              std::size_t own_low,
                              std::size_t own_high) {
    if (last < first || last >= bins_) {
        return false;
    }
    const auto count = static_cast<double>(last - first + 1);
    const double excess = excess_cumulative_[last + 1] - excess_cumulative_[first];
    const double noise = (floor_cumulative_[last + 1] - floor_cumulative_[first]) / count;
    if (excess <= 0.0 || noise <= 0.0) {
        return false;
    }

    // The conversion the whole convention rests on. The noise power spectral
    // density is the per-bin floor over the bin width, so the noise inside
    // the 2500 Hz reference bandwidth is that density times 2500, and the
    // signal power is the excess summed over the band. The analysis window's
    // noise-equivalent bandwidth multiplies the signal sum and the noise sum
    // by the same factor and cancels out of the ratio exactly, which is why
    // no window term appears here.
    const double snr = excess * bin_width_hz_ / (noise * kReferenceBandwidthHz);
    if (!(snr > threshold_linear_)) {
        return false;
    }

    double peak = 0.0;
    for (std::size_t i = first; i <= last; ++i) {
        peak = std::max(peak, average_[i]);
    }

    const double low_edge = bin_zero_hz_ + (static_cast<double>(first) - 0.5) * bin_width_hz_;
    const double high_edge = bin_zero_hz_ + (static_cast<double>(last) + 0.5) * bin_width_hz_;

    Candidate candidate;
    candidate.first_bin = static_cast<std::uint32_t>(first);
    candidate.last_bin = static_cast<std::uint32_t>(last);
    candidate.snr_2500_db = 10.0 * std::log10(snr);

    // Against the threshold IN FORCE rather than characterise's own default.
    // The operator moves detection_threshold_db, and a margin measured against
    // a constant would slide every reading whenever they did: raising the bar
    // to 20 dB would make every surviving detection look weaker rather than
    // reporting, correctly, that what is left cleared a harder test.
    candidate.margin_confidence = characterise::margin_confidence(
        candidate.snr_2500_db, config_.detection_threshold_db);
    candidate.noise_floor_dbfs = linear_to_db(noise);
    candidate.peak_dbfs = linear_to_db(peak);
    candidate.center =
        config_.source_center + static_cast<dsp::Hertz>(std::llround(0.5 * (low_edge + high_edge)));
    candidate.bandwidth = static_cast<dsp::Hertz>(std::llround(high_edge - low_edge));

    // Measured last, after the band is known to be a candidate at all, so a
    // band that fails the threshold costs nothing. The bounds are widened to
    // contain the band before they are passed on: a split segment sits inside
    // its parent's region rather than at its edge, and measure_band refuses
    // bounds that do not contain what they bound.
    candidate.shape = measure_band(excess_, first, last, std::min(own_low, first),
                                   std::max(own_high, last + 1));

    candidates_.push_back(candidate);
    return true;
}

void Detector::reject_residual(double elapsed_seconds) {
    // 10/ln(10). An exponential average with no input left decays by one
    // neper per time constant, and a neper is this many decibels, so this
    // over average_seconds is the dB per second a band falls at once the
    // thing that filled it has stopped. Nothing that is still transmitting
    // falls at exactly that rate, which is the whole discriminator. See
    // DetectorConfig::residual_rate_tolerance.
    constexpr double kDbPerNeper = 4.342944819032518;

    // Mean per-bin excess over a band, in decibels. This is the statistic the
    // run is measured on, and it is measured over a band that does not move
    // while a run lasts, so that a fall is the power falling rather than the
    // accepted extent shrinking. See DetectorConfig::residual_rate_tolerance.
    // THE CLAMP HERE IS A BACKSTOP AGAINST UNDEFINED BEHAVIOUR AND NOT A
    // RANGE RULE, and treating it as one is how part_of below went wrong for
    // months.
    //
    // Every caller passes bins from a candidate, and emit_candidate refuses
    // anything with last >= bins_, so on correct input neither min() ever
    // fires. That makes it silent by construction: a caller that computed a
    // nonsense bin gets a plausible number back rather than a crash or a
    // refusal, and the nonsense is laundered into a decibel figure the rule
    // above then acts on. part_of handed this 0xFFFFFFFF and got the mean
    // over the whole spectrum, which reads exactly like a band that is not
    // falling.
    //
    // It stays, because the alternative at this point is indexing
    // excess_cumulative_ out of bounds. Anything computing a bin to pass in
    // bounds it itself.
    const auto level_of = [this](std::uint32_t first, std::uint32_t last) {
        const std::size_t low = std::min<std::size_t>(first, bins_ - 1);
        const std::size_t high = std::min<std::size_t>(last, bins_ - 1);
        const auto count = static_cast<double>(high - low + 1);
        const double excess = excess_cumulative_[high + 1] - excess_cumulative_[low];
        return linear_to_db(excess / count);
    };

    // The p'th of kResidualParts equal parts of [first, last]. A support
    // narrower than the part count gives overlapping one-bin parts rather
    // than empty ones, which measures the same band several times and is
    // harmless; an empty one would divide by zero.
    //
    // WHAT THIS PARAGRAPH USED TO LEAVE OUT, and it was the whole of the
    // edge case. The old form computed the high edge as
    // first + span*(p+1)/kResidualParts - 1 in uint32 and leaned on
    // std::max(low, high) to pull a high edge below the low one back up. At
    // first > 0 that works, because first - 1 is a smaller unsigned than
    // first. At first == 0 with a span under kResidualParts the subtraction
    // underflows to 0xFFFFFFFF, std::max KEEPS it, and level_of clamps it to
    // bins_ - 1: the "part" is then bin 0 to the top of the spectrum, which
    // is a mean over the whole span and not over any part of this candidate.
    //
    // The consequence is the opposite of a missed band. Every decision reads
    // the same whole-span mean, which barely moves because it is dominated
    // by thousands of bins of noise, so that part records no fall, the
    // uniformity test never passes, and a candidate starting at bin 0 and
    // narrower than kResidualParts can never be withheld as residual. Such a
    // candidate is reachable: growth runs down to bin 0 and the occupied-band
    // trim only moves the low edge inwards when the tail carries power, so a
    // narrow emitter at the bottom of the span produces exactly it.
    //
    // Differencing the two offsets before either is added to first keeps
    // every intermediate at or above the span's own start, so the bound is a
    // property of the arithmetic rather than of a max() downstream.
    const auto part_of = [&level_of](std::uint32_t first, std::uint32_t last, std::size_t p) {
        const auto span = static_cast<std::uint64_t>(last - first + 1U);
        const auto low_offset = static_cast<std::uint32_t>(span * p / kResidualParts);
        const auto high_offset = static_cast<std::uint32_t>(span * (p + 1) / kResidualParts);
        const std::uint32_t last_offset =
            high_offset > low_offset ? high_offset - 1U : low_offset;
        return level_of(first + low_offset, first + last_offset);
    };

    decaying_next_.clear();
    decaying_next_.reserve(candidates_.size());

    std::size_t kept = 0;
    for (std::size_t c = 0; c < candidates_.size(); ++c) {
        const Candidate candidate = candidates_[c];

        // Matched by bin overlap rather than by identity, because this runs
        // before anything has one.
        //
        // WHAT THIS PARAGRAPH USED TO SAY: "Largest overlap wins, so when a
        // band comes apart the run goes to the piece that inherits most of it
        // rather than to whichever piece the sweep reached first. That is
        // only about WHICH piece continues the run."
        //
        // It describes the opposite of what the loop does, which matters
        // because it is the paragraph anyone reads first when a split
        // residual behaves unexpectedly. The sweep is per CANDIDATE and
        // nothing marks an entry as taken, so matching is many to one: a band
        // that comes apart puts all of its pieces on the same entry and all
        // of them continue the same run, and a split residual is therefore
        // withheld whole rather than in its largest piece only. Largest
        // overlap decides the other direction, which entry a candidate takes
        // when several previous bands overlap it, and that is two bands
        // merging rather than one coming apart.
        //
        // What keeps a split from reading as a fall is the fixed measurement
        // band below, and that part was right.
        const Decaying* matched = nullptr;
        std::uint32_t best_overlap = 0;
        for (const Decaying& held : decaying_) {
            if (held.last_bin < candidate.first_bin || held.first_bin > candidate.last_bin) {
                continue;
            }
            const std::uint32_t overlap = std::min(held.last_bin, candidate.last_bin) -
                                          std::max(held.first_bin, candidate.first_bin) + 1U;
            if (overlap > best_overlap) {
                best_overlap = overlap;
                matched = &held;
            }
        }

        // A run is a stretch of consecutive decisions over which the band has
        // been falling, throughout, at the rate an emptying average falls at.
        // Both halves of that are load-bearing.
        //
        // The rate is measured over the whole run rather than step by step,
        // because one decision's statistic carries the averaged noise's own
        // ripple, which on a narrow band is a sizeable fraction of one
        // decision's worth of decay: a step-by-step test would need a
        // tolerance wide enough to catch anything. Over several decisions the
        // ripple averages down and the decay does not.
        //
        // And a run whose rate has left the window starts again HERE rather
        // than surviving with its history. Ripple alone produces a fall about
        // half the time, so four consecutive falls turn up on their own once
        // in sixteen decisions per band, and a run that began that way before
        // a real stop carries flat seconds into run_seconds and dilutes the
        // rate for as long as it takes them to wash out. Measured on the
        // post-stop scene, one of the three stations had exactly that and
        // stayed Live for 1.11 s after it stopped against 0.33 for the other
        // two. Restarting costs one decision on a clean stop and removes the
        // dependence on what the band was doing beforehand.
        Decaying now{.first_bin = candidate.first_bin,
                     .last_bin = candidate.last_bin,
                     .run_first_bin = candidate.first_bin,
                     .run_last_bin = candidate.last_bin,
                     .level_db = 0.0,
                     .run_level_db = 0.0,
                     .run_seconds = 0.0,
                     .run = 0};

        // A RESTART WHEN THE CANDIDATE LEAVES THE FROZEN SUPPORT WAS TRIED
        // HERE AND TAKEN BACK OUT, recorded so it is not tried again.
        //
        // The argument for it is sound on its face: level_of reads the frozen
        // support and the verdict lands on the current candidate, so if the
        // candidate has grown past the support the measurement is not about
        // the band being suppressed. It rests on a premise that is false,
        // which is that a decaying signal's accepted extent only ever
        // shrinks. It does not: the local noise floor under a loud wide
        // station is biased up by the station itself, so as the station
        // decays the percentile estimate comes down, the excess at the edge
        // bins rises and the growth stage reaches further. Measured
        // 2026-09-20 on the three-station post-stop scene, restarting on that
        // put each station's Live time after its stop up from 0.32 s to
        // 0.90 s and the published row from 3.30 s to 3.95 s, past the 3.8 s
        // bar in tests/detect/test_detector_scene.cpp, and both cases that
        // open the window to its far end to prove the rule has teeth stopped
        // dropping anything.
        //
        // And it does not answer the case it was proposed for. The two
        // emitters' shared band settles at one extent and stays there for the
        // whole blackout, so containment holds throughout: with the restart
        // and nothing else the blackout was 3.54 s against a 3.00 s hold.
        // What answers it is the part test below.
        bool decaying = false;
        if (matched != nullptr) {
            const double carried = level_of(matched->run_first_bin, matched->run_last_bin);
            if (carried < matched->level_db) {
                const double seconds = matched->run_seconds + elapsed_seconds;
                const double expected = kDbPerNeper * seconds / config_.average_seconds;
                const double fall = matched->run_level_db - carried;

                // AND NO PART OF THE BAND MAY BE HOLDING UP, which is the
                // half a mean cannot answer and the reason this rule used to
                // silence transmitters that never stopped.
                //
                // An average with no input empties everywhere at once, so
                // every part of the band falls by whatever the whole fell by.
                // A band carrying a dead emitter and a live one does not, and
                // the mean cannot tell: it follows whichever carries the
                // power. Two emitters closer than split_gap_bins are one
                // candidate, so a loud one stopping beside a quiet one reads
                // as the whole band emptying for as long as the loud one's
                // average takes to come down to the quiet one's level, which
                // is its whole separation in decibels and several times the
                // hold. The part holding the quiet emitter sees it at once,
                // because that part never falls at all. See
                // DetectorConfig::residual_rate_tolerance.
                if (static_cast<std::size_t>(matched->run_last_bin - matched->run_first_bin) + 1U <
                    kResidualParts) {
                    ++stats_.residual_parts_degenerate;
                }

                bool uniform = true;
                for (std::size_t p = 0; uniform && p < kResidualParts; ++p) {
                    const double part_fall =
                        matched->run_part_db[p] -
                        part_of(matched->run_first_bin, matched->run_last_bin, p);
                    uniform = part_fall >= kResidualPartFloor * fall;
                }

                // Two-sided. A fall short of the window is a signal fading of
                // its own accord and a fall past it is geometry or noise, and
                // neither is an average emptying out.
                if (uniform && fall >= (1.0 - config_.residual_rate_tolerance) * expected &&
                    fall <= (1.0 + config_.residual_rate_tolerance) * expected) {
                    decaying = true;
                    now.run_first_bin = matched->run_first_bin;
                    now.run_last_bin = matched->run_last_bin;
                    now.level_db = carried;
                    now.run_level_db = matched->run_level_db;
                    now.run_seconds = seconds;
                    now.run = matched->run + 1;
                    now.run_part_db = matched->run_part_db;
                }
            }
        }
        if (!decaying) {
            // The run starts over on this candidate's own band, so the next
            // decision compares like with like.
            now.level_db = level_of(now.run_first_bin, now.run_last_bin);
            now.run_level_db = now.level_db;
            for (std::size_t p = 0; p < kResidualParts; ++p) {
                now.run_part_db[p] = part_of(now.run_first_bin, now.run_last_bin, p);
            }
        }
        decaying_next_.push_back(now);

        if (config_.residual_decisions > 0 && now.run >= config_.residual_decisions) {
            ++stats_.candidates_residual;
            continue;
        }
        candidates_[kept] = candidate;
        ++kept;
    }

    candidates_.resize(kept);

    // An entry no candidate matched this decision is stale and is not
    // carried: the band it described is gone, and a run that resumed against
    // it later would be measuring across a hole.
    decaying_.swap(decaying_next_);
}

void Detector::update_tracks(dsp::SampleIndex now, double elapsed_seconds) {
    // Ascending in frequency, so the pair sweep below can stop rather than
    // walk every candidate for every track.
    std::sort(all_.begin(), all_.end(), [](const Track& a, const Track& b) {
        if (a.center != b.center) {
            return a.center < b.center;
        }
        return a.id < b.id;
    });

    const auto track_count = all_.size();
    const auto candidate_count = candidates_.size();

    const auto band_of_track = [](const Track& track) {
        const double half = 0.5 * static_cast<double>(std::max<dsp::Hertz>(1, track.bandwidth));
        return std::pair<double, double>{static_cast<double>(track.center) - half,
                                         static_cast<double>(track.center) + half};
    };
    const auto band_of_candidate = [](const Candidate& candidate) {
        const double half = 0.5 * static_cast<double>(std::max<dsp::Hertz>(1, candidate.bandwidth));
        return std::pair<double, double>{static_cast<double>(candidate.center) - half,
                                         static_cast<double>(candidate.center) + half};
    };

    pairs_.clear();
    for (std::size_t t = 0; t < track_count; ++t) {
        const Track& track = all_[t];
        const auto [track_low, track_high] = band_of_track(track);
        const double track_width = track_high - track_low;

        for (std::size_t c = 0; c < candidate_count; ++c) {
            const auto [low, high] = band_of_candidate(candidates_[c]);
            if (high < track_low) {
                continue;
            }
            if (low > track_high) {
                break;
            }
            const double width = high - low;
            const double overlap = std::min(track_high, high) - std::max(track_low, low);
            if (overlap <= 0.0) {
                continue;
            }

            // Gated on the permissive measure and ranked on the strict one.
            // The gate has to accept a track whose measured bandwidth moved,
            // or an id churns every time a signal breathes. The rank has to
            // prefer a candidate that matches a track's width over one that
            // merely swallows it, or the wide band produced by two signals
            // merging steals the id of whichever narrow track it happens to
            // reach first.
            if (overlap / std::min(track_width, width) < config_.association_overlap) {
                continue;
            }
            pairs_.push_back(Pair{.track = static_cast<std::uint32_t>(t),
                                  .candidate = static_cast<std::uint32_t>(c),
                                  .score = overlap / std::max(track_width, width),
                                  .first_seen = track.first_seen,
                                  .id = track.id});
        }
    }

    std::sort(pairs_.begin(), pairs_.end(), [](const Pair& a, const Pair& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        if (a.first_seen != b.first_seen) {
            return a.first_seen < b.first_seen;
        }
        if (a.id != b.id) {
            return a.id < b.id;
        }
        return a.candidate < b.candidate;
    });

    candidate_of_track_.assign(track_count, kNoAssignment);
    track_of_candidate_.assign(candidate_count, kNoAssignment);

    // One to one, taken best first. docs/detection.md: "associate by overlap"
    // is not a rule when two tracks overlap one candidate, because without an
    // assignment step both claim it and both look confirmed.
    for (const Pair& pair : pairs_) {
        if (candidate_of_track_[pair.track] != kNoAssignment) {
            continue;
        }
        if (track_of_candidate_[pair.candidate] != kNoAssignment) {
            continue;
        }
        candidate_of_track_[pair.track] = pair.candidate;
        track_of_candidate_[pair.candidate] = pair.track;
    }

    // The merge rule, applied after the assignment rather than folded into
    // its ranking. When several tracks are gated to one candidate the
    // candidate belongs to the oldest of them, which is the one with the most
    // evidence behind it, and the rest become its children. Letting the
    // ranking decide would hand the id to whichever track happened to have
    // the closest bandwidth that decision.
    std::vector<std::uint32_t> gated;
    for (std::size_t c = 0; c < candidate_count; ++c) {
        const std::uint32_t owner = track_of_candidate_[c];
        if (owner == kNoAssignment) {
            continue;
        }
        // Only a born track can be a party to a merge, on either side. A
        // pending one has not earned an identity yet, so it neither keeps a
        // candidate an older track wants nor survives as a child: it goes
        // back to being unassigned and the birth rule discards it. Letting a
        // pending track become a child instead handed a permanent id to
        // whatever a transition threw off, with one decision behind it.
        gated.clear();
        if (all_[owner].state != TrackState::Pending) {
            gated.push_back(owner);
        }
        for (const Pair& pair : pairs_) {
            if (pair.candidate != c || pair.track == owner) {
                continue;
            }
            if (candidate_of_track_[pair.track] != kNoAssignment) {
                continue;
            }
            if (all_[pair.track].state == TrackState::Pending) {
                continue;
            }
            gated.push_back(pair.track);
        }
        if (gated.empty() || (gated.size() == 1 && gated.front() == owner)) {
            continue;
        }

        std::uint32_t eldest = gated.front();
        for (const std::uint32_t t : gated) {
            const Track& a = all_[t];
            const Track& b = all_[eldest];
            if (std::tie(a.first_seen, a.id) < std::tie(b.first_seen, b.id)) {
                eldest = t;
            }
        }
        if (eldest != owner) {
            candidate_of_track_[owner] = kNoAssignment;
            candidate_of_track_[eldest] = static_cast<std::uint32_t>(c);
            track_of_candidate_[c] = eldest;
        }

        const std::uint64_t parent = all_[eldest].id;
        for (const std::uint32_t t : gated) {
            if (t == eldest) {
                continue;
            }
            Track& child = all_[t];
            if (child.state != TrackState::Merged || child.merged_into != parent) {
                ++stats_.merges;
            }
            child.state = TrackState::Merged;
            child.merged_into = parent;
            child.last_seen = now;
            // last_detected is deliberately NOT advanced, so the ordinary
            // hold still bounds a child. What the merge suspends is the
            // confidence decay, because the parent's detection is evidence
            // that something is in the child's band and a track being held
            // for a reason is not the same as one being held for none. A
            // merge that outlasts the hold drops the child and a later split
            // issues a new id, which is honest: the operator has not seen
            // that signal separately for longer than anything else is held.
            // Letting a child live for as long as its parent instead makes
            // any track that is ever swallowed immortal, including the
            // short-lived ones a transition throws off.
        }
    }

    const double decay = std::exp2(-elapsed_seconds / config_.confidence_half_life_seconds);
    const double hold_samples = config_.bootstrap_hold_seconds *
                                static_cast<double>(config_.source_rate);

    std::vector<Track> survivors;
    survivors.reserve(all_.size() + candidate_count);

    for (std::size_t t = 0; t < track_count; ++t) {
        Track track = all_[t];
        const std::uint32_t assigned = candidate_of_track_[t];

        if (assigned != kNoAssignment) {
            const Candidate& candidate = candidates_[assigned];

            if (track.state == TrackState::Merged) {
                ++stats_.splits;
            }
            track.merged_into = 0;

            const double smoothing =
                track.state == TrackState::Pending ? 1.0 : config_.centre_smoothing;
            const double centre = static_cast<double>(track.center) +
                                  smoothing * static_cast<double>(candidate.center - track.center);
            const double width =
                static_cast<double>(track.bandwidth) +
                smoothing * static_cast<double>(candidate.bandwidth - track.bandwidth);
            track.center = static_cast<dsp::Hertz>(std::llround(centre));
            track.bandwidth = std::max<dsp::Hertz>(1, static_cast<dsp::Hertz>(std::llround(width)));
            track.snr_2500_db += smoothing * (candidate.snr_2500_db - track.snr_2500_db);

            // From the track's smoothed SNR rather than the candidate's own,
            // so it follows the track instead of one decision's measurement
            // noise. Recomputed rather than smoothed in its own right: the map
            // is nonlinear, so smoothing the output would not be the map of
            // the smoothed input and the number would stop matching its own
            // definition.
            track.margin_confidence = characterise::margin_confidence(
                track.snr_2500_db, config_.detection_threshold_db);

            // Taken rather than blended, per the field's own comment. This is
            // the one place a track sees a candidate's arrays before the next
            // decision overwrites them.
            track.shape = candidate.shape;
            // A level over other bins is another quantity: start it again.
            if (track.level_bins_known && (track.level_first_bin != candidate.first_bin ||
                                           track.level_last_bin != candidate.last_bin)) {
                track.level_frames = 0;
                track.level_mean_db = 0.0;
                track.level_m2 = 0.0;
            }
            track.level_first_bin = candidate.first_bin;
            track.level_last_bin = candidate.last_bin;
            track.level_bins_known = true;

            ++track.hits;
            track.misses = 0;
            track.last_detected = now;
            track.last_seen = now;
            track.confidence += (1.0 - track.confidence) * config_.confidence_rise;

            if (track.state == TrackState::Pending) {
                if (track.hits >= config_.birth_hits) {
                    track.state = TrackState::Live;
                    ++stats_.tracks_born;
                }
            } else {
                track.state = TrackState::Live;
            }

            update_channel(track);
            survivors.push_back(track);
            continue;
        }

        if (track.state == TrackState::Pending) {
            // Birth is consecutive or it is nothing. A candidate that appears
            // every other decision is noise crossing the threshold, and
            // counting it toward a birth would make birth_hits a ceiling on
            // the false-alarm rate rather than a floor under it.
            continue;
        }

        const bool merged = track.state == TrackState::Merged;
        if (!merged) {
            // A spur being cancelled drops out because it is cancelled,
            // which is not a key-up and must not disqualify it.
            if (track.state == TrackState::Live && !cancelling(track.center)) {
                ++track.held_spells;
            }
            ++track.misses;
            track.state = TrackState::Held;
            track.confidence *= decay;
        }
        track.last_seen = now;

        const auto silent = static_cast<double>(now - track.last_detected);
        if (track.confidence < config_.drop_confidence || silent > hold_samples) {
            ++stats_.tracks_dropped;
            continue;
        }
        survivors.push_back(track);
    }

    for (std::size_t c = 0; c < candidate_count; ++c) {
        if (track_of_candidate_[c] != kNoAssignment) {
            continue;
        }
        if (survivors.size() >= config_.max_tracks) {
            ++stats_.births_refused;
            continue;
        }

        const Candidate& candidate = candidates_[c];
        Track track;
        track.id = next_id_++;
        track.state = TrackState::Pending;
        track.center = candidate.center;
        track.bandwidth = std::max<dsp::Hertz>(1, candidate.bandwidth);
        track.snr_2500_db = candidate.snr_2500_db;
        track.margin_confidence = candidate.margin_confidence;
        track.shape = candidate.shape;
        track.level_first_bin = candidate.first_bin;
        track.level_last_bin = candidate.last_bin;
        track.level_bins_known = true;
        track.confidence = config_.confidence_rise;
        track.first_seen = now;
        track.last_seen = now;
        track.last_detected = now;
        track.hits = 1;

        // A track born where an emitter was picks up what was learned about
        // it. Keyups are counted below, once it is live, so a pending track
        // that dies as noise does not count as one.
        if (refine::EmitterMemory* emitter = emitters_.match(track.center, track.bandwidth);
            emitter != nullptr) {
            track.refinement = emitter->refinement;
            track.emitter = emitter->id;
        }

        if (track.hits >= config_.birth_hits) {
            track.state = TrackState::Live;
            ++stats_.tracks_born;
        }
        update_channel(track);
        survivors.push_back(track);
    }

    all_ = std::move(survivors);
    std::sort(all_.begin(), all_.end(), [](const Track& a, const Track& b) {
        if (a.center != b.center) {
            return a.center < b.center;
        }
        return a.id < b.id;
    });

    // A live track keeps its emitter remembered. Coming live after the
    // emitter was quiet for kKeyupGapSeconds is a keyup, whether that is a new
    // track or a held one resuming: either way the transmitter went away and
    // came back.
    const auto keyup_gap = static_cast<dsp::SampleIndex>(
        refine::kKeyupGapSeconds * static_cast<double>(std::max<dsp::SampleRate>(1, config_.source_rate)));
    for (const Track& track : all_) {
        if (track.state != TrackState::Live || track.emitter == 0) {
            continue;
        }
        if (refine::EmitterMemory* emitter = emitters_.find(track.emitter); emitter != nullptr) {
            if (now > emitter->last_live && now - emitter->last_live > keyup_gap &&
                !cancelling(track.center)) {
                ++emitter->keyups;
            }
            emitter->last_live = now;
        }
    }
    emitters_.forget_older_than(
        now, static_cast<dsp::SampleIndex>(
                 refine::kEmitterMemorySeconds *
                 static_cast<double>(std::max<dsp::SampleRate>(1, config_.source_rate))));
    mark_spurs(now);
    mark_hd_hybrids(now);

    tracks_.clear();
    for (const Track& track : all_) {
        if (track.state != TrackState::Pending) {
            tracks_.push_back(track);
        }
    }
}

void Detector::mark_hd_hybrids(dsp::SampleIndex now) {
    // The smoothing on the two levels: enough that one decision's noise does
    // not move a hover card's figure by a decibel, little enough that a
    // station raising its sidebands shows within a few seconds.
    constexpr double kLevelSmoothing = 0.3;
    for (Track& track : all_) {
        if (track.state != TrackState::Live || track.last_detected != now ||
            track.bandwidth < kHdMinimumTrackBandwidthHz) {
            continue;
        }
        const HdSidebandReading reading = measure_hd_sidebands(
            average_, floor_, bin_zero_hz_, bin_width_hz_,
            static_cast<double>(track.center - config_.source_center));
        if (!reading.measured) {
            continue;
        }
        if (reading.hybrid) {
            track.hd_fails = 0;
            const double weight = track.hd_passes == 0 && !track.hd_hybrid ? 1.0 : kLevelSmoothing;
            track.hd_lower_dbc += weight * (reading.lower_dbc - track.hd_lower_dbc);
            track.hd_upper_dbc += weight * (reading.upper_dbc - track.hd_upper_dbc);
            ++track.hd_passes;
            if (track.hd_passes >= kHdConfirmDecisions) {
                track.hd_hybrid = true;
            }
        } else {
            track.hd_passes = 0;
            ++track.hd_fails;
            if (track.hd_fails >= kHdReleaseDecisions) {
                track.hd_hybrid = false;
            }
        }
    }
}

void Detector::update_channel(Track& track) const {
    if (config_.grid_channels == 0) {
        track.channel_valid = false;
        track.channel = 0;
        track.channel_index = 0;
        return;
    }

    const auto channels = static_cast<std::int64_t>(config_.grid_channels);
    const dsp::Hertz baseband = track.center - config_.source_center;
    const double exact = static_cast<double>(baseband) * static_cast<double>(channels) /
                         static_cast<double>(config_.source_rate);

    // place() rounds to the nearest channel, so a track parked on a boundary
    // flips every time the measurement moves a hertz, and each flip is a
    // different coarse channel, a different residual, a completely different
    // tap table and a half-megabyte upload. The extra distance below is what
    // stops that being a property of the noise.
    const double distance = std::abs(exact - static_cast<double>(track.channel_index));
    if (!track.channel_valid || distance > 0.5 + config_.channel_hysteresis) {
        track.channel_index = divide_nearest(baseband * channels, config_.source_rate);
        track.channel_valid = true;
    }

    std::int64_t wrapped = track.channel_index % channels;
    if (wrapped < 0) {
        wrapped += channels;
    }
    track.channel = static_cast<std::uint32_t>(wrapped);
}

}  // namespace revenant::detect
