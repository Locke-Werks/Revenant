// The client half of the wire, implementing core/rpc/client.h.
//
// WHAT MAY BE INCLUDED HERE, WHICH IS A SHORT LIST ON PURPOSE
//
// capnp, kj, the generated schema, core/rpc/types.h and core/error.h. Nothing
// from core/engine, core/dsp or core/source, not even for a struct
// definition. This translation unit is compiled a second time inside the Qt
// project, against the dynamic CRT, where revenant_core is not linked at all.
// An engine include here builds fine in this tree and fails in that one, so
// the restriction has to be kept by hand. core/rpc/CMakeLists.txt records
// why the split exists.
//
// It is also why the readers below share no code with core/rpc/convert.cpp.
// That file converts between the schema and the engine; this one converts
// between the schema and core/rpc/types.h. The two cannot meet, and the
// duplication is the process boundary being paid for once rather than a
// missed refactor.
//
// THE THREAD MODEL
//
// One kj event loop thread per Client, started by ClientImpl::start and
// joined by the destructor. Every kj and capnp object this file creates lives
// in LoopState on that thread's stack and is destroyed there as the loop
// unwinds. None of them may be a member of ClientImpl: a member is destroyed
// on whichever thread deletes the Client, and a capability or a
// PromiseFulfiller touched from the wrong thread corrupts the promise system
// rather than racing on a field. server.h states the same rule for the other
// end of the connection.
//
// Caller threads reach the loop only through kj::Executor::executeSync, which
// runs a functor there and blocks until the promise it returns resolves. One
// mutex around that makes concurrent callers queue instead of interleaving,
// which is what client.h promises them.
//
// The spectrum callback runs on the loop thread inside the frame() call, and
// that call is not answered until the callback returns. That is what makes
// the engine's one-frame-in-flight rule press on a slow subscriber instead of
// filling a queue on its behalf.
//
// NOTHING THROWS OUT OF HERE
//
// kj is exception-based and this API is not. Every entry point that can reach
// kj catches kj::Exception and std::exception and turns them into an Error.
// The event loop thread swallows the same at its top level, because an
// exception escaping a std::thread is a terminate().

#include "core/rpc/client.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <future>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/async.h>
#include <kj/common.h>
#include <kj/exception.h>
#include <kj/memory.h>

#include "core/error.h"
#include "core/rpc/revenant.capnp.h"
#include "core/rpc/symbol_wire.h"
#include "core/rpc/types.h"

namespace revenant::rpc {
namespace {

// The cast in read_demod and write_demod, made a compile error to break.
// core/rpc/convert.h holds the same check between the schema and the engine;
// this is the other pair, and this file is the only one that sees both.
static_assert(static_cast<std::uint16_t>(schema::Demod::RAW) ==
              static_cast<std::uint16_t>(Demod::Raw));
static_assert(static_cast<std::uint16_t>(schema::Demod::AM) ==
              static_cast<std::uint16_t>(Demod::Am));
static_assert(static_cast<std::uint16_t>(schema::Demod::NFM) ==
              static_cast<std::uint16_t>(Demod::Nfm));
static_assert(static_cast<std::uint16_t>(schema::Demod::WFM) ==
              static_cast<std::uint16_t>(Demod::Wfm));
static_assert(static_cast<std::uint16_t>(schema::Demod::USB) ==
              static_cast<std::uint16_t>(Demod::Usb));
static_assert(static_cast<std::uint16_t>(schema::Demod::LSB) ==
              static_cast<std::uint16_t>(Demod::Lsb));
static_assert(static_cast<std::uint16_t>(schema::Demod::DSB) ==
              static_cast<std::uint16_t>(Demod::Dsb));
static_assert(static_cast<std::uint16_t>(schema::Demod::CW) ==
              static_cast<std::uint16_t>(Demod::Cw));
static_assert(static_cast<std::uint16_t>(schema::Demod::P25P1) ==
              static_cast<std::uint16_t>(Demod::P25p1));
static_assert(static_cast<std::uint16_t>(schema::Demod::DSTAR) ==
              static_cast<std::uint16_t>(Demod::Dstar));
static_assert(static_cast<std::uint16_t>(schema::Demod::TETRA) ==
              static_cast<std::uint16_t>(Demod::Tetra));
static_assert(static_cast<std::uint16_t>(schema::Demod::DMR) ==
              static_cast<std::uint16_t>(Demod::Dmr));
static_assert(static_cast<std::uint16_t>(schema::Demod::SAM) ==
              static_cast<std::uint16_t>(Demod::Sam));

// The same pair for the RDS region, used by the cast in set_rds_region.
//
// core/decode/rds_groups.h holds the third member of this chain, Region, and
// nothing asserts against it here: core/rpc/types.h may not include anything
// under core/decode any more than under core/engine. core/rpc/convert.h
// carries that assert, which is the file allowed to see both.
static_assert(static_cast<std::uint16_t>(schema::RdsRegion::RDS) ==
              static_cast<std::uint16_t>(RdsRegion::Rds));
static_assert(static_cast<std::uint16_t>(schema::RdsRegion::RBDS) ==
              static_cast<std::uint16_t>(RdsRegion::Rbds));

// And for the two decoder states. Read and never written back, so a
// renumbering would not retune anything, and it would still be silent: an
// acquiring decoder drawn as locked is a display showing text that nothing
// produced.
static_assert(static_cast<std::uint16_t>(schema::RdsLock::UNLOCKED) ==
              static_cast<std::uint16_t>(RdsLock::Unlocked));
static_assert(static_cast<std::uint16_t>(schema::RdsLock::ACQUIRING) ==
              static_cast<std::uint16_t>(RdsLock::Acquiring));
static_assert(static_cast<std::uint16_t>(schema::RdsLock::LOCKED) ==
              static_cast<std::uint16_t>(RdsLock::Locked));
static_assert(static_cast<std::uint16_t>(schema::RdsSync::HUNTING) ==
              static_cast<std::uint16_t>(RdsSync::Hunting));
static_assert(static_cast<std::uint16_t>(schema::RdsSync::PRE_SYNC) ==
              static_cast<std::uint16_t>(RdsSync::PreSync));
static_assert(static_cast<std::uint16_t>(schema::RdsSync::SYNCED) ==
              static_cast<std::uint16_t>(RdsSync::Synced));

// The same pair for the detector's track state, used by read_track_state.
static_assert(static_cast<std::uint16_t>(schema::TrackState::PENDING) ==
              static_cast<std::uint16_t>(TrackState::Pending));
static_assert(static_cast<std::uint16_t>(schema::TrackState::LIVE) ==
              static_cast<std::uint16_t>(TrackState::Live));
static_assert(static_cast<std::uint16_t>(schema::TrackState::HELD) ==
              static_cast<std::uint16_t>(TrackState::Held));
static_assert(static_cast<std::uint16_t>(schema::TrackState::MERGED) ==
              static_cast<std::uint16_t>(TrackState::Merged));
static_assert(static_cast<std::uint16_t>(schema::LabelKind::UNKNOWN) ==
              static_cast<std::uint16_t>(LabelKind::Unknown));
static_assert(static_cast<std::uint16_t>(schema::LabelKind::ANALOG_MODULATION) ==
              static_cast<std::uint16_t>(LabelKind::AnalogModulation));
static_assert(static_cast<std::uint16_t>(schema::LabelKind::DIGITAL_FAMILY) ==
              static_cast<std::uint16_t>(LabelKind::DigitalFamily));
static_assert(static_cast<std::uint16_t>(schema::LabelKind::PROTOCOL) ==
              static_cast<std::uint16_t>(LabelKind::Protocol));

// And for why a retune removed a receiver, which retune_source reads by
// ordinal.
static_assert(static_cast<std::uint16_t>(schema::RetuneCause::UNKNOWN) ==
              static_cast<std::uint16_t>(RetuneCause::Unknown));
static_assert(static_cast<std::uint16_t>(schema::RetuneCause::OUTSIDE_SPAN) ==
              static_cast<std::uint16_t>(RetuneCause::OutsideSpan));
static_assert(static_cast<std::uint16_t>(schema::RetuneCause::UNPLACEABLE) ==
              static_cast<std::uint16_t>(RetuneCause::Unplaceable));
static_assert(static_cast<std::uint16_t>(schema::RetuneCause::SHAPE_CHANGED) ==
              static_cast<std::uint16_t>(RetuneCause::ShapeChanged));

// And for the front end's verdict, used by read_source_stats.
static_assert(static_cast<std::uint16_t>(schema::FrontEndState::UNMEASURED) ==
              static_cast<std::uint16_t>(FrontEndState::Unmeasured));
static_assert(static_cast<std::uint16_t>(schema::FrontEndState::STEADY) ==
              static_cast<std::uint16_t>(FrontEndState::Steady));
static_assert(static_cast<std::uint16_t>(schema::FrontEndState::SPAN_SCALES) ==
              static_cast<std::uint16_t>(FrontEndState::SpanScales));
static_assert(static_cast<std::uint16_t>(schema::FrontEndState::FLOOR_FOLLOWS_SIGNAL) ==
              static_cast<std::uint16_t>(FrontEndState::FloorFollowsSignal));

// And for the two on SourceDescriptor, used by read_source_descriptor.
//
// PINNED RATHER THAN CAST IN THE READER, so a value added to one enumeration
// and not the other fails here instead of arriving as a number the far side
// reads as something else. convert.cpp writes both by name through a switch for
// the same reason and the reader casts, which these make safe.
static_assert(static_cast<std::uint16_t>(schema::SampleFormat::CU8) ==
              static_cast<std::uint16_t>(SampleFormat::Cu8));
static_assert(static_cast<std::uint16_t>(schema::SampleFormat::CS8) ==
              static_cast<std::uint16_t>(SampleFormat::Cs8));
static_assert(static_cast<std::uint16_t>(schema::SampleFormat::CS16) ==
              static_cast<std::uint16_t>(SampleFormat::Cs16));
static_assert(static_cast<std::uint16_t>(schema::SampleFormat::CF32) ==
              static_cast<std::uint16_t>(SampleFormat::Cf32));
static_assert(static_cast<std::uint16_t>(schema::SampleFormat::CS24) ==
              static_cast<std::uint16_t>(SampleFormat::Cs24));

static_assert(static_cast<std::uint16_t>(schema::FlowControl::PACED) ==
              static_cast<std::uint16_t>(FlowControl::Paced));
static_assert(static_cast<std::uint16_t>(schema::FlowControl::DEMAND) ==
              static_cast<std::uint16_t>(FlowControl::Demand));

// And for receiver ownership and receiver events, used by read_vrx_status and
// read_vrx_event.
static_assert(static_cast<std::uint16_t>(schema::VrxOwnerKind::ENGINE) ==
              static_cast<std::uint16_t>(VrxOwnerKind::Engine));
static_assert(static_cast<std::uint16_t>(schema::VrxOwnerKind::THIS_SESSION) ==
              static_cast<std::uint16_t>(VrxOwnerKind::ThisSession));
static_assert(static_cast<std::uint16_t>(schema::VrxOwnerKind::OTHER_SESSION) ==
              static_cast<std::uint16_t>(VrxOwnerKind::OtherSession));
static_assert(static_cast<std::uint16_t>(schema::VrxOwnerKind::PLUGIN) ==
              static_cast<std::uint16_t>(VrxOwnerKind::Plugin));
static_assert(static_cast<std::uint16_t>(schema::VrxEventKind::ADDED) ==
              static_cast<std::uint16_t>(VrxEventKind::Added));
static_assert(static_cast<std::uint16_t>(schema::VrxEventKind::CHANGED) ==
              static_cast<std::uint16_t>(VrxEventKind::Changed));
static_assert(static_cast<std::uint16_t>(schema::VrxEventKind::REMOVED) ==
              static_cast<std::uint16_t>(VrxEventKind::Removed));

// Sets a field for the length of a scope and puts it back on the way out,
// including out of an exception. Both uses are loop-thread-only fields whose
// stale value would be read by code running after the scope: a dangling
// LoopState pointer, and a re-entrancy flag.
template <typename T>
class ScopedSet {
public:
    ScopedSet(T& slot, T active, T restored) : slot_(slot), restored_(restored) {
        slot_ = active;
    }
    ~ScopedSet() { slot_ = restored_; }

    ScopedSet(const ScopedSet&) = delete;
    ScopedSet& operator=(const ScopedSet&) = delete;
    ScopedSet(ScopedSet&&) = delete;
    ScopedSet& operator=(ScopedSet&&) = delete;

private:
    T& slot_;
    T restored_;
};

template <typename T>
struct PromiseValue;

template <typename T>
struct PromiseValue<kj::Promise<T>> {
    using type = T;
};

// A kj exception, said in a sentence a person can act on.
//
// The Error carries no code. core/error.h reserves that field for the
// originating API's own number, and kj has a four-value Type rather than an
// errno, so putting the ordinal there would read in a log as though a driver
// had returned it.
//
// IT CARRIES A CATEGORY, AND THE TYPE IS THE WHOLE OF WHERE ONE COMES FROM.
// Three of the four kj types are a verdict a caller can act on and the fourth,
// FAILED, is rpc.capnp's own "this would fail again unchanged", which is
// Unclassified rather than a fifth meaning. core/rpc/server.cpp's
// to_exception_type is the other half of this mapping and error.h says what the
// round trip loses. A caller that knows more than the type does, because of
// WHERE it caught this, narrows the category afterwards; ClientImpl::run is the
// one place that does.
[[nodiscard]] Error translate(std::string_view what, const kj::Exception& failure) {
    const kj::StringPtr description = failure.getDescription();
    std::string detail(description.begin(), description.end());
    if (detail.empty()) {
        detail = "the Cap'n Proto layer gave no detail";
    }

    switch (failure.getType()) {
        case kj::Exception::Type::DISCONNECTED:
            return Error{std::format("{}: the connection to the engine is gone: {}", what, detail),
                         ErrorCategory::Disconnected};
        case kj::Exception::Type::OVERLOADED:
            return Error{std::format("{}: the engine is out of resources: {}", what, detail),
                         ErrorCategory::Overloaded};
        case kj::Exception::Type::UNIMPLEMENTED:
            return Error{
                std::format("{}: the engine does not implement this call, so it is older than "
                            "this client: {}",
                            what, detail),
                ErrorCategory::Unimplemented};
        case kj::Exception::Type::FAILED:
        default:
            return Error{std::format("{}: {}", what, detail)};
    }
}

[[nodiscard]] std::string read_text(capnp::Text::Reader in) {
    return std::string(in.begin(), in.end());
}

// Copied field for field, including a zero denominator. types.h::hertz()
// already decides what a zero denominator means, and a second policy here
// would make the same wire value mean two different things depending on which
// layer looked at it.
[[nodiscard]] Rational read_rational(schema::Rational::Reader in) {
    Rational out;
    out.numerator = in.getNumerator();
    out.denominator = in.getDenominator();
    return out;
}

// An ordinal with no enumerator is rejected rather than cast, for the reason
// core/rpc/convert.h gives in the other direction: a Cap'n Proto enum field
// may legally hold a value the reader's schema has never heard of, which is
// how a client reaches an engine built against a newer one. Mode is the
// parameter where being wrong is inaudible until a recording turns out to be
// unintelligible.
[[nodiscard]] Expected<Demod> read_demod(schema::Demod mode) {
    const auto ordinal = static_cast<std::uint16_t>(mode);
    if (ordinal > static_cast<std::uint16_t>(Demod::Sam)) {
        return fail(std::format(
            "demodulator ordinal {} is not one this client knows; the engine was built against "
            "a newer schema",
            ordinal));
    }
    return static_cast<Demod>(ordinal);
}

[[nodiscard]] schema::Demod write_demod(Demod mode) {
    return static_cast<schema::Demod>(static_cast<std::uint16_t>(mode));
}

[[nodiscard]] DeviceInfo read_device(schema::DeviceInfo::Reader in) {
    DeviceInfo out;
    out.index = in.getIndex();
    out.name = read_text(in.getName());
    out.vendor = read_text(in.getVendor());
    out.discrete = in.getDiscrete();
    out.api_version = in.getApiVersion();
    out.driver_version = in.getDriverVersion();
    return out;
}

[[nodiscard]] GridParams read_grid(schema::GridParams::Reader in) {
    GridParams out;
    out.channels = in.getChannels();
    out.taps_per_branch = in.getTapsPerBranch();
    out.decimation = in.getDecimation();
    return out;
}

[[nodiscard]] SpectrumGeometry read_geometry(schema::SpectrumGeometry::Reader in) {
    SpectrumGeometry out;
    out.transform = in.getTransform();
    out.bins_per_channel = in.getBinsPerChannel();
    out.channels = in.getChannels();
    out.bins = in.getBins();
    out.bin_width = read_rational(in.getBinWidth());
    out.bin_zero = read_rational(in.getBinZero());
    return out;
}

[[nodiscard]] EngineInfo read_engine_info(schema::EngineInfo::Reader in) {
    EngineInfo out;
    out.device = read_device(in.getDevice());
    out.grid = read_grid(in.getGrid());
    out.source_rate = in.getSourceRate();
    out.channel_rate = in.getChannelRate();
    out.channel_spacing = in.getChannelSpacing();
    out.spectrum = read_geometry(in.getSpectrum());
    out.source_center = in.getSourceCenter();
    out.ring_samples = in.getRingSamples();
    out.ring_seconds = in.getRingSeconds();

    // Not ring trivia, whatever the field names say. core/engine/engine.cpp
    // overloads the ring's clamp reason as the one field in EngineInfo that
    // can carry a sentence, so a clamped channel count or block size rides
    // out in it too. Dropping it here would hand a UI an engine that built
    // something other than what was asked for and no way to find out.
    out.ring_clamped = in.getRingClamped();
    out.ring_clamp_reason = read_text(in.getRingClampReason());

    // Read together and shown together. A factor of 0.5 is a source that
    // cannot keep up when the pace is zero and is exactly what was asked
    // for when the pace is 0.5, so a client that draws one without the
    // other raises an alarm on every deliberate half-speed replay.
    out.realtime_factor = in.getRealtimeFactor();
    out.source_paced_by = in.getSourcePacedBy();
    out.realtime_window_seconds = in.getRealtimeWindowSeconds();

    // The only other field here that moves while a connection stays up, and
    // the one a client has to read on every poll rather than at connect. See
    // EngineInfo::source_epoch: it says which stream the sample indices in
    // every frame and chunk belong to, and two streams' zeros are different
    // instants.
    out.source_epoch = in.getSourceEpoch();
    return out;
}

static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::OFF) ==
              static_cast<std::uint16_t>(DirectSamplingMode::Off));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::I_BRANCH) ==
              static_cast<std::uint16_t>(DirectSamplingMode::IBranch));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::Q_BRANCH) ==
              static_cast<std::uint16_t>(DirectSamplingMode::QBranch));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::AUTO) ==
              static_cast<std::uint16_t>(DirectSamplingMode::Auto));

[[nodiscard]] DirectSamplingMode read_direct_sampling(schema::DirectSamplingMode in) {
    const auto value = static_cast<std::uint16_t>(in);
    return value <= static_cast<std::uint16_t>(DirectSamplingMode::Auto)
               ? static_cast<DirectSamplingMode>(value)
               : DirectSamplingMode::Off;
}

[[nodiscard]] SourceDescriptor read_source_descriptor(schema::SourceDescriptor::Reader in) {
    SourceDescriptor out;
    out.uri = read_text(in.getUri());
    out.backend = read_text(in.getBackend());
    out.display_name = read_text(in.getDisplayName());
    out.unavailable = read_text(in.getUnavailable());

    for (const capnp::Text::Reader note : in.getNotes()) {
        out.notes.push_back(read_text(note));
    }

    out.tune_ranges.reserve(in.getTuneRanges().size());
    for (const schema::TuneRange::Reader range : in.getTuneRanges()) {
        TuneRange one;
        one.low_hz = range.getLowHz();
        one.high_hz = range.getHighHz();
        one.step_hz = range.getStepHz();
        out.tune_ranges.push_back(one);
    }

    out.sample_rates.reserve(in.getSampleRates().size());
    for (const std::uint32_t rate : in.getSampleRates()) {
        out.sample_rates.push_back(rate);
    }
    out.min_rate = in.getMinRate();
    out.max_rate = in.getMaxRate();

    // Clamped to Unknown rather than onto one of the four, and to Demand rather
    // than refused, on the precedent read_source_stats sets for FrontEndState: a
    // struct read has nowhere to put a refusal, and a descriptor read
    // specifically must not fail, because one dongle reporting an ordinal this
    // build does not know would otherwise hide the synthetic and file backends
    // that cannot fail and are what somebody reaches for when the radio is busy.
    //
    // The two clamps land in different places for different reasons.
    // SampleFormat has an Unknown of its own on this side, because the label is
    // printed and naming the wrong format is a lie a reader acts on. FlowControl
    // has only two values and lands on Demand, which is the conservative one:
    // sourcePacedBy is meaningful on a Demand source and meaningless on a Paced
    // one, so a client that guesses Demand shows a number that may mean nothing
    // and one that guessed Paced would hide a number that means everything.
    const auto format = static_cast<std::uint16_t>(in.getNativeFormat());
    out.native_format = format < static_cast<std::uint16_t>(SampleFormat::Unknown)
                            ? static_cast<SampleFormat>(format)
                            : SampleFormat::Unknown;
    out.bits_per_component = in.getBitsPerComponent();

    out.gain_stages.reserve(in.getGainStages().size());
    for (const schema::GainStage::Reader stage : in.getGainStages()) {
        GainStage one;
        one.name = read_text(stage.getName());
        one.min_db = stage.getMinDb();
        one.max_db = stage.getMaxDb();
        one.has_auto = stage.getHasAuto();
        if (stage.getInForceKnown()) {
            one.in_force_db = stage.getInForceDb();
        }
        one.in_force_auto = stage.getInForceAuto();
        one.steps_db.reserve(stage.getStepsDb().size());
        for (const double step : stage.getStepsDb()) {
            one.steps_db.push_back(step);
        }
        out.gain_stages.push_back(std::move(one));
    }

    const auto flow = static_cast<std::uint16_t>(in.getFlow());
    out.flow = flow <= static_cast<std::uint16_t>(FlowControl::Demand)
                   ? static_cast<FlowControl>(flow)
                   : FlowControl::Demand;

    out.seekable = in.getSeekable();
    out.length_samples = in.getLengthSamples();
    out.serial = read_text(in.getSerial());

    // An ordinal from a newer engine reads as Off, on the precedent the flow
    // control sets above: a descriptor read must not fail over one field.
    out.direct_sampling_available = in.getDirectSamplingAvailable();
    out.direct_sampling = read_direct_sampling(in.getDirectSampling());
    out.upconverter = in.getUpconverter();
    out.offset_tuning_available = in.getOffsetTuningAvailable();
    return out;
}

[[nodiscard]] Calibration read_calibration(schema::Calibration::Reader in) {
    Calibration out;
    out.open = in.getOpen();
    out.key = read_text(in.getKey());
    const auto settings = in.getSettings();
    out.settings.correction_ppb = settings.getCorrectionPpb();
    out.settings.dc_removal = settings.getDcRemoval();
    out.settings.iq_correction = settings.getIqCorrection();
    out.correction_applied = in.getCorrectionApplied();
    out.persisted = in.getPersisted();
    out.note = read_text(in.getNote());
    out.device_center_hz = in.getDeviceCenterHz();
    out.measured = in.getMeasured();
    out.blocks_measured = in.getBlocksMeasured();
    out.dc_dbfs = in.getDcDbfs();
    out.gain_error_db = in.getGainErrorDb();
    out.phase_error_deg = in.getPhaseErrorDeg();
    out.image_rejection_db = in.getImageRejectionDb();
    out.iq_plausible = in.getIqPlausible();
    return out;
}

[[nodiscard]] SourceStats read_source_stats(schema::SourceStats::Reader in) {
    SourceStats out;
    out.blocks_delivered = in.getBlocksDelivered();
    out.samples_delivered = in.getSamplesDelivered();
    out.overrun_events = in.getOverrunEvents();
    out.samples_lost = in.getSamplesLost();
    out.last_loss_index = in.getLastLossIndex();
    out.write_index = in.getWriteIndex();

    // An ordinal from a newer engine becomes Unmeasured rather than an
    // error. This whole call is a counter poll that a client makes several
    // times a second, and failing it over one field would take the overrun
    // count with it; Unmeasured already means "this cannot be said", which
    // is exactly true of a state the client has never heard of.
    const auto front_end = static_cast<std::uint16_t>(in.getFrontEnd());
    out.front_end = front_end <= static_cast<std::uint16_t>(FrontEndState::FloorFollowsSignal)
                        ? static_cast<FrontEndState>(front_end)
                        : FrontEndState::Unmeasured;
    out.front_end_slope = in.getFrontEndSlope();
    out.front_end_floor_lift_db = in.getFrontEndFloorLiftDb();

    // The graph's two, which the source has never heard of. See
    // engine::GraphConditions for why they ride on this message and not on a
    // call of their own.
    out.vrx_retune_refusals = in.getVrxRetuneRefusals();
    out.frame_stalls = in.getFrameStalls();
    out.impulse_excision = in.getImpulseExcision();
    out.excision_examined = in.getExcisionExamined();
    out.excised_samples = in.getExcisedSamples();
    out.excision_events = in.getExcisionEvents();
    out.excision_spared = in.getExcisionSpared();
    out.comb_cancel = in.getCombCancel();
    out.comb_lock = in.getCombLock();
    out.comb_lines = in.getCombLines();
    out.comb_suppression_db = in.getCombSuppressionDb();
    out.comb_spacing_hz = in.getCombSpacingHz();
    out.comb_offset_hz = in.getCombOffsetHz();
    out.comb_drift_hz_per_s = in.getCombDriftHzPerS();
    out.comb_lines_found = in.getCombLinesFound();
    out.capture_on = in.getCaptureOn();
    out.capture_segments_written = in.getCaptureSegmentsWritten();
    out.capture_bytes_written = in.getCaptureBytesWritten();
    out.capture_blocks_dropped = in.getCaptureBlocksDropped();
    out.capture_segments_deleted = in.getCaptureSegmentsDeleted();
    out.capture_retained_bytes = in.getCaptureRetainedBytes();
    out.capture_last_error = std::string(in.getCaptureLastError().cStr());
    out.direct_sampling = read_direct_sampling(in.getDirectSampling());
    return out;
}

[[nodiscard]] Expected<VrxParams> read_vrx_params(schema::VrxParams::Reader in) {
    auto mode = read_demod(in.getDemod());
    if (!mode) {
        return std::unexpected(mode.error());
    }

    VrxParams out;
    out.center = in.getCenter();
    out.bandwidth = in.getBandwidth();
    out.demod = *mode;
    out.audio_rate = in.getAudioRate();
    out.squelch_dbfs = in.getSquelchDbfs();
    out.agc_attack_ms = in.getAgcAttackMs();
    out.agc_decay_ms = in.getAgcDecayMs();
    out.agc_enabled = in.getAgcEnabled();
    out.cw_pitch = in.getCwPitch();
    out.passband_low = in.getPassbandLow();
    out.passband_high = in.getPassbandHigh();
    out.nb_enabled = in.getNoiseBlanker();
    out.nb_threshold_db = in.getNoiseBlankerThresholdDb();
    out.notch_enabled = in.getNotch();
    out.notch_hz = in.getNotchHz();
    out.notch_depth_db = in.getNotchDepthDb();
    out.notch_width_hz = in.getNotchWidthHz();
    out.auto_notch_enabled = in.getAutoNotch();
    out.nr_enabled = in.getNoiseReduction();
    out.nr_strength = in.getNoiseReductionStrength();

    // Entry 0 mirrors the single notch fields, which stay authoritative; an
    // older peer sends no list and leaves 1 to 3 off. More than four is a
    // malformed peer, and the extras are dropped rather than run.
    const auto notches = in.getNotches();
    for (unsigned i = 1; i < notches.size() && i < kMaxNotches; ++i) {
        out.notches[i] = NotchEntry{notches[i].getEnabled(), notches[i].getHz(),
                                    notches[i].getDepthDb(), notches[i].getWidthHz()};
    }
    out.notches = resolved_notches(out);
    out.display_split = in.getDisplaySplit();
    out.display_audio_spectrum = in.getDisplayAudioSpectrum();
    // Adaptive noise profile.
    out.profile_enabled = in.getNoiseProfile();
    out.profile_strength_db = in.getNoiseProfileStrengthDb();
    out.profile_auto_learn = in.getNoiseProfileControl().getAutoLearn();
    out.profile_learn_count = in.getNoiseProfileControl().getLearnCount();
    out.profile_reset_count = in.getNoiseProfileControl().getResetCount();
    out.display_symbols = in.getDisplaySymbols();  // #17
    out.timeshift_replay = in.getTimeShiftReplay();  // Time-shift
    return out;
}

void write_vrx_params(schema::VrxParams::Builder out, const VrxParams& in) {
    out.setCenter(in.center);
    out.setBandwidth(in.bandwidth);
    out.setDemod(write_demod(in.demod));
    out.setAudioRate(in.audio_rate);
    out.setSquelchDbfs(in.squelch_dbfs);
    out.setAgcAttackMs(in.agc_attack_ms);
    out.setAgcDecayMs(in.agc_decay_ms);
    out.setAgcEnabled(in.agc_enabled);
    out.setCwPitch(in.cw_pitch);
    out.setPassbandLow(in.passband_low);
    out.setPassbandHigh(in.passband_high);
    out.setNoiseBlanker(in.nb_enabled);
    out.setNoiseBlankerThresholdDb(in.nb_threshold_db);
    out.setNotch(in.notch_enabled);
    out.setNotchHz(in.notch_hz);
    out.setNotchDepthDb(in.notch_depth_db);
    out.setNotchWidthHz(in.notch_width_hz);
    out.setAutoNotch(in.auto_notch_enabled);
    out.setNoiseReduction(in.nr_enabled);
    out.setNoiseReductionStrength(in.nr_strength);

    const auto resolved = resolved_notches(in);
    auto notches = out.initNotches(static_cast<unsigned>(resolved.size()));
    for (unsigned i = 0; i < notches.size(); ++i) {
        notches[i].setEnabled(resolved[i].enabled);
        notches[i].setHz(resolved[i].hz);
        notches[i].setDepthDb(resolved[i].depth_db);
        notches[i].setWidthHz(resolved[i].width_hz);
    }
    out.setDisplaySplit(in.display_split);
    out.setDisplayAudioSpectrum(in.display_audio_spectrum);
    // Adaptive noise profile.
    out.setNoiseProfile(in.profile_enabled);
    out.setNoiseProfileStrengthDb(in.profile_strength_db);
    auto profile = out.initNoiseProfileControl();
    profile.setAutoLearn(in.profile_auto_learn);
    profile.setLearnCount(in.profile_learn_count);
    profile.setResetCount(in.profile_reset_count);
    out.setDisplaySymbols(in.display_symbols);  // #17
    out.setTimeShiftReplay(in.timeshift_replay);  // Time-shift
}

[[nodiscard]] VrxPlacement read_vrx_placement(schema::VrxPlacement::Reader in) {
    VrxPlacement out;
    out.channel = in.getChannel();
    out.channel_centre = read_rational(in.getChannelCentre());
    out.residual = read_rational(in.getResidual());
    out.channel_rate = in.getChannelRate();
    out.bandwidth_clamped = in.getBandwidthClamped();
    out.granted_low = in.getGrantedLow();
    out.granted_high = in.getGrantedHigh();

    // Empty unless something was clamped. The numbers above say that
    // something was; this says what it means and what to do about it, which
    // is the part no client worked out for itself.
    out.clamp_reason = read_text(in.getClampReason());
    return out;
}

// An ordinal this client cannot name reads as Engine, the zero, which is the
// one owner a client offers no action on: a newer engine's new kind of owner
// is shown as somebody else's rather than as this session's.
[[nodiscard]] VrxOwnerKind read_vrx_owner_kind(schema::VrxOwnerKind in) {
    switch (in) {
        case schema::VrxOwnerKind::THIS_SESSION: return VrxOwnerKind::ThisSession;
        case schema::VrxOwnerKind::OTHER_SESSION: return VrxOwnerKind::OtherSession;
        case schema::VrxOwnerKind::PLUGIN: return VrxOwnerKind::Plugin;
        default: return VrxOwnerKind::Engine;
    }
}

[[nodiscard]] Expected<VrxStatus> read_vrx_status(schema::VrxStatus::Reader in) {
    auto params = read_vrx_params(in.getParams());
    if (!params) {
        return std::unexpected(params.error());
    }

    VrxStatus out;
    out.id = in.getId();
    out.params = std::move(*params);
    out.placement = read_vrx_placement(in.getPlacement());
    out.demod_rate = in.getDemodRate();
    out.resolved_audio_rate = in.getResolvedAudioRate();
    out.level_dbfs = in.getLevelDbfs();
    out.squelch_open = in.getSquelchOpen();
    out.audio_samples = in.getAudioSamples();
    out.audio_dropped = in.getAudioDropped();

    // Zero from an engine built before these fields existed, which is the
    // same answer as a receiver that has never skipped. There is nothing to
    // tell the two apart and nothing a client would do differently, so no
    // optional and no sentinel.
    out.reanchors = in.getReanchors();
    out.reanchor_frames_skipped = in.getReanchorFramesSkipped();

    out.creator_session = in.getCreatorSession();
    out.kept = in.getKept();
    out.owned_by_caller = in.getOwnedByCaller();

    // Auto and false from an engine built before transcription existed, which
    // is what an engine that cannot transcribe would say anyway.
    switch (in.getTranscribe()) {
        case schema::TranscribeChoice::ON: out.transcribe = TranscribeChoice::On; break;
        case schema::TranscribeChoice::OFF: out.transcribe = TranscribeChoice::Off; break;
        default: out.transcribe = TranscribeChoice::Auto; break;
    }
    out.transcribing = in.getTranscribing();

    out.owner_kind = read_vrx_owner_kind(in.getOwnerKind());
    out.owner_name = read_text(in.getOwnerName());
    return out;
}

// A receiver event, or nothing for a kind this client cannot name, which a
// newer engine could send: guessing would turn it into an added or a removed
// that never happened.
//
// A status that does not read, which can only be an engine sending a
// demodulator this client cannot name, leaves status empty rather than
// refusing the event: a removed or an added with no status still tells the
// client a receiver exists or went, and losing that is the ghost the schema's
// subscribeVrxEvents is written to prevent.
[[nodiscard]] std::optional<VrxEvent> read_vrx_event(schema::VrxEvent::Reader in) {
    VrxEvent out;
    switch (in.getKind()) {
        case schema::VrxEventKind::ADDED: out.kind = VrxEventKind::Added; break;
        case schema::VrxEventKind::CHANGED: out.kind = VrxEventKind::Changed; break;
        case schema::VrxEventKind::REMOVED: out.kind = VrxEventKind::Removed; break;
        default: return std::nullopt;
    }
    out.vrx = in.getVrx();
    out.owner = read_vrx_owner_kind(in.getOwner());
    out.owner_name = read_text(in.getOwnerName());
    if (in.hasStatus()) {
        if (auto status = read_vrx_status(in.getStatus())) {
            out.status = *std::move(status);
        }
    }
    out.reason = read_text(in.getReason());
    return out;
}

// An ordinal with no enumerator is rejected rather than cast, the same as
// read_demod above. The consequence is quieter here and still wrong: an
// unknown state would land on whichever of live, held and merged happens to
// sit at that ordinal, and a display that drew a held track as live would
// stop decaying anything without ever looking broken.
[[nodiscard]] Expected<TrackState> read_track_state(schema::TrackState state) {
    const auto ordinal = static_cast<std::uint16_t>(state);
    if (ordinal > static_cast<std::uint16_t>(TrackState::Merged)) {
        return fail(std::format(
            "track state ordinal {} is not one this client knows; the engine was built against "
            "a newer schema",
            ordinal));
    }
    return static_cast<TrackState>(ordinal);
}

[[nodiscard]] Expected<Detection> read_detection(schema::Detection::Reader in) {
    auto state = read_track_state(in.getState());
    if (!state) {
        return std::unexpected(state.error());
    }

    Detection out;
    out.id = in.getId();
    out.center_hz = in.getCenterHz();
    out.bandwidth_hz = in.getBandwidthHz();
    out.snr_2500_db = in.getSnr2500Db();
    out.confidence = in.getConfidence();
    out.margin_confidence = in.getMarginConfidence();
    out.speech_confidence = in.getSpeechConfidence();
    out.speech_looks = in.getSpeechLooks();
    out.state = *state;
    out.first_seen = in.getFirstSeen();
    out.last_seen = in.getLastSeen();
    out.last_detected = in.getLastDetected();
    out.channel = in.getChannel();
    out.channel_valid = in.getChannelValid();
    out.merged_into = in.getMergedInto();
    out.concentration = in.getConcentration();
    out.shape_measured = in.getShapeMeasured();

    // An unknown kind reads as Unknown rather than failing the list: a label
    // is advice about one row, and a newer server's kind should cost that row
    // its label, not the client its whole track list.
    const auto label = in.getLabel();
    const auto kind = static_cast<std::uint16_t>(label.getKind());
    out.label.kind = kind <= static_cast<std::uint16_t>(LabelKind::Protocol)
                         ? static_cast<LabelKind>(kind)
                         : LabelKind::Unknown;
    out.label.name = out.label.kind == LabelKind::Unknown ? std::string()
                                                          : std::string(label.getName().cStr());
    out.label.confidence = label.getConfidence();
    out.label.may_drive = out.label.kind != LabelKind::Unknown && label.getMayDrive();
    out.label.symbol_rate_hz = label.getSymbolRateHz();
    out.label.probes = label.getProbes();
    if (out.label.kind != LabelKind::Unknown) {
        for (const auto step : label.getPath()) {
            out.label.path.push_back(LabelStep{.name = std::string(step.getName().cStr()),
                                               .confidence = step.getConfidence(),
                                               .confirmed = step.getConfirmed()});
        }
        // Never more confirmed levels than the path holds, whatever a server
        // says: a display indexes the path by it.
        out.label.confirmed_depth = std::min<std::uint32_t>(
            label.getConfirmedDepth(), static_cast<std::uint32_t>(out.label.path.size()));
        out.label.hd_hybrid = label.getHdHybrid();
        if (out.label.hd_hybrid) {
            out.label.hd_lower_dbc = label.getHdSidebandLowerDbc();
            out.label.hd_upper_dbc = label.getHdSidebandUpperDbc();
        }
    }
    return out;
}

[[nodiscard]] Expected<DetectionList> read_detection_list(schema::DetectionList::Reader in) {
    auto rows = in.getDetections();

    DetectionList out;
    out.detections.reserve(rows.size());
    for (auto row : rows) {
        auto detection = read_detection(row);
        if (!detection) {
            return std::unexpected(detection.error());
        }
        out.detections.push_back(std::move(*detection));
    }
    out.decisions = in.getDecisions();
    out.last_decision = in.getLastDecision();
    out.total = in.getTotal();
    out.detection_threshold_db = in.getDetectionThresholdDb();
    out.detector_hold_seconds = in.getDetectorHoldSeconds();
    out.noise_floor_dbfs = in.getNoiseFloorDbfs();
    return out;
}

// ---------------------------------------------------------------------------
// RDS
// ---------------------------------------------------------------------------

// The four text fields of an RdsStation are Data and are copied byte for
// byte, because they are EN 50067 Annex E code points rather than UTF-8. See
// the note on rpc::RdsStation::ps: transcoding belongs where a font is being
// chosen.
[[nodiscard]] std::vector<std::uint8_t> read_bytes(capnp::Data::Reader in) {
    return std::vector<std::uint8_t>(in.begin(), in.end());
}

[[nodiscard]] std::vector<std::int64_t> read_frequencies(
    capnp::List<std::int64_t>::Reader in) {
    std::vector<std::int64_t> out;
    out.reserve(in.size());
    for (const std::int64_t hz : in) {
        out.push_back(hz);
    }
    return out;
}

// Rejected rather than cast, on the same terms read_track_state is. A Cap'n
// Proto enum field can legally hold an ordinal this build has never heard
// of, which is how a newer engine reaches an older client, and a blind cast
// turns "a state added later" into whichever of these three sits at that
// number.
[[nodiscard]] Expected<RdsLock> read_rds_lock(schema::RdsLock in) {
    const auto ordinal = static_cast<std::uint16_t>(in);
    if (ordinal > static_cast<std::uint16_t>(RdsLock::Locked)) {
        return fail(std::format(
            "RDS lock ordinal {} is not one this client knows; the engine was built against a "
            "newer schema",
            ordinal));
    }
    return static_cast<RdsLock>(ordinal);
}

[[nodiscard]] Expected<RdsSync> read_rds_sync(schema::RdsSync in) {
    const auto ordinal = static_cast<std::uint16_t>(in);
    if (ordinal > static_cast<std::uint16_t>(RdsSync::Synced)) {
        return fail(std::format(
            "RDS sync ordinal {} is not one this client knows; the engine was built against a "
            "newer schema",
            ordinal));
    }
    return static_cast<RdsSync>(ordinal);
}

[[nodiscard]] Expected<RdsRegion> read_rds_region(schema::RdsRegion in) {
    const auto ordinal = static_cast<std::uint16_t>(in);
    if (ordinal > static_cast<std::uint16_t>(RdsRegion::Rbds)) {
        return fail(std::format(
            "RDS region ordinal {} is not one this client knows; the engine was built against "
            "a newer schema",
            ordinal));
    }
    return static_cast<RdsRegion>(ordinal);
}

[[nodiscard]] Expected<RdsHealth> read_rds_health(schema::RdsHealth::Reader in) {
    auto lock = read_rds_lock(in.getLock());
    if (!lock) {
        return std::unexpected(lock.error());
    }
    auto sync = read_rds_sync(in.getSync());
    if (!sync) {
        return std::unexpected(sync.error());
    }

    RdsHealth out;
    out.lock = *lock;
    out.sync = *sync;
    out.quality = in.getQuality();
    out.biphase_consistency = in.getBiphaseConsistency();
    out.carrier_coherence = in.getCarrierCoherence();
    out.carrier_offset_hz = in.getCarrierOffsetHz();
    out.bit_rate_hz = in.getBitRateHz();
    out.pilot_locked = in.getPilotLocked();
    out.pilot_level = in.getPilotLevel();
    out.samples_consumed = in.getSamplesConsumed();
    out.bits_emitted = in.getBitsEmitted();
    out.reacquisitions = in.getReacquisitions();
    out.bits_fed = in.getBitsFed();
    out.groups_decoded = in.getGroupsDecoded();
    out.blocks_good = in.getBlocksGood();
    out.blocks_corrected = in.getBlocksCorrected();
    out.blocks_dropped = in.getBlocksDropped();
    out.sync_acquisitions = in.getSyncAcquisitions();
    out.sync_losses = in.getSyncLosses();
    return out;
}

[[nodiscard]] RdsClockTime read_rds_clock(schema::RdsClockTime::Reader in) {
    RdsClockTime out;
    out.mjd = in.getMjd();
    out.year = in.getYear();
    out.month = in.getMonth();
    out.day = in.getDay();
    out.hour = in.getHour();
    out.minute = in.getMinute();
    out.offset_half_hours = in.getOffsetHalfHours();
    out.valid = in.getValid();
    return out;
}

[[nodiscard]] Expected<RdsStation> read_rds_station(schema::RdsStation::Reader in) {
    auto region = read_rds_region(in.getRegion());
    if (!region) {
        return std::unexpected(region.error());
    }
    auto health = read_rds_health(in.getHealth());
    if (!health) {
        return std::unexpected(health.error());
    }

    RdsStation out;
    out.vrx = in.getVrx();
    out.region = *region;

    out.pi = in.getPi();
    out.pi_valid = in.getPiValid();
    out.call_sign = in.getCallSign();

    out.pty = in.getPty();
    out.pty_valid = in.getPtyValid();
    out.pty_short_name = in.getPtyShortName();
    out.pty_long_name = in.getPtyLongName();

    out.tp = in.getTp();
    out.tp_valid = in.getTpValid();
    out.ta = in.getTa();
    out.ta_valid = in.getTaValid();
    out.ta_changed_at = in.getTaChangedAt();

    out.music = in.getMusic();
    out.music_valid = in.getMusicValid();

    out.di_stereo = in.getDiStereo();
    out.di_artificial_head = in.getDiArtificialHead();
    out.di_compressed = in.getDiCompressed();
    out.di_dynamic_pty = in.getDiDynamicPty();
    out.di_received = in.getDiReceived();

    out.ps = read_bytes(in.getPs());
    out.ps_received = in.getPsReceived();
    out.rt = read_bytes(in.getRt());
    out.rt_received = in.getRtReceived();
    out.rt_length = in.getRtLength();
    out.rt_ab = in.getRtAb();
    out.rt_ab_valid = in.getRtAbValid();
    out.rt_version_b = in.getRtVersionB();

    out.ptyn = read_bytes(in.getPtyn());
    out.ptyn_received = in.getPtynReceived();
    out.ptyn_ab = in.getPtynAb();
    out.ptyn_ab_valid = in.getPtynAbValid();

    out.clock = read_rds_clock(in.getClock());

    out.pin_day = in.getPinDay();
    out.pin_hour = in.getPinHour();
    out.pin_minute = in.getPinMinute();
    out.pin_valid = in.getPinValid();

    out.ecc = in.getEcc();
    out.ecc_valid = in.getEccValid();
    out.ecc_contradicts_region = in.getEccContradictsRegion();

    out.language = in.getLanguage();
    out.language_valid = in.getLanguageValid();

    out.linkage_actuator = in.getLinkageActuator();
    out.linkage_actuator_valid = in.getLinkageActuatorValid();

    out.af = read_frequencies(in.getAf());
    out.af_announced = in.getAfAnnounced();
    out.af_repeats = in.getAfRepeats();

    auto odas = in.getOda();
    out.oda.reserve(odas.size());
    for (auto row : odas) {
        RdsOda entry;
        entry.group_type = row.getGroupType();
        entry.version_b = row.getVersionB();
        entry.message = row.getMessage();
        entry.aid = row.getAid();
        out.oda.push_back(entry);
    }

    auto networks = in.getEon();
    out.eon.reserve(networks.size());
    for (auto row : networks) {
        RdsEonEntry entry;
        entry.pi = row.getPi();
        entry.ps = read_bytes(row.getPs());
        entry.ps_received = row.getPsReceived();
        entry.tp = row.getTp();
        entry.ta = row.getTa();
        entry.ta_valid = row.getTaValid();
        entry.pty = row.getPty();
        entry.pty_valid = row.getPtyValid();
        entry.linkage = row.getLinkage();
        entry.linkage_valid = row.getLinkageValid();
        entry.af = read_frequencies(row.getAf());
        out.eon.push_back(std::move(entry));
    }

    out.health = *health;
    out.composite_rate = in.getCompositeRate();
    out.last_group_sample = in.getLastGroupSample();
    out.fault = read_text(in.getFault());
    out.discarding = in.getDiscarding();
    out.discarded_chunks = in.getDiscardedChunks();

    out.ptyn_corrected = in.getPtynCorrected();

    auto tmc = in.getTmc();
    out.tmc.announced = tmc.getAnnounced();
    out.tmc.aid = tmc.getAid();
    out.tmc.group_type = tmc.getGroupType();
    out.tmc.version_b = tmc.getVersionB();
    out.tmc.oda_message = tmc.getOdaMessage();
    out.tmc.identification = tmc.getIdentification();
    out.tmc.identification_valid = tmc.getIdentificationValid();
    out.tmc.groups = tmc.getGroups();
    out.tmc.oda_groups = tmc.getOdaGroups();
    out.tmc.incomplete = tmc.getIncomplete();
    out.tmc.evicted = tmc.getEvicted();
    auto messages = tmc.getMessages();
    out.tmc.messages.reserve(messages.size());
    for (auto row : messages) {
        RdsTmcMessage entry;
        entry.x = row.getX();
        entry.y = row.getY();
        entry.z = row.getZ();
        entry.receptions = row.getReceptions();
        entry.corrected_receptions = row.getCorrectedReceptions();
        out.tmc.messages.push_back(entry);
    }

    auto ews = in.getEws();
    out.ews.groups = ews.getGroups();
    out.ews.group_type = ews.getGroupType();
    out.ews.version_b = ews.getVersionB();
    out.ews.block2_low = ews.getBlock2Low();
    out.ews.block3 = ews.getBlock3();
    out.ews.block3_valid = ews.getBlock3Valid();
    out.ews.block4 = ews.getBlock4();
    out.ews.block4_valid = ews.getBlock4Valid();
    out.ews.corrected = ews.getCorrected();
    out.ews_channel_identification = in.getEwsChannelIdentification();
    out.ews_channel_identification_valid = in.getEwsChannelIdentificationValid();
    return out;
}

// Fills a caller-owned frame rather than returning one, so the bins buffer can
// be reused across frames. The callback holds a const reference for the length
// of the call and copies whatever it keeps, which client.h already requires of
// it, and the bin count does not change from frame to frame.
void read_spectrum_frame(SpectrumFrame& out, schema::SpectrumFrame::Reader in) {
    auto bins = in.getPowerDb();
    out.power_db.resize(bins.size());
    for (unsigned i = 0; i < bins.size(); ++i) {
        out.power_db[i] = bins[i];
    }
    out.geometry = read_geometry(in.getGeometry());
    out.start = in.getStart();
    out.count = in.getCount();
    out.sequence = in.getSequence();
    out.floor_db = in.getFloorDb();
    out.ceiling_db = in.getCeilingDb();
    out.percentile_low_db = in.getPercentileLowDb();
    out.percentile_high_db = in.getPercentileHighDb();
    out.timeshift_replay = in.getTimeShiftReplay();  // Time-shift
    out.timeshift_wall_ns = in.getTimeShiftWallNs();
}

[[nodiscard]] PassbandGeometry read_passband_geometry(schema::PassbandGeometry::Reader in) {
    PassbandGeometry out;
    out.transform = in.getTransform();
    out.bins = in.getBins();
    out.rate = in.getRate();
    out.bin_width = read_rational(in.getBinWidth());
    out.bin_zero = read_rational(in.getBinZero());
    return out;
}

void read_passband_frame(PassbandFrame& out, schema::PassbandFrame::Reader in) {
    auto bins = in.getPowerDb();
    out.vrx = in.getVrx();
    out.power_db.resize(bins.size());
    for (unsigned i = 0; i < bins.size(); ++i) {
        out.power_db[i] = bins[i];
    }
    out.geometry = read_passband_geometry(in.getGeometry());
    out.start = in.getStart();
    out.count = in.getCount();
    out.sequence = in.getSequence();
    out.floor_db = in.getFloorDb();
    out.ceiling_db = in.getCeilingDb();
    out.percentile_low_db = in.getPercentileLowDb();
    out.percentile_high_db = in.getPercentileHighDb();

    // assign and resize rather than fresh vectors, so a recycled frame keeps
    // its capacity.
    const auto marks = in.getNotchMarks();
    out.notch_marks.resize(marks.size());
    for (unsigned i = 0; i < marks.size(); ++i) {
        out.notch_marks[i] = PassbandNotchMark{marks[i].getOffsetHz(), marks[i].getWidthHz(),
                                               marks[i].getDepthDb(), marks[i].getNotch()};
    }
    out.notch_audio_only = in.getNotchAudioOnly();

    const auto carriers = in.getCarriers();
    out.carriers.resize(carriers.size());
    for (unsigned i = 0; i < carriers.size(); ++i) {
        out.carriers[i] =
            PassbandCarrier{carriers[i].getOffsetHz(), carriers[i].getWidthHz(),
                            carriers[i].getLevelDb(), carriers[i].getAgeSeconds()};
    }

    const auto raw = in.getRawPowerDb();
    out.raw_power_db.resize(raw.size());
    for (unsigned i = 0; i < raw.size(); ++i) {
        out.raw_power_db[i] = raw[i];
    }

    const auto audio = in.getAudioPowerDb();
    out.audio_power_db.resize(audio.size());
    for (unsigned i = 0; i < audio.size(); ++i) {
        out.audio_power_db[i] = audio[i];
    }
    out.audio_bin_hz = in.getAudioBinHz();
    const auto ticks = in.getAudioNotchHz();
    out.audio_notch_hz.resize(ticks.size());
    for (unsigned i = 0; i < ticks.size(); ++i) {
        out.audio_notch_hz[i] = ticks[i];
    }

    // Constellation and eye panel (#17).
    if (in.hasSymbols()) {
        if (!out.symbols.has_value()) {
            out.symbols.emplace();
        }
        read_symbol_scope(*out.symbols, in.getSymbols());
    } else {
        out.symbols.reset();
    }
}

void read_audio_chunk(AudioChunk& out, schema::AudioChunk::Reader in) {
    auto samples = in.getSamples();
    out.samples.resize(samples.size());
    for (unsigned i = 0; i < samples.size(); ++i) {
        out.samples[i] = samples[i];
    }
    out.sample_rate = in.getSampleRate();
    out.channel_count = in.getChannelCount();
    out.sample_index = in.getSampleIndex();
    out.frames_dropped_before = in.getFramesDroppedBefore();
    out.squelch_open = in.getSquelchOpen();
}

[[nodiscard]] AudioStats read_audio_stats(schema::AudioStats::Reader in) {
    AudioStats out;
    out.frames_sent = in.getFramesSent();
    out.frames_dropped = in.getFramesDropped();
    out.drop_events = in.getDropEvents();
    out.backlog_frames = in.getBacklogFrames();
    out.buffer_frames = in.getBufferFrames();
    return out;
}

// A field whose union this build cannot name, because a newer engine added a
// kind, is dropped rather than read as whichever alternative sits at that
// ordinal. The message is still delivered and its other fields are not
// disturbed, so an older client keeps working against a newer decoder.
void read_decoded_fields(std::vector<DecodedField>& out,
                         capnp::List<schema::DecodedField>::Reader fields) {
    out.reserve(out.size() + fields.size());
    for (const auto field : fields) {
        DecodedField entry;
        entry.key = read_text(field.getKey());
        const auto value = field.getValue();
        switch (value.which()) {
            case schema::DecodedField::Value::INTEGER:
                entry.value.emplace<0>(value.getInteger());
                break;
            case schema::DecodedField::Value::REAL:
                entry.value.emplace<1>(value.getReal());
                break;
            case schema::DecodedField::Value::FLAG:
                entry.value.emplace<2>(value.getFlag());
                break;
            case schema::DecodedField::Value::TEXT:
                entry.value.emplace<3>(read_text(value.getText()));
                break;
            case schema::DecodedField::Value::BYTES: {
                const auto bytes = value.getBytes();
                entry.value.emplace<4>(bytes.begin(), bytes.end());
                break;
            }
            default:
                continue;
        }
        out.push_back(std::move(entry));
    }
}

void read_decoded_message(DecodedMessage& out, schema::DecodedMessage::Reader in) {
    out.vrx = in.getVrx();
    out.decoder = read_text(in.getDecoder());
    out.kind = read_text(in.getKind());
    out.start_sample = in.getStartSample();
    out.end_sample = in.getEndSample();
    out.sample_rate = in.getSampleRate();
    out.text = read_text(in.getText());
    out.sequence = in.getSequence();
    out.dropped_before = in.getDroppedBefore();

    out.fields.clear();
    read_decoded_fields(out.fields, in.getFields());
}

[[nodiscard]] TranscriptionStatus read_transcription_status(
    schema::TranscriptionStatus::Reader in) {
    TranscriptionStatus out;
    out.enabled = in.getEnabled();
    // A state this build cannot name reads as failed, with the engine's own
    // sentence in detail, rather than as ready.
    switch (in.getModelState()) {
        case schema::TranscriptionModelState::ABSENT:
            out.model_state = TranscriptionModelState::Absent;
            break;
        case schema::TranscriptionModelState::DOWNLOADING:
            out.model_state = TranscriptionModelState::Downloading;
            break;
        case schema::TranscriptionModelState::VERIFYING:
            out.model_state = TranscriptionModelState::Verifying;
            break;
        case schema::TranscriptionModelState::LOADING:
            out.model_state = TranscriptionModelState::Loading;
            break;
        case schema::TranscriptionModelState::READY:
            out.model_state = TranscriptionModelState::Ready;
            break;
        default: out.model_state = TranscriptionModelState::Failed; break;
    }
    out.model_name = read_text(in.getModelName());
    out.bytes_done = in.getBytesDone();
    out.bytes_total = in.getBytesTotal();
    out.detail = read_text(in.getDetail());
    out.backend = read_text(in.getBackend());
    out.receivers = in.getReceivers();
    out.queued = in.getQueued();
    out.transcribed = in.getTranscribed();
    out.dropped = in.getDropped();
    out.rejected = in.getRejected();
    out.last_latency_ms = in.getLastLatencyMs();
    return out;
}

void read_transcript(Transcript& out, schema::Transcript::Reader in) {
    out.vrx = in.getVrx();
    out.sequence = in.getSequence();
    out.source_start = in.getSourceStart();
    out.source_end = in.getSourceEnd();
    out.start_sample = in.getStartSample();
    out.end_sample = in.getEndSample();
    out.sample_rate = in.getSampleRate();
    out.center_hz = in.getCenterHz();
    out.low_hz = in.getLowHz();
    out.high_hz = in.getHighHz();
    out.mode = read_text(in.getMode());
    out.text = read_text(in.getText());
    out.confidence = in.getConfidence();
    out.no_speech_prob = in.getNoSpeechProb();
    out.latency_ms = in.getLatencyMs();
    out.dropped_before = in.getDroppedBefore();
    out.fields.clear();
    read_decoded_fields(out.fields, in.getFields());
}

[[nodiscard]] DecodedStats read_decoded_stats(schema::DecodedStats::Reader in) {
    DecodedStats out;
    out.messages_sent = in.getMessagesSent();
    out.messages_dropped = in.getMessagesDropped();
    out.backlog = in.getBacklog();
    out.chunks_discarded = in.getChunksDiscarded();
    out.sample_rate = in.getSampleRate();
    return out;
}

// The key a decoded-message subscription is held under: the receiver and the
// decoder name exactly as the caller passed it, empty included. Keyed on what
// was asked rather than what the engine resolved, so unsubscribe_decoded takes
// the same arguments subscribe_decoded did.
using DecodedKey = std::pair<std::uint64_t, std::string>;

// Everything the event loop thread owns, in one place on its own stack.
//
// See the thread model at the top of the file. These three cannot be members
// of ClientImpl, because a Client is deleted on a caller's thread and all
// three must be destroyed on the loop's.
struct LoopState {
    schema::Session::Client session;

    // Fulfilled from inside an executeSync, which is the only way to reach it:
    // kj requires a PromiseFulfiller be fulfilled on the thread that made it.
    kj::Own<kj::PromiseFulfiller<void>> shutdown;

    // Null when there is no subscription. kj::Maybe would say the same thing,
    // but the idiom for reading one differs between kj releases (this build
    // has KJ_IF_MAYBE and no kj::none) while a null kj::Own reads the same in
    // every version.
    kj::Own<schema::SpectrumSubscription::Client> subscription;

    // One per receiver being watched, keyed by the receiver's id. A map and
    // not a single slot, because a rack of receivers with a detail display
    // open on two of them is the ordinary case and a client watching two
    // should not have to open two connections.
    std::map<std::uint64_t, kj::Own<schema::PassbandSubscription::Client>> passbands;

    // The same, for audio. A separate map rather than a pair in the one
    // above, because a client watching a receiver's passband and listening
    // to it is the ordinary case and the two end independently.
    std::map<std::uint64_t, kj::Own<schema::AudioSubscription::Client>> audios;

    // And decoded messages, one per decoder per receiver.
    std::map<DecodedKey, kj::Own<schema::DecodedSubscription::Client>> decodeds;

    // The one transcript subscription, or null.
    kj::Own<schema::TranscriptSubscription::Client> transcripts;

    // The one receiver event subscription, or null.
    kj::Own<schema::VrxEventSubscription::Client> vrx_events;

    // The loop's timer, which every call's deadline races against. Set by
    // run() once the io context exists; it lives as long as that context.
    kj::Timer* timer = nullptr;
};

class ClientImpl;

// The capability the engine calls. Its whole job is to get onto ClientImpl,
// which owns the callback and the counters.
class SpectrumReceiverImpl final : public schema::SpectrumReceiver::Server {
public:
    explicit SpectrumReceiverImpl(ClientImpl& owner) : owner_(owner) {}

    kj::Promise<void> frame(FrameContext context) override;

private:
    // No lifetime problem to solve: the Client's destructor stops the loop and
    // joins it before any member of the Client is destroyed, and the loop
    // unwinding is what drops the last reference to this object.
    ClientImpl& owner_;
};

// The same, for one receiver. It carries the receiver's id because the
// engine's frame does too but the subscription is what a client keyed its
// callback on, and trusting the frame's field to route would let a
// misaddressed frame reach the wrong display.
class PassbandReceiverImpl final : public schema::PassbandReceiver::Server {
public:
    PassbandReceiverImpl(ClientImpl& owner, std::uint64_t vrx) : owner_(owner), vrx_(vrx) {}

    kj::Promise<void> frame(FrameContext context) override;

private:
    ClientImpl& owner_;
    std::uint64_t vrx_ = 0;
};

// The same, for one receiver's audio. It carries the receiver's id for the
// reason PassbandReceiverImpl does: the subscription is what a client keyed
// its callback on, and a misaddressed chunk must not reach another pane.
class AudioReceiverImpl final : public schema::AudioReceiver::Server {
public:
    AudioReceiverImpl(ClientImpl& owner, std::uint64_t vrx) : owner_(owner), vrx_(vrx) {}

    kj::Promise<void> chunk(ChunkContext context) override;
    kj::Promise<void> ended(EndedContext context) override;

private:
    ClientImpl& owner_;
    std::uint64_t vrx_ = 0;
};

// The same, for one decoder on one receiver. It carries the key the
// subscription was made under, for the reason AudioReceiverImpl carries the
// receiver: a message routed by its own fields could reach another pane.
class DecodedReceiverImpl final : public schema::DecodedReceiver::Server {
public:
    DecodedReceiverImpl(ClientImpl& owner, DecodedKey key)
        : owner_(owner), key_(std::move(key)) {}

    kj::Promise<void> message(MessageContext context) override;
    kj::Promise<void> ended(EndedContext context) override;
    kj::Promise<void> image(ImageContext context) override;

private:
    ClientImpl& owner_;
    DecodedKey key_;
};

// The same, for transcripts. It carries the generation it was made for, so a
// transcript from a subscription this client has since replaced cannot reach
// the new callback.
class TranscriptReceiverImpl final : public schema::TranscriptReceiver::Server {
public:
    TranscriptReceiverImpl(ClientImpl& owner, std::uint64_t generation)
        : owner_(owner), generation_(generation) {}

    kj::Promise<void> transcript(TranscriptContext context) override;
    kj::Promise<void> ended(EndedContext context) override;

private:
    ClientImpl& owner_;
    std::uint64_t generation_ = 0;
};

// The same, for receiver events, and carrying a generation for the same
// reason: the replay a replaced subscription was still sending must not reach
// the new callback, or a client would rebuild its list twice over.
class VrxEventReceiverImpl final : public schema::VrxEventReceiver::Server {
public:
    VrxEventReceiverImpl(ClientImpl& owner, std::uint64_t generation)
        : owner_(owner), generation_(generation) {}

    kj::Promise<void> event(EventContext context) override;
    kj::Promise<void> ended(EndedContext context) override;
    kj::Promise<void> leaseLost(LeaseLostContext context) override;

private:
    ClientImpl& owner_;
    std::uint64_t generation_ = 0;
};

class ClientImpl final : public Client {
public:
    ClientImpl() = default;

    // kj::Executor's destructor is declared noexcept(false), which makes this
    // class's implicit destructor potentially throwing: a wider exception
    // specification than the Client destructor it overrides, and so a compile
    // error. Hence the explicit noexcept. The body catches everything it calls
    // that can fail, and the one throw left is joining the loop from the loop,
    // which is the misuse client.h already rules out.
    ~ClientImpl() noexcept override;

    [[nodiscard]] Status start(std::string address, std::uint16_t port, Token token,
                               LoginMode mode, std::string holder);

    [[nodiscard]] Expected<LeaseStatus> lease_status() override;
    void on_lease_lost(LeaseLostCallback callback) override;

    [[nodiscard]] Expected<EngineInfo> info() override;
    [[nodiscard]] Expected<bool> running() override;
    [[nodiscard]] Expected<std::vector<SourceDescriptor>> list_sources() override;
    [[nodiscard]] Expected<SourceStats> source_stats() override;

    [[nodiscard]] Expected<std::int64_t> set_source_center(std::int64_t center_hz) override;
    [[nodiscard]] Expected<SourceRetune> retune_source(std::int64_t center_hz) override;
    [[nodiscard]] Expected<double> set_source_gain(std::string_view stage, double db) override;
    [[nodiscard]] Status set_source_gain_auto(std::string_view stage, bool on) override;
    [[nodiscard]] Expected<double> set_source_pace(double pace) override;
    [[nodiscard]] Status set_source_loop(bool on) override;
    [[nodiscard]] Expected<std::optional<SourceDescriptor>> source_descriptor() override;
    [[nodiscard]] Expected<Calibration> calibration() override;
    [[nodiscard]] Expected<Calibration> set_calibration(
        const CalibrationSettings& settings) override;
    [[nodiscard]] Expected<SourceTuning> source_can_retune() override;
    [[nodiscard]] Status open_source(std::string_view uri) override;
    [[nodiscard]] Status close_source() override;

    [[nodiscard]] Expected<std::uint64_t> add_vrx(const VrxParams& params,
                                                  VrxLifetime lifetime) override;
    [[nodiscard]] Status remove_vrx(std::uint64_t id) override;
    [[nodiscard]] Status set_vrx_params(std::uint64_t id, const VrxParams& params) override;
    [[nodiscard]] Expected<VrxStatus> vrx_status(std::uint64_t id) override;
    [[nodiscard]] Expected<std::vector<std::uint64_t>> vrx_ids() override;

    [[nodiscard]] Expected<DetectionList> detections(double min_confidence, double min_margin,
                                                     bool listen_for_speech) override;
    [[nodiscard]] Status set_detection_threshold(double threshold_db) override;
    [[nodiscard]] Status set_impulse_excision(bool on) override;
    [[nodiscard]] Status set_comb_cancel(bool on) override;
    [[nodiscard]] Status set_spur_cancel(bool on) override;
    [[nodiscard]] Expected<TimeShiftExtent> timeshift(
        std::optional<TimeShiftLimits> limits) override;  // Time-shift
    [[nodiscard]] Expected<TimeShiftExtent> start_timeshift_replay(std::int64_t at_ns,
                                                                   double speed) override;
    [[nodiscard]] Status stop_timeshift_replay() override;
    [[nodiscard]] Status set_plugin_receivers(bool allowed) override;

    [[nodiscard]] Status subscribe_spectrum(std::uint32_t every_nth,
                                            FrameCallback callback) override;
    void unsubscribe_spectrum() override;

    [[nodiscard]] Status subscribe_passband(std::uint64_t vrx, std::uint32_t every_nth,
                                            PassbandCallback callback) override;
    void unsubscribe_passband(std::uint64_t vrx) override;

    [[nodiscard]] Expected<std::uint32_t> subscribe_audio(
        std::uint64_t vrx, std::uint32_t buffer_millis, AudioCallback on_chunk,
        AudioEndedCallback on_ended) override;
    void unsubscribe_audio(std::uint64_t vrx) override;
    [[nodiscard]] Expected<AudioStats> audio_stats(std::uint64_t vrx) override;

    [[nodiscard]] Expected<RdsStation> rds_station(std::uint64_t vrx) override;
    [[nodiscard]] Status set_rds_region(std::uint64_t vrx, RdsRegion region) override;

    [[nodiscard]] Expected<std::vector<DecoderInfo>> decoders() override;
    [[nodiscard]] Expected<VocoderPlugins> vocoder_plugins() override;
    [[nodiscard]] Expected<EnginePlugins> engine_plugins() override;
    [[nodiscard]] Expected<SignalDecoderPlugins> signal_decoders() override;
    [[nodiscard]] Expected<SignalDecoderStatus> set_signal_decoder(
        std::uint64_t vrx, bool on, const std::string& plugin) override;
    [[nodiscard]] Status select_signal_program(std::uint64_t vrx, std::uint32_t program) override;
    [[nodiscard]] Expected<SignalDecoderStatus> signal_decoder_status(std::uint64_t vrx) override;
    // P25 trunk following.
    [[nodiscard]] Status set_trunk_follow(std::uint64_t vrx, bool on,
                                          std::uint32_t max_followers) override;
    [[nodiscard]] Expected<TrunkStatusInfo> trunk_status() override;
    [[nodiscard]] Status set_trunk_rules(const TrunkRuleSet& rules) override;
    [[nodiscard]] Expected<CaptureCatalog> capture_catalog(
        std::optional<std::int64_t> from_ns, std::optional<std::int64_t> to_ns) override;
    [[nodiscard]] Expected<CaptureSearchResult> capture_search(const CaptureQuery& query) override;
    [[nodiscard]] Expected<std::vector<CaptureBucket>> capture_occupancy(
        const CaptureOccupancyRequest& request) override;
    [[nodiscard]] Expected<std::string> subscribe_decoded(std::uint64_t vrx,
                                                          std::string_view decoder,
                                                          DecodedCallback on_message,
                                                          DecodedEndedCallback on_ended,
                                                          DecodedImageCallback on_image) override;
    void unsubscribe_decoded(std::uint64_t vrx, std::string_view decoder) override;
    [[nodiscard]] Expected<WidebandSubscription> subscribe_wideband_decoded(
        std::string_view decoder, std::int64_t offset_hz, DecodedCallback on_message,
        DecodedEndedCallback on_ended, DecodedImageCallback on_image) override;
    [[nodiscard]] Expected<DecodedStats> decoded_stats(std::uint64_t vrx,
                                                       std::string_view decoder) override;

    [[nodiscard]] Expected<TranscriptionStatus> set_transcription(bool on) override;
    [[nodiscard]] Expected<TranscriptionStatus> transcription_status() override;
    [[nodiscard]] Status set_vrx_transcribe(std::uint64_t vrx,
                                            TranscribeChoice choice) override;
    [[nodiscard]] Status subscribe_transcripts(TranscriptCallback on_transcript,
                                               TranscriptEndedCallback on_ended) override;
    void unsubscribe_transcripts() override;

    [[nodiscard]] Status subscribe_vrx_events(VrxEventCallback on_event,
                                              VrxEventEndedCallback on_ended) override;
    void unsubscribe_vrx_events() override;

    [[nodiscard]] std::uint64_t frames_received() const override;
    [[nodiscard]] std::uint64_t frames_dropped() const override;

    // Loop thread only, called by SpectrumReceiverImpl.
    void deliver(schema::SpectrumFrame::Reader in);

    // Loop thread only, called by PassbandReceiverImpl.
    void deliver_passband(std::uint64_t vrx, schema::PassbandFrame::Reader in);

    // Loop thread only, called by AudioReceiverImpl.
    void deliver_audio(std::uint64_t vrx, schema::AudioChunk::Reader in);
    void deliver_audio_ended(std::uint64_t vrx, capnp::Text::Reader reason);

    // Loop thread only, called by DecodedReceiverImpl.
    void deliver_decoded(const DecodedKey& key, schema::DecodedMessage::Reader in);
    void deliver_decoded_ended(const DecodedKey& key, capnp::Text::Reader reason);
    void deliver_decoded_image(const DecodedKey& key, schema::DecodedImageEvent::Reader in);

    // Loop thread only, called by TranscriptReceiverImpl.
    void deliver_transcript(std::uint64_t generation, schema::Transcript::Reader in);
    void deliver_transcript_ended(std::uint64_t generation, capnp::Text::Reader reason);

    // Loop thread only, called by VrxEventReceiverImpl.
    void deliver_vrx_event(std::uint64_t generation, schema::VrxEvent::Reader in);
    void deliver_vrx_event_ended(std::uint64_t generation, capnp::Text::Reader reason);
    void deliver_lease_lost(capnp::Text::Reader new_holder);

private:
    void run(const std::string& address, std::uint16_t port, std::promise<Status>& ready);

    // Read on the loop thread during the login handshake and never written
    // again after start() hands it over.
    Token token_{};
    LoginMode mode_ = LoginMode::Claim;
    std::string holder_;

    // Loop thread only once start() has returned; set through on_loop.
    LeaseLostCallback lease_lost_;

    // subscribe_wideband_decoded's local keys. Any thread.
    std::atomic<std::uint64_t> next_wideband_key_{0};

    // Set on the loop thread when the connection drops; read from any.
    std::atomic<bool> disconnected_{false};

 public:
    [[nodiscard]] bool disconnected() const override { return disconnected_.load(); }

 private:

    // Loop thread only.
    [[nodiscard]] kj::Promise<void> end_subscription(LoopState& state);
    [[nodiscard]] kj::Promise<void> end_passband(LoopState& state, std::uint64_t vrx);
    [[nodiscard]] kj::Promise<void> end_audio(LoopState& state, std::uint64_t vrx);
    [[nodiscard]] kj::Promise<void> end_decoded(LoopState& state, const DecodedKey& key);

    // forget_audio's twin: every trace of one decoded-message subscription on
    // this side, the capability included. Loop thread only.
    void forget_decoded(const DecodedKey& key);

    // Everything one audio subscription owns on this side, dropped in one
    // place. Loop thread only.
    //
    // It reaches state_ rather than taking a LoopState&, which is what makes
    // it usable from both teardown paths. end_audio is called from inside an
    // on_loop body and has one in hand; deliver_audio_ended is called from a
    // capability the server invoked and has none, and that asymmetry is how
    // the two came to differ.
    void forget_audio(std::uint64_t vrx);

    // Runs body on the event loop thread and waits for the promise it returns,
    // translating whatever comes back into an Expected.
    //
    // Defined here rather than out of line because the return type is deduced
    // from the promise body hands back, and spelling that twice is worse than
    // having a template body in a class definition.
    //
    // fallback is the deadline when no CallDeadline is in scope: kCallDeadline,
    // or kSlowCallDeadline for the handful of calls client.h names.
    template <typename Func>
    auto on_loop(std::string_view what, Func&& body,
                 std::chrono::milliseconds fallback = kCallDeadline)
        -> Expected<typename PromiseValue<std::invoke_result_t<Func&, LoopState&>>::type> {
        using Value = typename PromiseValue<std::invoke_result_t<Func&, LoopState&>>::type;

        CallDeadline* scope = CallDeadline::current();
        const std::chrono::milliseconds deadline =
            scope != nullptr ? scope->effective(fallback) : fallback;
        const auto timed_out_error = [what, deadline]() {
            return Error{std::format("{}: the engine did not answer within {:g} s", what,
                                     static_cast<double>(deadline.count()) / 1000.0),
                         ErrorCategory::TimedOut};
        };
        if (scope != nullptr && scope->poll_spent()) {
            return std::unexpected(Error{
                std::format("{}: skipped, the engine did not answer an earlier call in this poll",
                            what),
                ErrorCategory::TimedOut});
        }

        // Checked before the mutex, not after. A callback that called back
        // into its own Client would otherwise block on a lock the thread
        // waiting for it is holding, and the hang would say nothing about
        // which rule was broken.
        if (std::this_thread::get_id() == loop_id_) {
            return fail(std::format(
                "{}: called from the spectrum callback. client.h forbids it, because the "
                "callback already runs on the event loop thread and this call waits for that "
                "thread",
                what));
        }

        if (executor_.get() == nullptr) {
            return fail(std::format("{}: this client is not connected", what));
        }

        // The lock is itself a wait: a call queued behind one the engine is
        // not answering must not wait longer than its own deadline for it.
        std::unique_lock<std::timed_mutex> serialise(calls_, std::defer_lock);
        if (deadline.count() <= 0) {
            serialise.lock();
        } else if (!serialise.try_lock_for(deadline)) {
            if (scope != nullptr) {
                scope->mark_timed_out();
            }
            // Not asked at all, so not "did not answer": the log reader is
            // looking for the call that is actually stuck.
            return std::unexpected(Error{
                std::format("{}: still queued after {:g} s behind another call the engine has "
                            "not answered",
                            what, static_cast<double>(deadline.count()) / 1000.0),
                ErrorCategory::TimedOut});
        }

        // Written on the loop thread and read here after executeSync returns,
        // which orders the two.
        bool expired = false;

        try {
            auto deliver_to_loop = [this, &body, deadline, &expired]() {
                LoopState* state = state_;
                if (state == nullptr) {
                    kj::throwFatalException(
                        KJ_EXCEPTION(DISCONNECTED, "the client event loop is shutting down"));
                }
                auto answer = body(*state);
                if (deadline.count() <= 0 || state->timer == nullptr) {
                    return answer;
                }
                // exclusiveJoin cancels the loser. When the timer wins, the
                // call's promise is dropped, which is what tells capnp to send
                // the engine a Finish and discard whatever answer comes later.
                return answer.exclusiveJoin(
                    state->timer->afterDelay(deadline.count() * kj::MILLISECONDS)
                        .then([&expired]() -> kj::Promise<Value> {
                            expired = true;
                            return KJ_EXCEPTION(OVERLOADED, "call deadline passed");
                        }));
            };

            if constexpr (std::is_void_v<Value>) {
                executor_->executeSync(deliver_to_loop);
                return {};
            } else {
                return executor_->executeSync(deliver_to_loop);
            }
        } catch (const kj::Exception& failure) {
            if (expired) {
                if (scope != nullptr) {
                    scope->mark_timed_out();
                }
                return std::unexpected(timed_out_error());
            }
            return std::unexpected(translate(what, failure));
        } catch (const std::exception& failure) {
            return std::unexpected(Error{std::format("{}: {}", what, failure.what())});
        }
    }

    std::thread loop_;

    // Written on the loop thread before the start handshake completes and not
    // again, so a caller that has seen start() return sees a settled value.
    // The reference is counted, so holding it is safe even if the loop exits
    // under us; kj destroys an unreferenced Executor with its event loop.
    kj::Own<const kj::Executor> executor_;
    std::thread::id loop_id_{};

    // Loop thread only, all four. state_ is cleared before the loop's stack
    // unwinds, so a functor delivered during teardown sees null rather than a
    // dead pointer.
    LoopState* state_ = nullptr;
    FrameCallback callback_;
    bool callback_active_ = false;
    SpectrumFrame scratch_;

    // One callback and one scratch frame per receiver being watched. The
    // scratch is per receiver rather than shared because two receivers have
    // different bin counts and a shared buffer would resize on every
    // alternating frame.
    std::map<std::uint64_t, PassbandCallback> passband_callbacks_;
    std::map<std::uint64_t, PassbandFrame> passband_scratch_;

    // The same three per receiver being listened to. The scratch chunk is
    // reused rather than reallocated per chunk, which at 146 chunks a second
    // per receiver is the difference between one allocation and a stream of
    // them; AudioChunk::samples keeps its capacity across an assign.
    std::map<std::uint64_t, AudioCallback> audio_callbacks_;
    std::map<std::uint64_t, AudioEndedCallback> audio_ended_;
    std::map<std::uint64_t, AudioChunk> audio_scratch_;

    // The same pair per decoded-message subscription. No scratch: a message
    // is a handful of fields and is read fresh, where a chunk is thousands of
    // floats whose buffer is worth keeping.
    std::map<DecodedKey, DecodedCallback> decoded_callbacks_;
    std::map<DecodedKey, DecodedEndedCallback> decoded_ended_;
    std::map<DecodedKey, DecodedImageCallback> decoded_images_;

    // The transcript subscription's pair, and its generation: moved by every
    // subscribe and unsubscribe and carried by the receiver capability, so a
    // late transcript from a replaced subscription is dropped. Loop thread.
    TranscriptCallback transcript_callback_;
    TranscriptEndedCallback transcript_ended_;
    std::uint64_t transcript_generation_ = 0;

    // The receiver event subscription's pair and generation, on the
    // transcript subscription's terms. Loop thread.
    VrxEventCallback vrx_event_callback_;
    VrxEventEndedCallback vrx_event_ended_;
    std::uint64_t vrx_event_generation_ = 0;

    // client.h says calls queue. This is what makes them.
    std::timed_mutex calls_;

    // Read from any thread and ordered against nothing: they are counters for
    // a display, not a handshake.
    //
    // frames_dropped_ counts re-entrant delivery and nothing else, and
    // deliver() explains why that leaves it at zero for the life of any
    // client this file can produce.
    std::atomic<std::uint64_t> frames_received_{0};
    std::atomic<std::uint64_t> frames_dropped_{0};
};

kj::Promise<void> AudioReceiverImpl::chunk(ChunkContext context) {
    owner_.deliver_audio(vrx_, context.getParams().getChunk());

    // Returning only now, after the callback has run, is what makes the
    // engine's queue fill rather than this process's. A slow callback is a
    // chunk the engine evicts and counts, which is the whole of the
    // backpressure rule core/rpc/server.h states for audio.
    return kj::READY_NOW;
}

kj::Promise<void> AudioReceiverImpl::ended(EndedContext context) {
    owner_.deliver_audio_ended(vrx_, context.getParams().getReason());
    return kj::READY_NOW;
}

kj::Promise<void> PassbandReceiverImpl::frame(FrameContext context) {
    owner_.deliver_passband(vrx_, context.getParams().getFrame());

    // The same backpressure as the span's: the engine allows one frame in
    // flight per subscription and cannot start another until this returns.
    return kj::READY_NOW;
}

kj::Promise<void> SpectrumReceiverImpl::frame(FrameContext context) {
    owner_.deliver(context.getParams().getFrame());

    // Returning only now, after the callback has run, is the backpressure.
    // server.h allows one frame in flight per subscription, so the engine
    // cannot start another until this return reaches it, and a slow callback
    // makes the engine drop frames rather than queue them here.
    return kj::READY_NOW;
}

ClientImpl::~ClientImpl() noexcept {
    {
        const std::lock_guard<std::timed_mutex> serialise(calls_);

        if (executor_.get() != nullptr && std::this_thread::get_id() != loop_id_) {
            try {
                executor_->executeSync([this]() {
                    if (state_ != nullptr) {
                        state_->shutdown->fulfill();
                    }
                });
            } catch (const kj::Exception&) {
                // The loop is already gone. The join below is all that is left
                // to do, and there is nobody to report this to from here.
            } catch (const std::exception&) {
            }
        }
    }

    // Outside the lock: a frame may still be in the callback, and the callback
    // runs on the thread being joined. Every member it touches is still alive,
    // because members are destroyed after this body returns.
    if (loop_.joinable()) {
        loop_.join();
    }
}

Status ClientImpl::start(std::string address, std::uint16_t port, Token token, LoginMode mode,
                         std::string holder) {
    token_ = token;
    mode_ = mode;
    holder_ = std::move(holder);

    std::promise<Status> ready;
    std::future<Status> settled = ready.get_future();

    try {
        // The promise is moved into the thread rather than captured by
        // reference: start() returns as soon as the handshake lands, and its
        // frame goes with it while the loop thread runs on.
        loop_ = std::thread(
            [this, host = std::move(address), port, ready = std::move(ready)]() mutable {
                run(host, port, ready);
            });
    } catch (const std::system_error& failure) {
        return fail(std::format("could not start the client event loop thread: {}",
                                failure.what()));
    }

    Status result;
    try {
        result = settled.get();
    } catch (const std::exception& failure) {
        result = fail(std::format("the client event loop thread reported nothing: {}",
                                  failure.what()));
    }

    if (!result) {
        loop_.join();
        return result;
    }
    return {};
}

void ClientImpl::run(const std::string& address, std::uint16_t port,
                     std::promise<Status>& ready) {
    const std::string context = std::format("connecting to {}:{}", address, port);

    bool announced = false;
    const auto announce = [&](Status result) {
        if (!announced) {
            announced = true;
            ready.set_value(std::move(result));
        }
    };

    // HOW FAR THE HANDSHAKE GOT, WHICH IS WHAT SEPARATES TWO FAILURES THAT
    // ARRIVE IDENTICAL
    //
    // Both of these land in the one catch below, and until 2026-09-21 both came
    // out of it as an Error carrying a sentence and nothing else:
    //
    //   Nothing is listening on that port yet, which is the ordinary state of a
    //   client started before its engine.
    //
    //   The engine is listening and refused the token, which no amount of
    //   asking again will change.
    //
    // ui/models/engine_link.cpp retried both once a second, because the only
    // thing distinguishing them was the wording of a message. The phase is
    // recorded as the handshake walks it, so the distinction is made by WHERE
    // the throw came from rather than by reading what it said.
    //
    // The phase wins over the kj type for Connecting, and the type wins inside
    // LoggingIn. Nothing answering at an address is Unreachable whether kj
    // called it a refused connection or a disconnection, because either way
    // there is no engine there. A throw during login is the token being refused
    // when kj calls it FAILED, which is login's only documented refusal, and is
    // NOT an authentication verdict when kj calls it DISCONNECTED: that is an
    // engine that died mid-handshake and is worth asking again.
    enum class Phase : std::uint8_t { Connecting, LoggingIn, Serving };
    Phase phase = Phase::Connecting;

    try {
        kj::AsyncIoContext io = kj::setupAsyncIo();

        auto resolved = io.provider->getNetwork()
                            .parseAddress(kj::StringPtr(address.c_str()), port)
                            .wait(io.waitScope);
        auto stream = resolved->connect().wait(io.waitScope);

        capnp::TwoPartyClient rpc(*stream);
        auto shutdown = kj::newPromiseAndFulfiller<void>();

        // THE BOOTSTRAP IS AN Authenticator AND THE SESSION IS PIPELINED ON
        // THE LOGIN THAT HAS NOT COME BACK YET
        //
        // Until 2026-09-20 this line was
        // rpc.bootstrap().castAs<schema::Session>() and opening the socket
        // was the whole of the authorisation.
        //
        // getSession() before the answer arrives is not an optimisation and
        // not a shortcut. It is what Cap'n Proto is for: Session calls made
        // on it travel behind the login rather than after it, so a good token
        // costs one round trip in total. Nothing leaks by doing it. When
        // login fails, capnp breaks this capability with login's own
        // exception and every call on it fails with that exception WITHOUT
        // the engine's Session implementation being entered, which is the
        // property the whole single-check design rests on.
        //
        // The phase moves here rather than after send(), because send() itself
        // can throw on a connection the peer closed between connect and this
        // line, and that is already the token's round trip failing rather than
        // the socket's.
        phase = Phase::LoggingIn;

        auto login = rpc.bootstrap().castAs<schema::Authenticator>().loginRequest();
        login.setToken(capnp::Data::Reader(
            reinterpret_cast<const kj::byte*>(token_.data()), token_.size()));
        login.setHolder(kj::StringPtr(holder_.c_str()));
        switch (mode_) {
            case LoginMode::Claim: login.setMode(schema::LoginMode::CLAIM); break;
            case LoginMode::TakeOver: login.setMode(schema::LoginMode::TAKE_OVER); break;
            case LoginMode::Observe: login.setMode(schema::LoginMode::OBSERVE); break;
        }
        auto pending = login.send();

        // The empty brace is a null kj::Own: its constructor from nullptr is
        // explicit, so it cannot be spelled here.
        LoopState state{
            pending.getSession(),
            kj::mv(shutdown.fulfiller),
            {},
        };
        state.timer = &io.provider->getTimer();

        // Declared after `state` so it clears the pointer before `state` is
        // destroyed. The event loop outlives LoopState by the length of this
        // unwinding, and an executeSync delivered in that window would
        // otherwise dereference a dead pointer.
        const ScopedSet<LoopState*> published{state_, &state, nullptr};

        loop_id_ = std::this_thread::get_id();
        executor_ = kj::getCurrentThreadExecutor().addRef();

        // WAITING HERE IS WHAT MAKES A WRONG TOKEN A CONNECT FAILURE
        //
        // Dropping this wait would still be correct in the capability sense:
        // the pipelined session is already broken and every later call would
        // carry the refusal. It would just carry it at a time the caller
        // cannot act on. A supervisor loop wants to hear about a permanent
        // refusal where it asked to connect, so the round trip is paid once,
        // here, and the throw lands in the catch below with the engine's own
        // sentence in it.
        pending.wait(io.waitScope);

        phase = Phase::Serving;

        // Recorded as it happens, so a caller can learn the engine is gone
        // without a call: the first call on a dead connection only fails once
        // its write does, which costs Windows over a hundred milliseconds.
        auto watch = rpc.onDisconnect()
                         .then([this]() { disconnected_.store(true); })
                         .eagerlyEvaluate([this](kj::Exception&&) { disconnected_.store(true); });

        announce(Status{});

        // Runs until the destructor fulfills this from inside an executeSync.
        // A lost connection does not end it: the session goes on failing
        // calls, and it is the owner who decides when to stop.
        shutdown.promise.wait(io.waitScope);
    } catch (const kj::Exception& failure) {
        Error translated = translate(context, failure);
        switch (phase) {
            case Phase::Connecting:
                translated.category = ErrorCategory::Unreachable;
                break;
            case Phase::LoggingIn:
                // Only where kj called it FAILED, which translate left
                // Unclassified. A DISCONNECTED or an OVERLOADED during login is
                // the engine's state and not a verdict on the token, and it
                // already carries the category that says so.
                // A refused claim is the one other refusal login has, and the
                // token was good: the holder leaving makes a retry succeed.
                if (translated.category == ErrorCategory::Unclassified &&
                    translated.message.find("in use: ") == std::string::npos) {
                    translated.category = ErrorCategory::Unauthenticated;
                }
                break;
            case Phase::Serving:
                break;
        }
        announce(std::unexpected(std::move(translated)));
    } catch (const std::exception& failure) {
        announce(fail(std::format("{}: {}", context, failure.what())));
    } catch (...) {
        announce(fail(std::format("{}: the client event loop failed in a way it could not "
                                  "describe",
                                  context)));
    }

    // Reached with announced already true on every ordinary path. It is here
    // so that a failure between the handshake and the wait cannot leave
    // start() blocked on a future nobody will ever set.
    announce(fail("the client event loop stopped without saying why"));
}

Expected<EngineInfo> ClientImpl::info() {
    return on_loop("info", [](LoopState& state) {
        return state.session.infoRequest().send().then(
            [](auto&& response) { return read_engine_info(response.getInfo()); });
    });
}

Expected<bool> ClientImpl::running() {
    return on_loop("running", [](LoopState& state) {
        return state.session.runningRequest().send().then(
            [](auto&& response) { return response.getRunning(); });
    });
}

Expected<std::vector<SourceDescriptor>> ClientImpl::list_sources() {
    return on_loop("list_sources", [](LoopState& state) {
        return state.session.listSourcesRequest().send().then([](auto&& response) {
            auto sources = response.getSources();
            std::vector<SourceDescriptor> out;
            out.reserve(sources.size());
            for (auto source : sources) {
                out.push_back(read_source_descriptor(source));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

Expected<SourceStats> ClientImpl::source_stats() {
    return on_loop("source_stats", [](LoopState& state) {
        return state.session.sourceStatsRequest().send().then(
            [](auto&& response) { return read_source_stats(response.getStats()); });
    });
}

Expected<std::int64_t> ClientImpl::set_source_center(std::int64_t center_hz) {
    return on_loop("set_source_center", [center_hz](LoopState& state) {
        auto request = state.session.setSourceCenterRequest();
        request.setCenterHz(center_hz);
        return request.send().then(
            [](auto&& response) { return response.getGrantedHz(); });
    });
}

Expected<SourceRetune> ClientImpl::retune_source(std::int64_t center_hz) {
    return on_loop("retune_source", [center_hz](LoopState& state) {
        auto request = state.session.setSourceCenterRequest();
        request.setCenterHz(center_hz);
        return request.send().then([](auto&& response) {
            SourceRetune out;
            out.granted_hz = response.getGrantedHz();
            // A server built before this field never sends it, and it reads
            // as an empty list. That server's removals are visible only as
            // vrx_ids changing, which is all it ever offered.
            //
            // The same server leaves cause and reason unset, which read as
            // unknown and empty. An ordinal past the last this client names
            // is a newer server's cause, and reads as unknown rather than
            // being cast into one of these.
            for (const auto removal : response.getRemoved()) {
                const auto ordinal = static_cast<std::uint16_t>(removal.getCause());
                const RetuneCause cause =
                    ordinal <= static_cast<std::uint16_t>(RetuneCause::ShapeChanged)
                        ? static_cast<RetuneCause>(ordinal)
                        : RetuneCause::Unknown;
                out.removed.push_back(RetuneRemoval{.id = removal.getVrx(),
                                                    .frequency_hz = removal.getFrequencyHz(),
                                                    .cause = cause,
                                                    .reason = read_text(removal.getReason())});
            }
            return out;
        });
    });
}

Expected<double> ClientImpl::set_source_gain(std::string_view stage, double db) {
    // The stage is copied into a std::string before the lambda, not captured
    // as a view. on_loop runs the body on the event loop thread and the
    // caller's storage is not this call's to rely on by then.
    return on_loop("set_source_gain", [stage = std::string(stage), db](LoopState& state) {
        auto request = state.session.setSourceGainRequest();
        request.setStage(stage);
        request.setDb(db);
        return request.send().then([](auto&& response) { return response.getGrantedDb(); });
    });
}

Status ClientImpl::set_source_gain_auto(std::string_view stage, bool on) {
    auto done = on_loop("set_source_gain_auto",
                        [stage = std::string(stage), on](LoopState& state) {
                            auto request = state.session.setSourceGainAutoRequest();
                            request.setStage(stage);
                            request.setOn(on);
                            return request.send().then([](auto&&) { return 0; });
                        });
    if (!done) {
        return std::unexpected(done.error());
    }
    return {};
}

Expected<double> ClientImpl::set_source_pace(double pace) {
    return on_loop("set_source_pace", [pace](LoopState& state) {
        auto request = state.session.setSourcePaceRequest();
        request.setPace(pace);
        return request.send().then([](auto&& response) { return response.getPaced(); });
    });
}

Status ClientImpl::set_source_loop(bool on) {
    auto done = on_loop("set_source_loop", [on](LoopState& state) {
        auto request = state.session.setSourceLoopRequest();
        request.setOn(on);
        return request.send().then([](auto&&) { return true; });
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return {};
}

Expected<std::optional<SourceDescriptor>> ClientImpl::source_descriptor() {
    return on_loop("source_descriptor", [](LoopState& state) {
        return state.session.sourceDescriptorRequest().send().then(
            [](auto&& response) -> std::optional<SourceDescriptor> {
                if (!response.getOpen()) {
                    return std::nullopt;
                }
                return read_source_descriptor(response.getSource());
            });
    });
}

Expected<Calibration> ClientImpl::calibration() {
    return on_loop("calibration", [](LoopState& state) {
        return state.session.calibrationRequest().send().then(
            [](auto&& response) { return read_calibration(response.getCalibration()); });
    });
}

Expected<Calibration> ClientImpl::set_calibration(const CalibrationSettings& settings) {
    return on_loop("set_calibration", [settings](LoopState& state) {
        auto request = state.session.setCalibrationRequest();
        auto wire = request.initSettings();
        wire.setCorrectionPpb(settings.correction_ppb);
        wire.setDcRemoval(settings.dc_removal);
        wire.setIqCorrection(settings.iq_correction);
        return request.send().then(
            [](auto&& response) { return read_calibration(response.getCalibration()); });
    }, kGpuCallDeadline);
}

Expected<SourceTuning> ClientImpl::source_can_retune() {
    return on_loop("source_can_retune", [](LoopState& state) {
        return state.session.sourceCanRetuneRequest().send().then([](auto&& response) {
            SourceTuning out;
            out.can_retune = response.getCanRetune();
            out.low_hz = response.getLowHz();
            out.high_hz = response.getHighHz();
            return out;
        });
    });
}

Status ClientImpl::open_source(std::string_view uri) {
    // Copied into the request rather than referenced, because the lambda runs
    // on the loop thread and on_loop's contract does not promise the caller's
    // buffer outlives the round trip. capnp::Text::Reader wants a NUL, which a
    // string_view does not carry, so the std::string is not avoidable either.
    const std::string owned(uri);
    return on_loop("open_source", [&owned](LoopState& state) {
        auto request = state.session.openSourceRequest();
        request.setUri(capnp::Text::Reader(owned.c_str(), owned.size()));
        return request.send().ignoreResult();
    }, kSlowCallDeadline);
}

Status ClientImpl::close_source() {
    return on_loop("close_source", [](LoopState& state) {
        return state.session.closeSourceRequest().send().ignoreResult();
    }, kSlowCallDeadline);
}

Expected<std::uint64_t> ClientImpl::add_vrx(const VrxParams& params, VrxLifetime lifetime) {
    return on_loop("add_vrx", [&params, lifetime](LoopState& state) {
        auto request = state.session.addVrxRequest();
        write_vrx_params(request.initParams(), params);
        request.setKeep(lifetime == VrxLifetime::Kept);
        return request.send().then([](auto&& response) { return response.getId(); });
    }, kGpuCallDeadline);
}

Status ClientImpl::remove_vrx(std::uint64_t id) {
    return on_loop("remove_vrx", [id](LoopState& state) {
        auto request = state.session.removeVrxRequest();
        request.setId(id);
        return request.send().ignoreResult();
    });
}

Status ClientImpl::set_vrx_params(std::uint64_t id, const VrxParams& params) {
    return on_loop("set_vrx_params", [id, &params](LoopState& state) {
        auto request = state.session.setVrxParamsRequest();
        request.setId(id);
        write_vrx_params(request.initParams(), params);
        return request.send().ignoreResult();
    });
}

Expected<VrxStatus> ClientImpl::vrx_status(std::uint64_t id) {
    // Two Expecteds deep, and they mean different things. The outer one is
    // whether the call happened; the inner one is whether what came back is
    // something this client can name, which is read_demod's problem. Flattened
    // here rather than in on_loop, because this is the only call that carries
    // a field the schema can legally hold and this build cannot interpret.
    auto response = on_loop("vrx_status", [id](LoopState& state) {
        auto request = state.session.vrxStatusRequest();
        request.setId(id);
        return request.send().then(
            [](auto&& reply) { return read_vrx_status(reply.getStatus()); });
    });

    if (!response) {
        return std::unexpected(response.error());
    }
    return std::move(*response);
}

Expected<std::vector<std::uint64_t>> ClientImpl::vrx_ids() {
    return on_loop("vrx_ids", [](LoopState& state) {
        return state.session.vrxIdsRequest().send().then([](auto&& response) {
            auto ids = response.getIds();
            std::vector<std::uint64_t> out;
            out.reserve(ids.size());
            for (auto id : ids) {
                out.push_back(id);
            }
            return out;
        });
    });
}

Expected<DetectionList> ClientImpl::detections(double min_confidence, double min_margin,
                                               bool listen_for_speech) {
    // Two Expecteds deep and flattened, the same shape as vrx_status and for
    // the same reason: the outer one is whether the call happened, the inner
    // one is whether every row carried a state this build can name.
    auto response = on_loop("detections", [min_confidence, min_margin,
                                          listen_for_speech](LoopState& state) {
        auto request = state.session.detectionsRequest();
        request.setMinConfidence(min_confidence);
        request.setMinMargin(min_margin);
        request.setListenForSpeech(listen_for_speech);
        return request.send().then(
            [](auto&& reply) { return read_detection_list(reply.getDetections()); });
    });

    if (!response) {
        return std::unexpected(response.error());
    }
    return std::move(*response);
}

Status ClientImpl::set_detection_threshold(double threshold_db) {
    return on_loop("set_detection_threshold", [threshold_db](LoopState& state) {
        auto request = state.session.setDetectionThresholdRequest();
        request.setThresholdDb(threshold_db);
        return request.send().ignoreResult();
    });
}

Status ClientImpl::set_impulse_excision(bool on) {
    return on_loop("set_impulse_excision", [on](LoopState& state) {
        auto request = state.session.setImpulseExcisionRequest();
        request.setOn(on);
        return request.send().ignoreResult();
    });
}

Status ClientImpl::set_comb_cancel(bool on) {
    return on_loop("set_comb_cancel", [on](LoopState& state) {
        auto request = state.session.setCombCancelRequest();
        request.setOn(on);
        return request.send().ignoreResult();
    });
}

Status ClientImpl::set_spur_cancel(bool on) {
    return on_loop("set_spur_cancel", [on](LoopState& state) {
        auto request = state.session.setSpurCancelRequest();
        request.setOn(on);
        return request.send().ignoreResult();
    });
}

// --- Time-shift buffer -------------------------------------------------------

namespace {

[[nodiscard]] TimeShiftExtent read_timeshift_extent(schema::TimeShiftExtent::Reader in) {
    TimeShiftExtent out;
    out.available = in.getAvailable();
    out.oldest_ns = in.getOldestNs();
    out.newest_ns = in.getNewestNs();
    out.sample_rate = in.getSampleRate();
    out.center = in.getCenter();
    out.capacity_seconds = in.getCapacitySeconds();
    out.capacity_bytes = in.getCapacityBytes();
    out.replaying = in.getReplaying();
    out.replay_ns = in.getReplayNs();
    out.replay_speed = in.getReplaySpeed();
    out.limits.seconds = in.getLimits().getSeconds();
    out.limits.budget_bytes = in.getLimits().getBudgetBytes();
    return out;
}

}  // namespace

Expected<TimeShiftExtent> ClientImpl::timeshift(std::optional<TimeShiftLimits> limits) {
    return on_loop("timeshift", [limits](LoopState& state) {
        auto request = state.session.timeShiftRequest();
        request.setSetLimits(limits.has_value());
        if (limits.has_value()) {
            auto out = request.initLimits();
            out.setSeconds(limits->seconds);
            out.setBudgetBytes(limits->budget_bytes);
        }
        return request.send().then(
            [](auto&& response) { return read_timeshift_extent(response.getExtent()); });
    });
}

Expected<TimeShiftExtent> ClientImpl::start_timeshift_replay(std::int64_t at_ns, double speed) {
    return on_loop("start_timeshift_replay", [at_ns, speed](LoopState& state) {
        auto request = state.session.startTimeShiftReplayRequest();
        request.setAtNs(at_ns);
        request.setSpeed(speed);
        return request.send().then(
            [](auto&& response) { return read_timeshift_extent(response.getExtent()); });
    }, kSlowCallDeadline);
}

Status ClientImpl::stop_timeshift_replay() {
    return on_loop("stop_timeshift_replay", [](LoopState& state) {
        return state.session.stopTimeShiftReplayRequest().send().ignoreResult();
    });
}

Status ClientImpl::set_plugin_receivers(bool allowed) {
    return on_loop("set_plugin_receivers", [allowed](LoopState& state) {
        auto request = state.session.setPluginReceiversRequest();
        request.setAllowed(allowed);
        return request.send().ignoreResult();
    }, kSlowCallDeadline);
}

// Nothing is checked here and everything is checked at the server, which is
// the same arrangement detections has. A receiver that cannot carry a
// composite is refused by the one side that can see the placement, and a
// copy of the four conditions in this file would be a second policy that
// could disagree with the first.
Expected<RdsStation> ClientImpl::rds_station(std::uint64_t vrx) {
    // Two Expecteds deep and flattened, the same shape as detections and for
    // the same reason: the outer one is whether the call happened, the inner
    // one is whether every enum in the reply carried an ordinal this build
    // can name.
    auto response = on_loop("rds_station", [vrx](LoopState& state) {
        auto request = state.session.rdsStationRequest();
        request.setVrx(vrx);
        return request.send().then(
            [](auto&& reply) { return read_rds_station(reply.getStation()); });
    });

    if (!response) {
        return std::unexpected(response.error());
    }
    return std::move(*response);
}

Status ClientImpl::set_rds_region(std::uint64_t vrx, RdsRegion region) {
    return on_loop("set_rds_region", [vrx, region](LoopState& state) {
        auto request = state.session.setRdsRegionRequest();
        request.setVrx(vrx);
        request.setRegion(static_cast<schema::RdsRegion>(region));
        return request.send().ignoreResult();
    });
}

kj::Promise<void> ClientImpl::end_subscription(LoopState& state) {
    if (state.subscription.get() == nullptr) {
        return kj::READY_NOW;
    }

    // Cancel and then drop. Dropping alone ends the subscription, as the
    // schema says, but waiting for the cancel to return is what makes the stop
    // ordered: Cap'n Proto delivers calls and returns on one connection in
    // order, so any frame() the engine sent before answering this has already
    // been dispatched by the time the answer arrives. A caller that
    // unsubscribes and then tears down what its callback touches is therefore
    // not racing a frame already on the wire.
    auto cancelled = state.subscription->cancelRequest().send().ignoreResult();
    state.subscription = nullptr;
    callback_ = nullptr;

    // A cancel that failed because the connection died has ended the
    // subscription just as thoroughly.
    return cancelled.catch_([](kj::Exception&&) {});
}

Status ClientImpl::subscribe_spectrum(std::uint32_t every_nth, FrameCallback callback) {
    if (!callback) {
        return fail("subscribe_spectrum: the callback is empty. unsubscribe_spectrum is how a "
                    "subscription ends");
    }

    return on_loop("subscribe_spectrum", [this, every_nth, &callback](LoopState& state) {
        // Replacing, per client.h, and the old one is ended first so that a
        // frame from it cannot arrive at the new callback.
        return end_subscription(state).then([this, &state, every_nth, &callback]() {
            // Set before the request goes out, not after it returns. The
            // engine may call frame() on the receiver before it answers the
            // subscribe, and a callback installed afterwards would miss it.
            callback_ = std::move(callback);

            auto request = state.session.subscribeSpectrumRequest();
            request.setReceiver(
                schema::SpectrumReceiver::Client(kj::heap<SpectrumReceiverImpl>(*this)));
            request.setEveryNth(every_nth);

            return request.send()
                .then([&state](auto&& response) {
                    state.subscription = kj::heap<schema::SpectrumSubscription::Client>(
                        response.getSubscription());
                })
                .catch_([this](kj::Exception&& failure) -> kj::Promise<void> {
                    // A subscription that never took has nothing to call back
                    // into, so do not hold the caller's closure alive on the
                    // strength of it.
                    callback_ = nullptr;
                    return kj::Promise<void>(kj::mv(failure));
                });
        });
    });
}

kj::Promise<void> ClientImpl::end_passband(LoopState& state, std::uint64_t vrx) {
    passband_callbacks_.erase(vrx);
    passband_scratch_.erase(vrx);

    auto found = state.passbands.find(vrx);
    if (found == state.passbands.end()) {
        return kj::READY_NOW;
    }

    // Cancel, then drop, for the same ordering reason end_subscription has:
    // a frame the engine sent before answering the cancel has already been
    // dispatched by the time the answer arrives, so a caller that
    // unsubscribes and then tears down what its callback touched is not
    // racing one already on the wire.
    auto cancelled = found->second->cancelRequest().send().ignoreResult();
    state.passbands.erase(found);
    return cancelled.catch_([](kj::Exception&&) {});
}

Status ClientImpl::subscribe_passband(std::uint64_t vrx, std::uint32_t every_nth,
                                      PassbandCallback callback) {
    if (!callback) {
        return fail("subscribe_passband: the callback is empty. unsubscribe_passband is how a "
                    "subscription ends");
    }

    return on_loop("subscribe_passband", [this, vrx, every_nth,
                                          &callback](LoopState& state) {
        return end_passband(state, vrx)
            .then([this, &state, vrx, every_nth, &callback]() {
                // Installed before the request goes out, because the engine
                // may call frame() on the receiver before it answers the
                // subscribe and a callback installed afterwards would miss
                // it.
                passband_callbacks_[vrx] = std::move(callback);
                passband_scratch_[vrx] = PassbandFrame{};

                auto request = state.session.subscribePassbandRequest();
                request.setVrx(vrx);
                request.setReceiver(schema::PassbandReceiver::Client(
                    kj::heap<PassbandReceiverImpl>(*this, vrx)));
                request.setEveryNth(every_nth);

                return request.send()
                    .then([&state, vrx](auto&& response) {
                        state.passbands[vrx] =
                            kj::heap<schema::PassbandSubscription::Client>(
                                response.getSubscription());
                    })
                    .catch_([this, vrx](kj::Exception&& failure) -> kj::Promise<void> {
                        passband_callbacks_.erase(vrx);
                        passband_scratch_.erase(vrx);
                        return kj::Promise<void>(kj::mv(failure));
                    });
            });
    });
}

void ClientImpl::forget_audio(std::uint64_t vrx) {
    audio_callbacks_.erase(vrx);
    audio_ended_.erase(vrx);
    audio_scratch_.erase(vrx);

    // THE CAPABILITY IS THE HALF THAT USED TO BE LEFT BEHIND
    //
    // Until 2026-09-20 the three maps above were erased in two places and
    // this one only in end_audio, so a stream the server ended left its
    // AudioSubscription in place. audio_stats then found it, sent statsRequest
    // and came back Ok with a dead subscription's frozen counters, where
    // every other teardown path answers "this client holds no audio
    // subscription on that receiver". A UI polling stats saw a healthy
    // subscription on a receiver that had been removed. The surviving
    // reference also held the server's AudioSubscriptionImpl, its AudioNode
    // and that node's queue open until the connection dropped, so a client
    // cycling receivers accumulated one per removal.
    //
    // state_ is null only while the loop's stack is unwinding, and LoopState
    // is what is being destroyed at that point, so there is nothing to erase.
    if (state_ != nullptr) {
        state_->audios.erase(vrx);
    }
}

kj::Promise<void> ClientImpl::end_audio(LoopState& state, std::uint64_t vrx) {
    auto found = state.audios.find(vrx);
    if (found == state.audios.end()) {
        forget_audio(vrx);
        return kj::READY_NOW;
    }

    // Cancel, then drop, for the ordering reason end_subscription has: a
    // chunk the engine sent before answering the cancel has already been
    // dispatched by the time the answer arrives, so a caller that
    // unsubscribes and then tears down what its callback touched is not
    // racing one already on the wire.
    //
    // The cancel is also what keeps ended() from firing. The schema says a
    // client never hears ended for a cancel it asked for, and the server
    // honours that by never sending one down a subscription it was told to
    // stop; dropping the capability alone would end the subscription just as
    // thoroughly and would leave the same guarantee resting on destruction
    // order.
    auto cancelled = found->second->cancelRequest().send().ignoreResult();
    forget_audio(vrx);
    return cancelled.catch_([](kj::Exception&&) {});
}

Expected<std::uint32_t> ClientImpl::subscribe_audio(std::uint64_t vrx,
                                                    std::uint32_t buffer_millis,
                                                    AudioCallback on_chunk,
                                                    AudioEndedCallback on_ended) {
    if (!on_chunk) {
        return fail("subscribe_audio: the chunk callback is empty. unsubscribe_audio is how a "
                    "subscription ends");
    }

    return on_loop("subscribe_audio", [this, vrx, buffer_millis, &on_chunk,
                                       &on_ended](LoopState& state) {
        // Replacing, per client.h, and the old one is ended first so that a
        // chunk from it cannot arrive at the new callback.
        return end_audio(state, vrx)
            .then([this, &state, vrx, buffer_millis, &on_chunk, &on_ended]() {
                // Installed before the request goes out, because the engine
                // may call chunk() on the receiver before it answers the
                // subscribe and a callback installed afterwards would miss
                // it.
                audio_callbacks_[vrx] = std::move(on_chunk);
                audio_ended_[vrx] = std::move(on_ended);
                audio_scratch_[vrx] = AudioChunk{};

                auto request = state.session.subscribeAudioRequest();
                request.setVrx(vrx);
                request.setReceiver(
                    schema::AudioReceiver::Client(kj::heap<AudioReceiverImpl>(*this, vrx)));
                request.setBufferMillis(buffer_millis);

                return request.send()
                    .then([&state, vrx](auto&& response) -> std::uint32_t {
                        state.audios[vrx] = kj::heap<schema::AudioSubscription::Client>(
                            response.getSubscription());
                        return response.getBufferMillisGranted();
                    })
                    .catch_([this, vrx](kj::Exception&& failure)
                                -> kj::Promise<std::uint32_t> {
                        // A subscription that never took has nothing to call
                        // back into, so do not hold the caller's closures
                        // alive on the strength of it.
                        forget_audio(vrx);
                        return kj::Promise<std::uint32_t>(kj::mv(failure));
                    });
            });
    });
}

void ClientImpl::unsubscribe_audio(std::uint64_t vrx) {
    // No error channel, for the reason unsubscribe_spectrum gives: the only
    // failure is a connection that has already ended the subscription.
    static_cast<void>(on_loop("unsubscribe_audio", [this, vrx](LoopState& state) {
        return end_audio(state, vrx);
    }));
}

Expected<AudioStats> ClientImpl::audio_stats(std::uint64_t vrx) {
    return on_loop("audio_stats", [vrx](LoopState& state) -> kj::Promise<AudioStats> {
        auto found = state.audios.find(vrx);
        if (found == state.audios.end()) {
            kj::throwFatalException(KJ_EXCEPTION(
                FAILED, "this client holds no audio subscription on that receiver"));
        }
        return found->second->statsRequest().send().then(
            [](auto&& response) { return read_audio_stats(response.getStats()); });
    });
}

void ClientImpl::deliver_audio(std::uint64_t vrx, schema::AudioChunk::Reader in) {
    auto callback = audio_callbacks_.find(vrx);
    if (callback == audio_callbacks_.end() || !callback->second) {
        // An unsubscribe that crossed a chunk already on the wire.
        return;
    }

    auto scratch = audio_scratch_.find(vrx);
    if (scratch == audio_scratch_.end()) {
        return;
    }

    read_audio_chunk(scratch->second, in);
    callback->second(scratch->second);
}

void ClientImpl::deliver_audio_ended(std::uint64_t vrx, capnp::Text::Reader reason) {
    auto ended = audio_ended_.find(vrx);
    if (ended == audio_ended_.end()) {
        return;
    }

    // Copied out before the teardown runs, because the callback is the
    // client's and may unsubscribe from inside itself. client.h forbids
    // calling back into the Client from here, but erasing the entry this
    // iterator names is this file's own footgun rather than the caller's.
    AudioEndedCallback callable = ended->second;
    const std::string text = read_text(reason);

    // The same teardown a cancel goes through, minus the cancel itself. The
    // server has already ended this subscription, so there is nothing left to
    // stop; what is left is to stop holding it. Dropping the capability is
    // what releases the server's AudioSubscriptionImpl and the AudioNode
    // under it, and it is what makes a later audio_stats on this receiver
    // refuse rather than report a corpse.
    forget_audio(vrx);

    if (callable) {
        callable(text);
    }
}

kj::Promise<void> DecodedReceiverImpl::message(MessageContext context) {
    owner_.deliver_decoded(key_, context.getParams().getMessage());

    // Answered only once the callback has run, so a slow callback fills the
    // engine's queue for this subscription rather than this process's.
    return kj::READY_NOW;
}

kj::Promise<void> DecodedReceiverImpl::ended(EndedContext context) {
    owner_.deliver_decoded_ended(key_, context.getParams().getReason());
    return kj::READY_NOW;
}

kj::Promise<void> DecodedReceiverImpl::image(ImageContext context) {
    owner_.deliver_decoded_image(key_, context.getParams().getEvent());
    return kj::READY_NOW;
}

kj::Promise<void> TranscriptReceiverImpl::transcript(TranscriptContext context) {
    owner_.deliver_transcript(generation_, context.getParams().getTranscript());
    return kj::READY_NOW;
}

kj::Promise<void> TranscriptReceiverImpl::ended(EndedContext context) {
    owner_.deliver_transcript_ended(generation_, context.getParams().getReason());
    return kj::READY_NOW;
}

Expected<TranscriptionStatus> ClientImpl::set_transcription(bool on) {
    return on_loop("setTranscription", [on](LoopState& state) {
        auto request = state.session.setTranscriptionRequest();
        request.setOn(on);
        return request.send().then(
            [](auto&& response) { return read_transcription_status(response.getStatus()); });
    }, kSlowCallDeadline);
}

Expected<TranscriptionStatus> ClientImpl::transcription_status() {
    return on_loop("transcriptionStatus", [](LoopState& state) {
        return state.session.transcriptionStatusRequest().send().then(
            [](auto&& response) { return read_transcription_status(response.getStatus()); });
    });
}

Status ClientImpl::set_vrx_transcribe(std::uint64_t vrx, TranscribeChoice choice) {
    auto done = on_loop("setVrxTranscribe", [vrx, choice](LoopState& state) {
        auto request = state.session.setVrxTranscribeRequest();
        request.setVrx(vrx);
        switch (choice) {
            case TranscribeChoice::Auto: request.setChoice(schema::TranscribeChoice::AUTO); break;
            case TranscribeChoice::On: request.setChoice(schema::TranscribeChoice::ON); break;
            case TranscribeChoice::Off: request.setChoice(schema::TranscribeChoice::OFF); break;
        }
        return request.send().then([](auto&&) { return true; });
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return {};
}

Status ClientImpl::subscribe_transcripts(TranscriptCallback on_transcript,
                                         TranscriptEndedCallback on_ended) {
    if (!on_transcript) {
        return fail("subscribe_transcripts: the transcript callback is empty. "
                    "unsubscribe_transcripts is how a subscription ends");
    }
    auto done = on_loop("subscribeTranscripts", [this, &on_transcript,
                                                 &on_ended](LoopState& state) {
        // The old one is cancelled first, on subscribe_decoded's argument, and
        // the generation moves so anything it still had on the wire is dropped.
        kj::Promise<void> ended = kj::READY_NOW;
        if (state.transcripts.get() != nullptr) {
            ended = state.transcripts->cancelRequest().send().ignoreResult().catch_(
                [](kj::Exception&&) {});
            state.transcripts = nullptr;
        }
        const std::uint64_t generation = ++transcript_generation_;
        transcript_callback_ = std::move(on_transcript);
        transcript_ended_ = std::move(on_ended);
        return ended.then([this, &state, generation]() {
            auto request = state.session.subscribeTranscriptsRequest();
            request.setReceiver(schema::TranscriptReceiver::Client(
                kj::heap<TranscriptReceiverImpl>(*this, generation)));
            return request.send()
                .then([&state](auto&& response) {
                    state.transcripts = kj::heap<schema::TranscriptSubscription::Client>(
                        response.getSubscription());
                    return true;
                })
                .catch_([this, generation](kj::Exception&& failure) -> kj::Promise<bool> {
                    if (generation == transcript_generation_) {
                        transcript_callback_ = nullptr;
                        transcript_ended_ = nullptr;
                    }
                    return kj::Promise<bool>(kj::mv(failure));
                });
        });
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return {};
}

void ClientImpl::unsubscribe_transcripts() {
    // No error channel, for the reason unsubscribe_spectrum gives.
    static_cast<void>(on_loop("unsubscribe_transcripts", [this](LoopState& state) {
        ++transcript_generation_;
        transcript_callback_ = nullptr;
        transcript_ended_ = nullptr;
        if (state.transcripts.get() == nullptr) {
            return kj::Promise<void>(kj::READY_NOW);
        }
        auto cancelled = state.transcripts->cancelRequest().send().ignoreResult();
        state.transcripts = nullptr;
        return cancelled.catch_([](kj::Exception&&) {});
    }));
}

void ClientImpl::deliver_transcript(std::uint64_t generation, schema::Transcript::Reader in) {
    if (generation != transcript_generation_ || !transcript_callback_) {
        return;
    }
    Transcript transcript;
    read_transcript(transcript, in);
    transcript_callback_(transcript);
}

void ClientImpl::deliver_transcript_ended(std::uint64_t generation, capnp::Text::Reader reason) {
    if (generation != transcript_generation_) {
        return;
    }
    TranscriptEndedCallback callable = std::move(transcript_ended_);
    transcript_callback_ = nullptr;
    transcript_ended_ = nullptr;
    if (state_ != nullptr) {
        state_->transcripts = nullptr;
    }
    if (callable) {
        callable(read_text(reason));
    }
}

kj::Promise<void> VrxEventReceiverImpl::event(EventContext context) {
    owner_.deliver_vrx_event(generation_, context.getParams().getEvent());
    return kj::READY_NOW;
}

kj::Promise<void> VrxEventReceiverImpl::ended(EndedContext context) {
    owner_.deliver_vrx_event_ended(generation_, context.getParams().getReason());
    return kj::READY_NOW;
}

// Not gated on the generation: losing the lease is about the connection, not
// about which subscription carried the news.
kj::Promise<void> VrxEventReceiverImpl::leaseLost(LeaseLostContext context) {
    owner_.deliver_lease_lost(context.getParams().getNewHolder());
    return kj::READY_NOW;
}

void ClientImpl::deliver_lease_lost(capnp::Text::Reader new_holder) {
    if (lease_lost_) {
        lease_lost_(read_text(new_holder));
    }
}

void ClientImpl::on_lease_lost(LeaseLostCallback callback) {
    static_cast<void>(on_loop("on_lease_lost", [this, &callback](LoopState&) {
        lease_lost_ = std::move(callback);
        return kj::Promise<void>(kj::READY_NOW);
    }));
}

Expected<LeaseStatus> ClientImpl::lease_status() {
    return on_loop("leaseStatus", [](LoopState& state) {
        return state.session.leaseStatusRequest().send().then([](auto&& response) {
            LeaseStatus out;
            out.held = response.getHeld();
            out.holder = read_text(response.getHolder());
            out.since = read_text(response.getSince());
            return out;
        });
    });
}

Status ClientImpl::subscribe_vrx_events(VrxEventCallback on_event,
                                        VrxEventEndedCallback on_ended) {
    if (!on_event) {
        return fail("subscribe_vrx_events: the event callback is empty. "
                    "unsubscribe_vrx_events is how a subscription ends");
    }
    auto done = on_loop("subscribeVrxEvents", [this, &on_event, &on_ended](LoopState& state) {
        // subscribe_transcripts' order: the old one cancelled, the generation
        // moved, and the callbacks in place BEFORE the request goes out. The
        // engine starts its replay inside the call, so the first added events
        // can arrive ahead of the answer, and a callback installed in the
        // answer's continuation would miss them.
        kj::Promise<void> ended = kj::READY_NOW;
        if (state.vrx_events.get() != nullptr) {
            ended = state.vrx_events->cancelRequest().send().ignoreResult().catch_(
                [](kj::Exception&&) {});
            state.vrx_events = nullptr;
        }
        const std::uint64_t generation = ++vrx_event_generation_;
        vrx_event_callback_ = std::move(on_event);
        vrx_event_ended_ = std::move(on_ended);
        return ended.then([this, &state, generation]() {
            auto request = state.session.subscribeVrxEventsRequest();
            request.setReceiver(schema::VrxEventReceiver::Client(
                kj::heap<VrxEventReceiverImpl>(*this, generation)));
            return request.send()
                .then([this, &state, generation](auto&& response) {
                    // Kept only while it is still the current subscription.
                    // An ended() that overtook this answer has already moved
                    // the generation, and holding the capability then would
                    // keep alive a subscription the engine has finished with.
                    if (generation == vrx_event_generation_) {
                        state.vrx_events = kj::heap<schema::VrxEventSubscription::Client>(
                            response.getSubscription());
                    }
                    return true;
                })
                .catch_([this, generation](kj::Exception&& failure) -> kj::Promise<bool> {
                    if (generation == vrx_event_generation_) {
                        vrx_event_callback_ = nullptr;
                        vrx_event_ended_ = nullptr;
                    }
                    return kj::Promise<bool>(kj::mv(failure));
                });
        });
    });
    if (!done) {
        return std::unexpected(done.error());
    }
    return {};
}

void ClientImpl::unsubscribe_vrx_events() {
    // No error channel, for the reason unsubscribe_spectrum gives.
    static_cast<void>(on_loop("unsubscribe_vrx_events", [this](LoopState& state) {
        ++vrx_event_generation_;
        vrx_event_callback_ = nullptr;
        vrx_event_ended_ = nullptr;
        if (state.vrx_events.get() == nullptr) {
            return kj::Promise<void>(kj::READY_NOW);
        }
        auto cancelled = state.vrx_events->cancelRequest().send().ignoreResult();
        state.vrx_events = nullptr;
        return cancelled.catch_([](kj::Exception&&) {});
    }));
}

void ClientImpl::deliver_vrx_event(std::uint64_t generation, schema::VrxEvent::Reader in) {
    if (generation != vrx_event_generation_ || !vrx_event_callback_) {
        return;
    }
    if (auto event = read_vrx_event(in)) {
        vrx_event_callback_(*event);
    }
}

void ClientImpl::deliver_vrx_event_ended(std::uint64_t generation, capnp::Text::Reader reason) {
    if (generation != vrx_event_generation_) {
        return;
    }
    // The generation moves as well as the callbacks clearing, so a
    // subscribe answer still on its way does not keep the capability; see
    // subscribe_vrx_events.
    ++vrx_event_generation_;
    VrxEventEndedCallback callable = std::move(vrx_event_ended_);
    vrx_event_callback_ = nullptr;
    vrx_event_ended_ = nullptr;
    if (state_ != nullptr) {
        state_->vrx_events = nullptr;
    }
    if (callable) {
        callable(read_text(reason));
    }
}

Expected<std::vector<DecoderInfo>> ClientImpl::decoders() {
    return on_loop("decoders", [](LoopState& state) {
        return state.session.decodersRequest().send().then([](auto&& response) {
            std::vector<DecoderInfo> out;
            for (const auto row : response.getDecoders()) {
                DecoderInfo info;
                info.name = read_text(row.getName());
                info.description = read_text(row.getDescription());
                // An input kind this build cannot name is reported as the
                // complex one rather than dropped, with the name intact: the
                // row is still a decoder that exists, and subscribing is what
                // would refuse it in words.
                info.input = row.getInput() == schema::DecoderInput::REAL_AUDIO
                                 ? DecoderInput::RealAudio
                                 : DecoderInput::ComplexBaseband;
                for (const auto mode : row.getModes()) {
                    info.modes.push_back(read_text(mode));
                }
                out.push_back(std::move(info));
            }
            return out;
        });
    });
}

Expected<VocoderPlugins> ClientImpl::vocoder_plugins() {
    return on_loop("vocoderPlugins", [](LoopState& state) {
        return state.session.vocoderPluginsRequest().send().then([](auto&& response) {
            const auto in = response.getPlugins();
            VocoderPlugins out;
            out.scanned = in.getScanned();
            out.directory = read_text(in.getDirectory());
            out.directory_present = in.getDirectoryPresent();
            out.status = read_text(in.getStatus());
            for (const auto row : in.getFiles()) {
                VocoderPluginFile file;
                file.file = read_text(row.getFile());
                file.loaded = row.getLoaded();
                file.refusal = read_text(row.getRefusal());
                file.detail = read_text(row.getDetail());
                for (const auto offer : row.getOffers()) {
                    VocoderOfferInfo info{read_text(offer.getName()), read_text(offer.getKind()),
                                          offer.getBitCount(), offer.getPcmFrames(),
                                          offer.getSampleRate(), {}};
                    for (const auto mode : offer.getModes()) {
                        info.modes.push_back(read_text(mode));
                    }
                    file.offers.push_back(std::move(info));
                }
                out.files.push_back(std::move(file));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

Expected<EnginePlugins> ClientImpl::engine_plugins() {
    return on_loop("enginePlugins", [](LoopState& state) {
        return state.session.enginePluginsRequest().send().then([](auto&& response) {
            const auto in = response.getPlugins();
            EnginePlugins out;
            out.scanned = in.getScanned();
            out.disabled = in.getDisabled();
            out.directory = read_text(in.getDirectory());
            out.directory_present = in.getDirectoryPresent();
            out.status = read_text(in.getStatus());
            for (const auto row : in.getFiles()) {
                EnginePluginFile file;
                file.file = read_text(row.getFile());
                file.loaded = row.getLoaded();
                file.running = row.getRunning();
                file.refusal = read_text(row.getRefusal());
                file.detail = read_text(row.getDetail());
                file.name = read_text(row.getName());
                file.version = read_text(row.getVersion());
                out.files.push_back(std::move(file));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

// Signal decoder plugins.
namespace {

[[nodiscard]] SignalDecoderStatus read_signal_decoder_status(
    schema::SignalDecoderStatus::Reader in) {
    SignalDecoderStatus out;
    out.on = in.getOn();
    out.plugin = read_text(in.getPlugin());
    out.locked = in.getLocked();
    out.audible = in.getAudible();
    out.quality = in.getQuality();
    for (const auto row : in.getPrograms()) {
        out.programs.push_back(SignalDecoderProgram{row.getId(), read_text(row.getName())});
    }
    if (in.getHasProgram()) {
        out.program = in.getProgram();
    }
    out.station = read_text(in.getStation());
    out.slogan = read_text(in.getSlogan());
    out.title = read_text(in.getTitle());
    out.artist = read_text(in.getArtist());
    out.album = read_text(in.getAlbum());
    out.genre = read_text(in.getGenre());
    out.message = read_text(in.getMessage());
    out.note = read_text(in.getNote());
    out.fault = read_text(in.getFault());
    out.sample_rate = in.getSampleRate();
    out.blocks_dropped = in.getBlocksDropped();
    return out;
}

}  // namespace

Expected<SignalDecoderPlugins> ClientImpl::signal_decoders() {
    return on_loop("signalDecoders", [](LoopState& state) {
        return state.session.signalDecodersRequest().send().then([](auto&& response) {
            const auto in = response.getPlugins();
            SignalDecoderPlugins out;
            out.scanned = in.getScanned();
            out.directory = read_text(in.getDirectory());
            out.directory_present = in.getDirectoryPresent();
            out.status = read_text(in.getStatus());
            for (const auto row : in.getFiles()) {
                SignalDecoderFile file;
                file.file = read_text(row.getFile());
                file.loaded = row.getLoaded();
                file.refusal = read_text(row.getRefusal());
                file.detail = read_text(row.getDetail());
                file.name = read_text(row.getName());
                file.version = read_text(row.getVersion());
                for (const auto mode : row.getModes()) {
                    file.modes.push_back(read_text(mode));
                }
                file.bandwidth_hz = row.getBandwidthHz();
                file.min_sample_rate = row.getMinSampleRate();
                file.preferred_sample_rate = row.getPreferredSampleRate();
                file.max_sample_rate = row.getMaxSampleRate();
                out.files.push_back(std::move(file));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

Expected<SignalDecoderStatus> ClientImpl::set_signal_decoder(std::uint64_t vrx, bool on,
                                                             const std::string& plugin) {
    return on_loop("setSignalDecoder", [vrx, on, plugin](LoopState& state) {
        auto request = state.session.setSignalDecoderRequest();
        request.setVrx(vrx);
        request.setOn(on);
        request.setPlugin(plugin.c_str());
        return request.send().then(
            [](auto&& response) { return read_signal_decoder_status(response.getStatus()); });
    }, kSlowCallDeadline);
}

Status ClientImpl::select_signal_program(std::uint64_t vrx, std::uint32_t program) {
    return on_loop("selectSignalProgram", [vrx, program](LoopState& state) {
        auto request = state.session.selectSignalProgramRequest();
        request.setVrx(vrx);
        request.setProgram(program);
        return request.send().ignoreResult();
    });
}

Expected<SignalDecoderStatus> ClientImpl::signal_decoder_status(std::uint64_t vrx) {
    return on_loop("signalDecoderStatus", [vrx](LoopState& state) {
        auto request = state.session.signalDecoderStatusRequest();
        request.setVrx(vrx);
        return request.send().then(
            [](auto&& response) { return read_signal_decoder_status(response.getStatus()); });
    });
}

// P25 trunk following.
namespace {

void write_trunk_rules(schema::TrunkRules::Builder out, const TrunkRuleSet& rules) {
    auto allow = out.initAllow(static_cast<unsigned>(rules.allow.size()));
    for (std::size_t i = 0; i < rules.allow.size(); ++i) {
        allow.set(static_cast<unsigned>(i), rules.allow[i]);
    }
    auto deny = out.initDeny(static_cast<unsigned>(rules.deny.size()));
    for (std::size_t i = 0; i < rules.deny.size(); ++i) {
        deny.set(static_cast<unsigned>(i), rules.deny[i]);
    }
    auto prio = out.initPriorities(static_cast<unsigned>(rules.priorities.size()));
    for (std::size_t i = 0; i < rules.priorities.size(); ++i) {
        prio[static_cast<unsigned>(i)].setTalkgroup(rules.priorities[i].talkgroup);
        prio[static_cast<unsigned>(i)].setPriority(rules.priorities[i].priority);
    }
}

TrunkRuleSet read_trunk_rules(schema::TrunkRules::Reader in) {
    TrunkRuleSet out;
    for (const std::uint32_t tg : in.getAllow()) {
        out.allow.push_back(tg);
    }
    for (const std::uint32_t tg : in.getDeny()) {
        out.deny.push_back(tg);
    }
    for (const auto row : in.getPriorities()) {
        out.priorities.push_back({row.getTalkgroup(), row.getPriority()});
    }
    return out;
}

}  // namespace

Status ClientImpl::set_trunk_follow(std::uint64_t vrx, bool on, std::uint32_t max_followers) {
    return on_loop("set_trunk_follow", [vrx, on, max_followers](LoopState& state) {
        auto request = state.session.setTrunkFollowRequest();
        request.setVrx(vrx);
        request.setOn(on);
        request.setMaxFollowers(max_followers);
        return request.send().ignoreResult();
    });
}

Status ClientImpl::set_trunk_rules(const TrunkRuleSet& rules) {
    return on_loop("set_trunk_rules", [rules](LoopState& state) {
        auto request = state.session.setTrunkRulesRequest();
        write_trunk_rules(request.initRules(), rules);
        return request.send().ignoreResult();
    });
}

Expected<TrunkStatusInfo> ClientImpl::trunk_status() {
    return on_loop("trunkStatus", [](LoopState& state) {
        return state.session.trunkStatusRequest().send().then([](auto&& response) {
            const auto in = response.getStatus();
            TrunkStatusInfo out;
            out.enabled = in.getEnabled();
            out.control_vrx = in.getControlVrx();
            out.max_followers = in.getMaxFollowers();
            out.tsbks = in.getTsbks();
            out.grants = in.getGrants();
            out.revision = in.getRevision();
            out.rules = read_trunk_rules(in.getRules());
            out.note = read_text(in.getNote());
            for (const auto row : in.getCalls()) {
                TrunkCallInfo call;
                call.id = row.getId();
                call.talkgroup = row.getTalkgroup();
                if (row.getHasSource()) {
                    call.source = row.getSource();
                }
                call.frequency_hz = row.getFrequency();
                call.start_ns = row.getStartNs();
                call.end_ns = row.getEndNs();
                call.active = row.getActive();
                call.encrypted = row.getEncrypted();
                call.emergency = row.getEmergency();
                call.followed = row.getFollowed();
                call.vrx = row.getVrx();
                call.skip = read_text(row.getSkip());
                call.end_reason = read_text(row.getEndReason());
                call.priority = row.getPriority();
                out.calls.push_back(std::move(call));
            }
            return out;
        });
    });
}

namespace {

// Unset goes as the schema's default, which passes everything.
void write_capture_query(schema::CaptureQuery::Builder out, const CaptureQuery& query) {
    constexpr std::int64_t lowest = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t highest = std::numeric_limits<std::int64_t>::max();
    out.setFromNs(query.from_ns.value_or(lowest));
    out.setToNs(query.to_ns.value_or(highest));
    out.setFreqLow(query.freq_low_hz.value_or(lowest));
    out.setFreqHigh(query.freq_high_hz.value_or(highest));
    out.setMinConfidence(query.min_confidence);
    out.setHasMinSnr(query.min_snr_db.has_value());
    out.setMinSnrDb(query.min_snr_db.value_or(0.0));
    out.setMinDurationNs(query.min_duration_ns);
    out.setFamily(query.family.c_str());
    out.setGenerator(query.generator.c_str());
    out.setLimit(query.limit);
    out.setDecoder(query.decoder.c_str());
    auto decoded = out.initDecoded(static_cast<unsigned>(query.decoded.size()));
    for (std::size_t i = 0; i < query.decoded.size(); ++i) {
        decoded[static_cast<unsigned>(i)].setKey(query.decoded[i].first.c_str());
        decoded[static_cast<unsigned>(i)].setValue(query.decoded[i].second.c_str());
    }
}

}  // namespace

Expected<CaptureCatalog> ClientImpl::capture_catalog(std::optional<std::int64_t> from_ns,
                                                     std::optional<std::int64_t> to_ns) {
    return on_loop("captureCatalog", [from_ns, to_ns](LoopState& state) {
        auto request = state.session.captureCatalogRequest();
        request.setFromNs(from_ns.value_or(std::numeric_limits<std::int64_t>::min()));
        request.setToNs(to_ns.value_or(std::numeric_limits<std::int64_t>::max()));
        return request.send().then([](auto&& response) {
            const auto in = response.getCatalog();
            CaptureCatalog out;
            for (const auto row : in.getSegments()) {
                CaptureSegment segment;
                segment.start_ns = row.getStartNs();
                segment.duration_ns = row.getDurationNs();
                segment.center_hz = row.getCenter();
                segment.sample_rate = row.getSampleRate();
                segment.format = read_text(row.getFormat());
                segment.bytes = row.getBytes();
                segment.close_reason = read_text(row.getCloseReason());
                segment.annotations = row.getAnnotations();
                segment.stream_epoch = row.getStreamEpoch();
                segment.first_index = row.getFirstIndex();
                segment.sample_count = row.getSampleCount();
                out.segments.push_back(std::move(segment));
            }
            for (const auto row : in.getGaps()) {
                out.gaps.push_back(CaptureGap{row.getStreamEpoch(), row.getFromNs(),
                                              row.getToNs(), row.getSamples()});
            }
            out.captured_ns = in.getCapturedNs();
            out.bytes = in.getBytes();
            out.root_bytes = in.getRootBytes();
            out.in_progress = in.getInProgress();
            out.orphaned = in.getOrphaned();
            for (const auto line : in.getProblems()) {
                out.problems.push_back(read_text(line));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

Expected<CaptureSearchResult> ClientImpl::capture_search(const CaptureQuery& query) {
    return on_loop("captureSearch", [query](LoopState& state) {
        auto request = state.session.captureSearchRequest();
        write_capture_query(request.initQuery(), query);
        return request.send().then([](auto&& response) {
            const auto in = response.getResult();
            CaptureSearchResult out;
            out.hits.reserve(in.getHits().size());
            for (const auto row : in.getHits()) {
                CaptureHit hit;
                hit.start_ns = row.getStartNs();
                hit.end_ns = row.getEndNs();
                hit.freq_lower_hz = row.getFreqLower();
                hit.freq_upper_hz = row.getFreqUpper();
                hit.confidence = row.getConfidence();
                hit.snr_db = row.getSnrDb();
                hit.peak_db = row.getPeakDb();
                hit.family = read_text(row.getFamily());
                hit.generator = read_text(row.getGenerator());
                hit.track_id = row.getTrackId();
                hit.replay_uri = read_text(row.getReplayUri());
                hit.decoder = read_text(row.getDecoder());
                for (const auto term : row.getDecoded()) {
                    hit.decoded.emplace_back(read_text(term.getKey()),
                                             read_text(term.getValue()));
                }
                out.hits.push_back(std::move(hit));
            }
            out.matched = in.getMatched();
            for (const auto line : in.getSkipped()) {
                out.skipped.push_back(read_text(line));
            }
            return out;
        });
    }, kSlowCallDeadline);
}

Expected<std::vector<CaptureBucket>> ClientImpl::capture_occupancy(
    const CaptureOccupancyRequest& wanted) {
    return on_loop("captureOccupancy", [wanted](LoopState& state) {
        auto request = state.session.captureOccupancyRequest();
        auto out = request.initRequest();
        out.setFromNs(wanted.from_ns);
        out.setToNs(wanted.to_ns);
        out.setBucketNs(wanted.bucket_ns);
        out.setFreqLow(wanted.freq_low_hz);
        out.setFreqHigh(wanted.freq_high_hz);
        write_capture_query(out.initFilter(), wanted.filter);
        return request.send().then([](auto&& response) {
            std::vector<CaptureBucket> buckets;
            buckets.reserve(response.getBuckets().size());
            for (const auto row : response.getBuckets()) {
                buckets.push_back(CaptureBucket{row.getStartNs(), row.getEndNs(),
                                                row.getOccupied(), row.getCaptured(),
                                                row.getHits()});
            }
            return buckets;
        });
    }, kSlowCallDeadline);
}

void ClientImpl::forget_decoded(const DecodedKey& key) {
    decoded_callbacks_.erase(key);
    decoded_ended_.erase(key);
    decoded_images_.erase(key);

    // The capability too, which is the half forget_audio's note says used to
    // be left behind for audio.
    if (state_ != nullptr) {
        state_->decodeds.erase(key);
    }
}

kj::Promise<void> ClientImpl::end_decoded(LoopState& state, const DecodedKey& key) {
    auto found = state.decodeds.find(key);
    if (found == state.decodeds.end()) {
        forget_decoded(key);
        return kj::READY_NOW;
    }

    // Cancel, then drop, for end_audio's ordering reason, and so that the
    // server never sends ended() for a stop this client asked for.
    auto cancelled = found->second->cancelRequest().send().ignoreResult();
    forget_decoded(key);
    return cancelled.catch_([](kj::Exception&&) {});
}

Expected<std::string> ClientImpl::subscribe_decoded(std::uint64_t vrx, std::string_view decoder,
                                                    DecodedCallback on_message,
                                                    DecodedEndedCallback on_ended,
                                                    DecodedImageCallback on_image) {
    if (!on_message) {
        return fail("subscribe_decoded: the message callback is empty. unsubscribe_decoded is "
                    "how a subscription ends");
    }

    DecodedKey key{vrx, std::string(decoder)};
    return on_loop("subscribe_decoded", [this, &key, &on_message, &on_ended,
                                         &on_image](LoopState& state) {
        // Replacing, as subscribe_audio does, and the old one is ended first
        // so a message from it cannot reach the new callback.
        return end_decoded(state, key).then([this, &state, &key, &on_message, &on_ended,
                                             &on_image]() {
            // Installed before the request goes out, because the engine may
            // call message() before it answers the subscribe.
            decoded_callbacks_[key] = std::move(on_message);
            decoded_ended_[key] = std::move(on_ended);
            if (on_image) {
                decoded_images_[key] = std::move(on_image);
            }

            auto request = state.session.subscribeDecodedRequest();
            request.setVrx(key.first);
            request.setDecoder(key.second);
            request.setReceiver(
                schema::DecodedReceiver::Client(kj::heap<DecodedReceiverImpl>(*this, key)));

            return request.send()
                .then([&state, key](auto&& response) -> std::string {
                    state.decodeds[key] = kj::heap<schema::DecodedSubscription::Client>(
                        response.getSubscription());
                    return read_text(response.getDecoderResolved());
                })
                .catch_([this, key](kj::Exception&& failure) -> kj::Promise<std::string> {
                    forget_decoded(key);
                    return kj::Promise<std::string>(kj::mv(failure));
                });
        });
    }, kSlowCallDeadline);
}

Expected<Client::WidebandSubscription> ClientImpl::subscribe_wideband_decoded(
    std::string_view decoder, std::int64_t offset_hz, DecodedCallback on_message,
    DecodedEndedCallback on_ended, DecodedImageCallback on_image) {
    if (!on_message) {
        return fail("subscribe_wideband_decoded: the message callback is empty. "
                    "unsubscribe_decoded is how a subscription ends");
    }
    // A key of this client's own, from a range no receiver id reaches, so the
    // subscription sits in the same tables as a receiver's and the same
    // unsubscribe and stats calls find it.
    const std::uint64_t local = 0xF000'0000ULL + next_wideband_key_.fetch_add(1);
    DecodedKey key{local, std::string(decoder)};
    return on_loop("subscribe_wideband_decoded", [this, &key, offset_hz, &on_message,
                                                  &on_ended, &on_image](LoopState& state) {
        decoded_callbacks_[key] = std::move(on_message);
        decoded_ended_[key] = std::move(on_ended);
        if (on_image) {
            decoded_images_[key] = std::move(on_image);
        }
        auto request = state.session.subscribeWidebandDecodedRequest();
        request.setDecoder(key.second);
        request.setOffsetHz(offset_hz);
        request.setReceiver(
            schema::DecodedReceiver::Client(kj::heap<DecodedReceiverImpl>(*this, key)));
        return request.send()
            .then([&state, key](auto&& response) -> WidebandSubscription {
                state.decodeds[key] =
                    kj::heap<schema::DecodedSubscription::Client>(response.getSubscription());
                return WidebandSubscription{key.first, response.getRateGranted(),
                                            response.getTap()};
            })
            .catch_([this, key](kj::Exception&& failure)
                        -> kj::Promise<WidebandSubscription> {
                forget_decoded(key);
                return kj::Promise<WidebandSubscription>(kj::mv(failure));
            });
    }, kSlowCallDeadline);
}

void ClientImpl::unsubscribe_decoded(std::uint64_t vrx, std::string_view decoder) {
    // No error channel, for the reason unsubscribe_spectrum gives.
    const DecodedKey key{vrx, std::string(decoder)};
    static_cast<void>(on_loop("unsubscribe_decoded", [this, &key](LoopState& state) {
        return end_decoded(state, key);
    }));
}

Expected<DecodedStats> ClientImpl::decoded_stats(std::uint64_t vrx, std::string_view decoder) {
    const DecodedKey key{vrx, std::string(decoder)};
    return on_loop("decoded_stats", [&key](LoopState& state) -> kj::Promise<DecodedStats> {
        auto found = state.decodeds.find(key);
        if (found == state.decodeds.end()) {
            kj::throwFatalException(KJ_EXCEPTION(
                FAILED, "this client holds no decoded-message subscription under that receiver "
                        "and decoder name"));
        }
        return found->second->statsRequest().send().then(
            [](auto&& response) { return read_decoded_stats(response.getStats()); });
    });
}

void ClientImpl::deliver_decoded(const DecodedKey& key, schema::DecodedMessage::Reader in) {
    auto callback = decoded_callbacks_.find(key);
    if (callback == decoded_callbacks_.end() || !callback->second) {
        // An unsubscribe that crossed a message already on the wire.
        return;
    }
    DecodedMessage message;
    read_decoded_message(message, in);
    callback->second(message);
}

void ClientImpl::deliver_decoded_image(const DecodedKey& key,
                                       schema::DecodedImageEvent::Reader in) {
    auto callback = decoded_images_.find(key);
    if (callback == decoded_images_.end() || !callback->second) {
        return;
    }
    DecodedImageEvent event;
    event.vrx = in.getVrx();
    event.decoder = read_text(in.getDecoder());
    event.image_id = in.getImageId();
    event.dropped_before = in.getDroppedBefore();
    switch (in.which()) {
        case schema::DecodedImageEvent::OPEN: {
            const auto open = in.getOpen();
            event.kind = DecodedImageEvent::Kind::Open;
            event.width = open.getWidth();
            event.colour = open.getColour() == schema::ImageColour::RGB888 ? ImageColour::Rgb888
                                                                           : ImageColour::Gray8;
            event.line_rate_hz = open.getLineRate();
            event.mode = read_text(open.getMode());
            event.start_sample = open.getStartSample();
            event.sample_rate = open.getSampleRate();
            break;
        }
        case schema::DecodedImageEvent::ROW: {
            const auto row = in.getRow();
            event.kind = DecodedImageEvent::Kind::Row;
            event.row = row.getRow();
            const capnp::Data::Reader pixels = row.getPixels();
            event.pixels.assign(pixels.begin(), pixels.end());
            break;
        }
        case schema::DecodedImageEvent::CLOSE:
            event.kind = DecodedImageEvent::Kind::Close;
            event.complete = in.getClose().getComplete();
            break;
        default:
            // A kind this build cannot name is skipped rather than guessed.
            return;
    }
    callback->second(event);
}

void ClientImpl::deliver_decoded_ended(const DecodedKey& key, capnp::Text::Reader reason) {
    auto ended = decoded_ended_.find(key);
    if (ended == decoded_ended_.end()) {
        return;
    }

    // Copied out before the teardown, on deliver_audio_ended's reasoning.
    DecodedEndedCallback callable = ended->second;
    const std::string text = read_text(reason);
    forget_decoded(key);

    if (callable) {
        callable(text);
    }
}

void ClientImpl::unsubscribe_passband(std::uint64_t vrx) {
    // No error channel, for the reason unsubscribe_spectrum gives: the only
    // failure is a connection that has already ended the subscription.
    static_cast<void>(on_loop("unsubscribe_passband", [this, vrx](LoopState& state) {
        return end_passband(state, vrx);
    }));
}

void ClientImpl::deliver_passband(std::uint64_t vrx, schema::PassbandFrame::Reader in) {
    auto callback = passband_callbacks_.find(vrx);
    if (callback == passband_callbacks_.end() || !callback->second) {
        // An unsubscribe that crossed a frame already on the wire.
        return;
    }

    auto scratch = passband_scratch_.find(vrx);
    if (scratch == passband_scratch_.end()) {
        return;
    }

    read_passband_frame(scratch->second, in);
    callback->second(scratch->second);
}

void ClientImpl::unsubscribe_spectrum() {
    // No error channel here, and none is wanted. The only failure this could
    // report is a connection that has already died, which has already ended
    // the subscription, so there would be nothing for a caller to do with it.
    static_cast<void>(
        on_loop("unsubscribe_spectrum", [this](LoopState& state) {
            return end_subscription(state);
        }));
}

std::uint64_t ClientImpl::frames_received() const {
    return frames_received_.load(std::memory_order_relaxed);
}

std::uint64_t ClientImpl::frames_dropped() const {
    return frames_dropped_.load(std::memory_order_relaxed);
}

void ClientImpl::deliver(schema::SpectrumFrame::Reader in) {
    frames_received_.fetch_add(1, std::memory_order_relaxed);

    if (!callback_) {
        // Sent, but there is nobody to hand it to: an unsubscribe that crossed
        // a frame already on the wire. Not a drop in the sense client.h
        // counts, which is this client failing to keep up.
        return;
    }

    if (callback_active_) {
        // Unreachable, and kept as a guard rather than as a statistic.
        //
        // The callback runs inline on this thread and frame() is not answered
        // until it returns, so the engine cannot deliver a second frame while
        // the first is in the callback, and the loop thread is the only
        // thread that dispatches frame() at all. Nothing re-enters here short
        // of a callback driving the event loop itself, which it is given no
        // handle to do. tests/rpc/test_rpc_spectrum.cpp asserts
        // frames_dropped() reads zero even against a subscriber slow enough
        // to make the engine drop, and that zero is the assertion's point: a
        // client that grew a queue would make it move.
        //
        // So this is not the number a display wants, and client.h's summary
        // of it as frames the callback could not keep up with is the shape of
        // the intent rather than of the mechanism. A slow subscriber does
        // cause drops, but the engine executes them under the backpressure
        // core/rpc/server.h describes and counts them on its own side. The
        // only trace that reaches a client is SpectrumFrame::sequence, the
        // engine's own frame counter, jumping by more than the every_nth this
        // subscription asked for. ui/models/engine_link.cpp measures it from
        // there, because Client exposes no accessor to carry it and client.h
        // is a contract between two separate builds rather than somewhere to
        // grow one casually.
        frames_dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const ScopedSet<bool> active{callback_active_, true, false};

    read_spectrum_frame(scratch_, in);
    callback_(scratch_);
}

}  // namespace

Expected<std::unique_ptr<Client>> Client::connect(std::string_view address, std::uint16_t port,
                                                  std::span<const std::uint8_t> token,
                                                  LoginMode mode, std::string_view holder) {
    if (address.empty()) {
        return fail("cannot connect: no address was given");
    }
    // Before the socket, so a caller that forgot the token does not get a
    // refusal from the far end that reads like the engine's fault.
    //
    // Unauthenticated and not Unclassified, on the same ground the far end's
    // refusal sits on: a credential of the wrong shape cannot become the right
    // one by being offered again, so a supervisor that retries this writes one
    // line a second until somebody reads it.
    if (token.size() != kTokenBytes) {
        return fail(std::format(
                        "cannot connect: the token is {} bytes and it has to be exactly {}. "
                        "core/rpc/token.h reads the engine's token file into that shape",
                        token.size(), kTokenBytes),
                    ErrorCategory::Unauthenticated);
    }
    if (port == 0) {
        // ServerOptions::port defaults to zero meaning "bind whatever is
        // free", so a caller that forwards its own options here asks the OS to
        // connect to port zero and gets a message about nothing listening.
        // Server::port() reports the port actually bound.
        return fail("cannot connect: zero is not a port to connect to. A server started on an "
                    "ephemeral port reports the real one through Server::port()");
    }

    Token copied{};
    std::copy_n(token.begin(), kTokenBytes, copied.begin());

    auto client = std::make_unique<ClientImpl>();
    if (auto started =
            client->start(std::string(address), port, copied, mode, std::string(holder));
        !started) {
        return std::unexpected(started.error());
    }
    return std::unique_ptr<Client>(std::move(client));
}

namespace {
// Per thread because a scope describes what its own caller is willing to
// wait, and the Client is shared by threads that are willing to wait
// different amounts.
thread_local CallDeadline* innermost_deadline = nullptr;
}  // namespace

CallDeadline::CallDeadline(std::chrono::milliseconds deadline, bool poll)
    : deadline_(deadline), poll_(poll), outer_(innermost_deadline) {
    innermost_deadline = this;
}

CallDeadline::~CallDeadline() {
    // A timeout inside a nested scope is a timeout inside the outer one too,
    // or an outer poll scope would wait again for an engine already known to
    // be stalled.
    if (timed_out_ && outer_ != nullptr) {
        outer_->timed_out_ = true;
    }
    innermost_deadline = outer_;
}

CallDeadline* CallDeadline::current() {
    return innermost_deadline;
}

}  // namespace revenant::rpc
