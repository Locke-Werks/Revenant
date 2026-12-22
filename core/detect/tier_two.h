// Tier two of docs/detection.md: which tracks get a probe receiver, and what
// happens to the answer.
//
// core/engine/probe.h is the receiver side, a pool of receivers the engine
// places on detections for itself. This is the other side: it reads the
// detector's tracks after each decision, decides which of them to probe,
// submits them, and hands every answer that comes back to
// Detector::record_probe, which keeps it and lets it change the reported
// family only when characterise::may_drive_detection says it may.
//
// THE SCHEDULE, WHICH IS A CHOICE MADE HERE
//
// Strongest and on-screen unclassified first, with age as the guard against
// starving anything. The order, first key first:
//
//   1. Starved: a track that has been eligible for TierTwoConfig::starve_seconds
//      without being looked at goes ahead of everything, longest wait first.
//   2. Refinement last: a track that already has a family, see pick().
//   3. Viewed: a track inside a span a client is looking at, set_viewed().
//   4. Novelty: never probed before a re-look.
//   5. Strength: higher snr_2500_db first.
//   6. Age: born first, or for a re-look asked longest ago, then the id.
//
// WHAT THIS USED TO SAY: "Oldest unclassified first, and not round robin. A
// track that has never been probed outranks every track that has, and among
// those the one born first goes first." Measured on 2026-11-03: a cold engine
// at a display's -0.5 dB threshold had about twenty tracks at 3.7 s, mostly
// noise born at the same decision as the stations, and oldest-first spent the
// pool's first cycles on them; the first label came at 26.7 s. A strong
// track is the one a probe can answer and the one an operator looks at, so it
// goes first; the starvation bound keeps a weak one from waiting for ever.
//
// Not round robin: a steady station reprobed every cycle is a receiver not
// looking at the track born a second ago. A track that was probed and came
// back without a family it may drive with waits
// TierTwoConfig::reprobe_seconds before it is eligible again. A track that
// has a family is not probed again except to refine it: a transmission does
// not change modulation halfway through, and the pool is small.
//
// Only Live tracks. A Held one has no transmission to collect and a Merged
// one is inside another track's band, where a probe would characterise the
// other track.
//
// AN EMITTER IS PROBED WHOLE, NOT LINE BY LINE
//
// The detector reports a talker on AM or FM as several tracks, a carrier and
// the stretches of sideband the averaged spectrum shows beside it, and one on
// single sideband as the stretches of its voice channel. docs/detection.md
// measured what probing those one at a time does: a probe sized to one
// sideband sees the carrier off centre with one sideband beside it and calls
// it a carrier, so an AM talker's brackets read CW and an FM talker's read AM,
// CW or BPSK. So tier two follows the tracks with a detect::LineGrouper at
// TierTwoConfig::emitter_gap_hz and treats a group as one emitter: one probe
// at the centre of the group's extent and as wide as it, and the answer
// recorded on every line in it. A line that joins the group later, which is
// what a sideband does when the talker starts again after a pause, is given
// the emitter's answer without a probe of its own. A line that is in a group
// is never probed on its own.
//
// What reaches the wire is one detection per emitter: core/rpc's server
// passes the track list and emitters() below through fold_emitters() before
// it publishes, so a talker is one bracket. WHAT THIS PARAGRAPH USED TO SAY:
// "What reaches the wire is still one detection per track, each carrying the
// emitter's label; publishing one detection per emitter is core/rpc's".
//
// THREADING
//
// step() is the one producer and the one consumer core/engine/probe.h asks
// for, so it has to be called from one thread. revenant-cli calls it from the
// spectrum sink, right after the decision it reads, which is the thread that
// owns the detector anyway.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/detect/detector.h"
#include "core/detect/groups.h"
#include "core/dsp/types.h"
#include "core/engine/engine.h"
#include "core/error.h"

namespace revenant::detect {

// THE MOST LONG IDENTIFICATION DWELLS ONE TRACK OR EMITTER IS GIVEN: the first
// and two more, each only while the one before came back with no protocol.
//
// WHY MORE THAN ONE. Where a dwell's five seconds fall in the signal is set by
// when the probe pool places it, which is the wall clock and the pool's load,
// and some placements do not verify framing a later one does. Traced under a
// parallel build, 2 of 42 runs of tools/siggen/labelled.h's RTTY on 16
// channels had their one dwell come back unverified at 15.0 and 23.2 s of
// stream, while runs that verified had their dwell placed within a tenth of a
// second of the first; with one dwell that answer was final and the track
// read 2FSK for the rest of the scene. GitHub issue #2 has the traces.
//
// WHY TWO MORE AND NOT MORE THAN THAT. THIS FILE'S CHOICE, not a measured bar.
// Every dwell is five seconds of a probe receiver, and a narrow track that
// carries no protocol at all, a carrier or keyed CW nobody can frame, comes
// back unverified every time, so the bound is what such a track costs the
// pool: fifteen seconds of one receiver over its life instead of five. At the
// one-in-twenty an unlucky placement was seen at, three independent ones all
// failing is about one in eight thousand. Retries also go behind every first
// dwell, and the whole identification schedule behind the classification
// one, so they spend only what coverage leaves.
inline constexpr std::uint32_t kIdentifyDwells = 3;

// A track that already has a family waits this many retry intervals between
// probes that only drill its label down. See pick().
inline constexpr dsp::SampleIndex kRefineReprobeFactor = 3;

struct TierTwoConfig {
    // Needed to turn sample indices into seconds; DetectorConfig::source_rate.
    dsp::SampleRate source_rate = 0;

    // How long a track whose answer could not drive anything waits before it
    // is probed again. Ten seconds is five dwells at the floor bucket, so a
    // pool of four gets through twenty other tracks before it comes back to
    // one it has already asked about.
    double reprobe_seconds = 10.0;

    // How long an eligible track may wait for its look before it goes ahead
    // of every stronger or viewed one. For a track never probed the wait is
    // counted from its birth, for a re-look from when it became due again.
    //
    // WHY 15 s. THIS FILE'S CHOICE, not a measured bar: a pool of four at the
    // 2 s dwell gets through about twenty tracks in ten seconds, so a bound
    // of one and a half such cycles lets strength and the view decide nearly
    // every pick while still putting the weakest track in front of a probe
    // within a quarter of a minute.
    double starve_seconds = 15.0;

    // Tracks whose occupied bands come within this of each other are one
    // emitter, through LineGroupConfig::edge_gap_hz. Zero probes every track
    // on its own, which is what tier two did before it.
    //
    // WHY 400 Hz. The voice channel starts 300 Hz from the carrier, so an AM
    // or FM talker leaves a hole at most 300 Hz wide either side of its
    // carrier's line, plus whatever the edges of the two bands the detector
    // measured leave; the sideband stretches of one voice channel otherwise
    // touch. Measured on tools/siggen/voice.h's scene through
    // tests/detect/test_voice_survey.cpp: the widest hole inside one emitter
    // and the narrowest between two are in docs/detection.md.
    dsp::Hertz emitter_gap_hz = 400;

    // A group is probed as one emitter only when its lines between them
    // cover at least this share of its extent: one filled band the detector
    // cut into pieces, not lines that happen to sit near each other.
    // Otherwise its lines are probed one at a time, as before.
    //
    // WHY. A talker's pieces touch or nearly touch: the holes between them are
    // the 300 Hz under the voice channel and the stretches the averaged
    // spectrum left under the growth level. Carriers a few hundred hertz apart
    // are lines with floor between them, and one probe over the pair reads
    // them as two tones. THIS FILE'S CHOICE, not a measured bar: in the voice
    // survey an AM talker's five lines at 30 dB covered 0.75 of their extent,
    // and nothing yet has measured a cluster of independent carriers. The HF
    // corpus is where that measurement belongs; docs/detection.md, "Voice".
    double emitter_min_fill = 0.6;

    // How long between two listening looks at one talker while the watch is
    // on, and how long once the answer has settled: confirmed, or still not
    // after kListenPatience looks. Short enough that two looks fit in one
    // over; the longer one keeps a music station from holding a receiver of
    // the pool while anything else is waiting.
    //
    // A LOOK THAT HEARS SPEECH BRINGS THE SHORT WAIT BACK until the answer is
    // confirmed or a look hears none. Without it somebody who starts talking
    // on a frequency that has carried music or a bare carrier for ten minutes
    // waits three minutes to be confirmed, one look in thirty seconds against
    // a tally full of misses; with it, about one.
    double listen_seconds = 4.0;
    double listen_settled_seconds = 30.0;
};

// Looks at a talker that has not been confirmed before the watch slows down.
inline constexpr std::uint32_t kListenPatience = 6;

// The same for the looks that ask signal ID again.
inline constexpr std::uint32_t kConfirmPatience = 8;

// A stretch of spectrum a client has on screen, absolute hertz, low to high.
struct ViewedSpan {
    dsp::Hertz low = 0;
    dsp::Hertz high = 0;
};

// One unit the schedule may hand a probe: a line on its own or an emitter,
// for a classification look or a long identification dwell. See
// TierTwo::merge_schedule.
struct ScheduleEntry {
    // The track id the probe is tagged with: the line's, or the emitter's
    // anchor.
    std::uint64_t tag = 0;
    bool identify = false;

    // 0 never probed, 1 a first identification dwell, 2 a re-look or a dwell
    // retry. A first dwell ranks behind the never-probed: see step().
    int tier = 0;
    bool refine = false;

    // A look the speech watch wants: a listening one, engine::ProbeRequest::
    // listen, or a second opinion on a voice mode not yet confirmed. Which is
    // decided when it is submitted. Always refine as well, so it ranks behind
    // everything that still wants a name.
    bool listen = false;
    bool viewed = false;
    double snr_db = 0.0;

    // Birth, or the last look for a re-look: the age tie-break.
    dsp::SampleIndex key = 0;

    // When the unit became eligible, which is what TierTwoConfig::starve_seconds
    // counts from.
    dsp::SampleIndex waiting_since = 0;
};

// One emitter tier two is following: a LineGrouper group, by its id, its
// strongest line, its extent and its lines. For a caller that publishes one
// detection per emitter rather than one per line.
struct TierTwoEmitter {
    std::uint64_t group = 0;
    std::uint64_t anchor = 0;
    dsp::Hertz low_edge = 0;
    dsp::Hertz high_edge = 0;
    std::vector<std::uint64_t> tracks;

    // Whether an emitter-wide probe has answered for it yet, and the answer
    // every line carries when one has.
    bool answered = false;
    ProbeFinding finding;
};

// ONE DETECTION PER EMITTER, for a caller publishing tracks to a display.
//
// Every emitter with at least two of its lines in `tracks` becomes one Track
// and its lines are dropped; every other track passes through unchanged. The
// result is ascending in centre, as Detector::tracks() is.
//
// What the one Track carries, field by field, and why:
//
// - id: the lowest id among its lines, the line born first. Not the anchor's,
//   because LineGroup::anchor can move between decisions on measurement noise
//   and a display keys its row, its selection and its waterfall history on the
//   id. The line born first changes only when that line goes.
// - center and bandwidth: the emitter's extent, low_edge to high_edge. That is
//   the band a click should tune and the bracket should draw.
// - snr_2500_db, margin_confidence, shape, channel and everything the label
//   reads (classification, protocol, last_probe, probes): the anchor's, the
//   strongest line. Tier two records the emitter's answer on every line, so the
//   anchor's label is the emitter's. The SNR and the margin are the strongest
//   line's own measurement and are not recomputed over the extent: the
//   detector measured each line against its own band, and summing lines
//   measured over different widths would be arithmetic with no measurement
//   behind it.
// - state, confidence, first_seen, last_seen, last_detected: across the lines.
//   Live when any line is Live, the highest confidence, the earliest birth and
//   the latest sightings. These say how long the emitter has been there, and
//   a talker's sideband stretches come and go with the syllables while the
//   emitter does not.
//
// A Merged track whose merged_into names a line that was folded is pointed at
// the emitter's id instead, so no row on the wire names an id that is not on
// it.
[[nodiscard]] std::vector<Track> fold_emitters(std::span<const Track> tracks,
                                               std::span<const TierTwoEmitter> emitters);

struct TierTwoStats {
    std::uint64_t submitted = 0;
    std::uint64_t refused = 0;

    // Of submitted, the identification schedule's long dwells, and the
    // probes of a whole emitter.
    std::uint64_t identify_submitted = 0;
    std::uint64_t emitter_submitted = 0;

    // Of identify_submitted, the dwells after a track's or an emitter's first,
    // each one asked because the dwell before it came back with no protocol.
    // See kIdentifyDwells.
    std::uint64_t identify_retried = 0;

    // Of submitted, the listening looks, and how many of those heard speech.
    std::uint64_t listens = 0;
    std::uint64_t listens_heard = 0;

    // Of submitted, the watch's second opinions.
    std::uint64_t confirms = 0;

    // An emitter's answer recorded on one of its lines other than the one the
    // probe was tagged with, either when it came back or when the line joined
    // later.
    std::uint64_t inherited = 0;

    // Outcomes taken off the pool, by what became of them. recorded is
    // characterised and handed to the detector; orphaned is characterised for
    // a track that had gone by the time it came back. The other four are the
    // pool's own statuses and are never recorded against a track.
    std::uint64_t recorded = 0;
    std::uint64_t orphaned = 0;

    // Outcomes for a probe this TierTwo never submitted, which is a probe a
    // TierTwo before it submitted: dropped unread. See TierTwo::take.
    std::uint64_t stale = 0;
    std::uint64_t too_wide = 0;
    std::uint64_t unplaced = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t failed = 0;

    // Recorded answers the detector accepted as a family, and the ones it
    // kept without letting them change anything.
    std::uint64_t accepted = 0;
    std::uint64_t refused_by_characterise = 0;

    // Recorded answers by the family they named, indexed by Classification,
    // and the part of each the detector accepted. Unknown is in the first
    // and never in the second.
    std::array<std::uint64_t, kClassificationCount> named{};
    std::array<std::uint64_t, kClassificationCount> accepted_as{};

    // Recorded answers that verified a protocol, indexed by identify::Protocol.
    // None is never counted.
    std::array<std::uint64_t, identify::kProtocolCount> protocols{};

    // Seconds from a track's first sighting to the decision its first
    // accepted family was recorded at, over the tracks that got one.
    std::uint64_t first_classifications = 0;
    double first_classification_seconds_total = 0.0;
    double first_classification_seconds_min = 0.0;
    double first_classification_seconds_max = 0.0;
};

class TierTwo {
public:
    [[nodiscard]] static Expected<TierTwo> create(const TierTwoConfig& config);

    // Takes every finished probe into the detector, then submits probes for
    // the tracks the schedule picks, up to what the pool has free.
    //
    // Call after a decision: the answers land on the tracks that decision
    // published, and the schedule reads them.
    [[nodiscard]] Status step(Detector& detector, engine::Engine& engine);

    // THE LISTENING WATCH, off by default. While on, every live track or
    // emitter whose label is confirmed AM, NFM, USB or LSB is given listening
    // looks, and what they hear goes to Detector::record_speech. One that reads as
    // one of those and is not confirmed is characterised again until it is,
    // because the ordinary schedule stops at a talker's first answer, and
    // those answers go to Detector::record_confirmation. Up to
    // half the pool is theirs, or a band busy enough to keep the pool on
    // unnamed tracks would never be listened to at all; the rest rank with the label's own refinement looks, behind every track that
    // is still unnamed. Off, the schedule is what it was before there was a
    // watch.
    void set_speech_watch(bool on) { speech_watch_ = on; }
    [[nodiscard]] bool speech_watch() const { return speech_watch_; }

    // Whether a track is due a listening look at `now`. Pure, for a test.
    [[nodiscard]] static bool due_listen(const Track& track, dsp::SampleIndex now,
                                         const TierTwoConfig& config);

    // Whether it is due a second opinion. Likewise.
    [[nodiscard]] static bool due_confirm(const Track& track, dsp::SampleIndex now,
                                          const TierTwoConfig& config);

    // The schedule on its own, for a test to referee. Track ids to probe, in
    // the order they would be submitted, at most `free` of them.
    //
    // attempts maps a track id to the decision it was last submitted at. A
    // track in it and in in_flight is not eligible; one in it and not in
    // flight is eligible again reprobe_seconds after that decision, unless it
    // has a family.
    //
    // The order is the one the header states. `viewed` is the spans clients
    // are looking at, absolute hertz; a track whose band overlaps one is
    // viewed.
    [[nodiscard]] static std::vector<std::uint64_t> pick(
        std::span<const Track> tracks,
        const std::unordered_map<std::uint64_t, dsp::SampleIndex>& attempts,
        std::span<const std::uint64_t> in_flight, std::size_t free, dsp::SampleIndex now,
        dsp::SampleRate source_rate, double reprobe_seconds, double starve_seconds = 15.0,
        std::span<const ViewedSpan> viewed = {});

    // THE ONE LIST step() submits from: the classification looks and the
    // identification dwells ranked together by the header's order, at most
    // `free` of them, first first. A dwell replaces the same tag's
    // classification look and inherits its wait, so a unit already starved
    // stays starved; every dwell returned has identify set.
    [[nodiscard]] static std::vector<ScheduleEntry> merge_schedule(
        std::vector<ScheduleEntry> classification, std::span<const ScheduleEntry> dwells,
        std::size_t free, dsp::SampleIndex now, dsp::SampleIndex starve_samples);

    // The spans clients are looking at, absolute hertz, replacing the last
    // set. Empty, the default, ranks on strength and novelty alone.
    //
    // NOTHING FEEDS THIS YET. No RPC carries a client's view: subscribeSpectrum
    // sends the whole span and a display zooms on its own side. It is here so
    // that a call carrying one needs only to pass it through.
    void set_viewed(std::span<const ViewedSpan> spans) { viewed_.assign(spans.begin(), spans.end()); }

    // THE IDENTIFICATION SCHEDULE, which runs on what the one above leaves.
    // A narrow track, no wider than engine::kProbeIdentifyNarrowHz, that has
    // had its first probe and has no protocol yet gets a probe of
    // engine::kProbeIdentifyDwellSeconds, because the narrow modes frame too
    // slowly for two seconds; core/engine/probe.h has the measurement. After
    // every track not yet probed at all, so a pool on a busy band spends
    // itself on coverage first.
    //
    // Up to kIdentifyDwells of them, each while the one before came back with
    // no protocol: every track's first dwell goes before any track's second,
    // and oldest first within each. A track that verified has a protocol and
    // is never eligible again. `dwells` counts the long dwells each track has
    // been given and `already` holds the ids the classification schedule just
    // picked.
    //
    // WHAT THIS USED TO SAY: "gets one probe of
    // engine::kProbeIdentifyDwellSeconds, once, oldest first", until a dwell
    // that came back unverified was found to settle RTTY at 2FSK for good;
    // GitHub issue #2, and kIdentifyDwells says why more than one.
    [[nodiscard]] static std::vector<std::uint64_t> pick_identify(
        std::span<const Track> tracks,
        const std::unordered_map<std::uint64_t, std::uint32_t>& dwells,
        std::span<const std::uint64_t> in_flight, std::span<const std::uint64_t> already,
        std::size_t free);

    [[nodiscard]] const TierTwoStats& stats() const { return stats_; }

    // Tracks submitted and not yet answered. Never more than the pool holds.
    [[nodiscard]] std::size_t in_flight() const { return in_flight_.size(); }
    [[nodiscard]] bool probing(std::uint64_t track_id) const {
        return std::find(in_flight_.begin(), in_flight_.end(), track_id) != in_flight_.end();
    }

    // How the most recent probe of a track ended, or nothing when none has.
    // Only Characterised reaches the track itself, through record_probe; the
    // other statuses are the pool's and live here, so a display can say "too
    // wide" instead of implying nobody tried.
    [[nodiscard]] std::optional<engine::ProbeStatus> last_status(std::uint64_t track_id) const;

    // The emitters at the last step, ascending in frequency, and the grouper
    // that found them. Empty, and null, with emitter_gap_hz at zero.
    [[nodiscard]] std::vector<TierTwoEmitter> emitters() const;
    [[nodiscard]] const LineGrouper* grouper() const {
        return grouper_.has_value() ? &*grouper_ : nullptr;
    }

private:
    TierTwo() = default;

    void take(Detector& detector, engine::Engine& engine);

    // Gives each group's lines its emitter's answer. See the header.
    void propagate(Detector& detector);

    // Whether a group is an emitter: TierTwoConfig::emitter_min_fill.
    [[nodiscard]] bool is_emitter(const LineGroup& group) const;

    TierTwoConfig config_{};
    TierTwoStats stats_{};

    std::vector<std::uint64_t> in_flight_;
    std::vector<ViewedSpan> viewed_;
    bool speech_watch_ = false;

    // The tags of in_flight_ that are the watch's looks, those of them that
    // are second opinions, and when each tag last had one submitted: a look
    // that never came back with an answer is not asked for again at once.
    std::vector<std::uint64_t> listening_;
    std::vector<std::uint64_t> confirming_;
    std::unordered_map<std::uint64_t, dsp::SampleIndex> watched_at_;
    std::unordered_map<std::uint64_t, dsp::SampleIndex> attempts_;
    std::unordered_map<std::uint64_t, engine::ProbeStatus> statuses_;
    std::unordered_map<std::uint64_t, std::uint32_t> identify_dwells_;

    // When each track's, and each emitter's, owed dwell became owed, so a
    // dwell starves on the same bound as every other unit. Cleared when the
    // dwell is submitted.
    std::unordered_map<std::uint64_t, dsp::SampleIndex> dwell_owed_since_;
    std::unordered_map<std::uint64_t, dsp::SampleIndex> group_dwell_owed_since_;
    std::vector<engine::ProbeOutcome> outcomes_;

    // The emitters. A probe of a group is tagged with its anchor's id and
    // remembers the group and the lines it had when it was submitted.
    std::optional<LineGrouper> grouper_;
    struct GroupProbe {
        std::uint64_t group = 0;
        std::vector<std::uint64_t> tracks;
    };
    std::unordered_map<std::uint64_t, GroupProbe> group_probes_;
    std::unordered_map<std::uint64_t, dsp::SampleIndex> group_attempts_;
    std::unordered_map<std::uint64_t, ProbeFinding> group_findings_;
    std::unordered_map<std::uint64_t, std::uint32_t> group_identify_dwells_;

    // The emitter answer each line carries, so one that leaves and rejoins,
    // or turns up in a group with a new id after a pause, keeps it.
    std::unordered_map<std::uint64_t, ProbeFinding> inherited_;
};

}  // namespace revenant::detect
