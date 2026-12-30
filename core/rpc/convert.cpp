#include "core/rpc/convert.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "core/dsp/vrx_reference.h"
#include "core/rpc/plugin_voice.h"
#include "core/engine/symbol_tap.h"

namespace revenant::rpc {
namespace {

// dsp::SampleRate is Int64 and every rate in the schema is UInt32, so each
// rate written below narrows and /W4 is right to say so. Made explicit here
// rather than widened on the wire: UInt32 reaches 4.294967295 GS/s, which no
// SDR front end comes near, and core/rpc/types.h mirrors the schema, so
// widening one means widening all three.
//
// Deliberately not clamped. A saturating cast would report a rate the engine
// is not running at, and every frequency a client derives from it would then
// be wrong with nothing to say so.
[[nodiscard]] constexpr std::uint32_t to_wire_rate(dsp::SampleRate rate) {
    return static_cast<std::uint32_t>(rate);
}

// A fixed array of the decoder's characters as the bytes the schema carries.
//
// A reinterpret_cast and not a copy loop, because char and std::uint8_t have
// the same size and alignment and capnp::Data::Reader is a span. The cast is
// the one std::byte-ish aliasing the standard allows outright, and the
// alternative, std::string_view over char, is precisely what the field is
// declared Data to avoid: it invites a reader to treat Annex E code points
// as text.
template <std::size_t N>
[[nodiscard]] capnp::Data::Reader to_bytes(const std::array<char, N>& in) {
    return capnp::Data::Reader(reinterpret_cast<const kj::byte*>(in.data()), in.size());
}

// The AF lists, which are already whole hertz in the decoder and stay whole
// hertz on the wire. Nothing here divides or rounds: these are channel-plan
// frequencies the standard states as integers, which is the one class of
// frequency docs/conventions.md does not ask for a rational.
void write_frequencies(capnp::List<std::int64_t>::Builder out,
                       const std::vector<dsp::Hertz>& in) {
    for (unsigned i = 0; i < out.size(); ++i) {
        out.set(i, in[i]);
    }
}

// A name held as a std::string_view over a string literal, as capnp text.
//
// AN EMPTY VIEW IS NOT AN EMPTY LITERAL, and this is the difference that
// crashed the engine. capnp::Text::Reader(const char*, size_t) is
// kj::StringPtr's constructor, which in a build with KJ_DEBUG defined, which
// is every Debug build of this tree, reads value[size] to check the
// terminator. A default-constructed std::string_view has a null data(), so
// the check read address zero: detect::TrackLabel::name is exactly that for
// every unlabelled track, and the dev engine died with 0xC0000005 on the
// first detections poll that returned one. Release builds compile the check
// out, which is why the shipped engine never did. Found through
// revenant-engine --no-source, where the window's first open is also the
// first time its poll finds tracks, and not caused by it.
//
// Only for views of literals. A non-empty view that is not followed by a NUL
// still fails the same check, by throwing rather than by faulting, and the
// fix for that is a std::string, as end_audio_for_vrx in server.cpp says.
[[nodiscard]] capnp::Text::Reader literal_text(std::string_view name) {
    return name.empty() ? capnp::Text::Reader("") : capnp::Text::Reader(name.data(), name.size());
}

}  // namespace

schema::Demod to_schema(engine::Demod mode) {
    // A switch rather than the cast the static_asserts would allow, and it is
    // spelled out for one reason: the asserts in convert.h catch a REORDER,
    // and cannot catch a mode ADDED to engine::Demod alone. Every existing
    // assert still passes while the cast puts an ordinal on the wire that no
    // reader has a name for, and the operator finds out by listening to an
    // unintelligible recording.
    //
    // Written exhaustively with no default label, which is a build error
    // because cmake/CompilerFlags.cmake puts /w14062 in the house warning set.
    // That option is load-bearing and this comment used to claim the guard
    // came free with /W4 and /WX. It does not. Measured 2026-09-19 with MSVC
    // 19.44.35228 and this project's exact flags, an unhandled enumerator with
    // no default compiled clean and silent, and only /w14062 produced the
    // diagnostic; C4062 is off by default at /W4. It was on for this target
    // alone until the same measurement turned it on tree-wide, which is what
    // now covers core/engine/vrx.h's demod_name and the rest of the family.
    //
    // The trailing return below is not the fallback that claim was wrong
    // about. It is there because MSVC cannot prove a switch over a scoped
    // enum is exhaustive, since the underlying type can hold values that are
    // not enumerators, and without it C4715 fires. A value that reaches it is
    // one that was never a valid engine::Demod, which is undefined behaviour
    // upstream of here rather than a mode this function failed to map.
    switch (mode) {
        case engine::Demod::Raw: return schema::Demod::RAW;
        case engine::Demod::Am:  return schema::Demod::AM;
        case engine::Demod::Nfm: return schema::Demod::NFM;
        case engine::Demod::Wfm: return schema::Demod::WFM;
        case engine::Demod::Usb: return schema::Demod::USB;
        case engine::Demod::Lsb: return schema::Demod::LSB;
        case engine::Demod::Dsb: return schema::Demod::DSB;
        case engine::Demod::Cw:  return schema::Demod::CW;
        case engine::Demod::P25p1: return schema::Demod::P25P1;
        case engine::Demod::Dstar: return schema::Demod::DSTAR;
        case engine::Demod::Tetra: return schema::Demod::TETRA;
        case engine::Demod::Dmr: return schema::Demod::DMR;
        case engine::Demod::Sam: return schema::Demod::SAM;
    }
    return schema::Demod::RAW;
}

schema::TrackState to_schema(detect::TrackState state) {
    // Exhaustive with no default, for the reason the switch above gives: the
    // asserts in convert.h catch a renumbering and cannot catch a state added
    // to detect::TrackState alone, and /w14062 in the house warning set is
    // what turns that into a build error.
    //
    // Pending is mapped rather than rejected even though Detector::tracks()
    // never publishes one. A function that refused it would need an error
    // path on a value that cannot arrive, and the state it would have to
    // invent instead is exactly the one a display would then draw wrong.
    switch (state) {
        case detect::TrackState::Pending: return schema::TrackState::PENDING;
        case detect::TrackState::Live:    return schema::TrackState::LIVE;
        case detect::TrackState::Held:    return schema::TrackState::HELD;
        case detect::TrackState::Merged:  return schema::TrackState::MERGED;
    }
    // Unreachable for any value that was ever a valid TrackState. Present
    // because MSVC cannot prove a switch over a scoped enum is exhaustive,
    // the underlying type being able to hold values that are not
    // enumerators, and C4715 fires without it.
    return schema::TrackState::PENDING;
}

schema::FrontEndState to_schema(detect::FrontEndVerdict verdict) {
    // Exhaustive with no default, for the reason the switch above gives.
    switch (verdict) {
        case detect::FrontEndVerdict::Unmeasured: return schema::FrontEndState::UNMEASURED;
        case detect::FrontEndVerdict::Steady:     return schema::FrontEndState::STEADY;
        case detect::FrontEndVerdict::SpanScales: return schema::FrontEndState::SPAN_SCALES;
        case detect::FrontEndVerdict::FloorFollowsSignal:
            return schema::FrontEndState::FLOOR_FOLLOWS_SIGNAL;
    }
    // Unreachable, and present for the C4715 reason to_schema(TrackState)
    // states. Unmeasured rather than any of the others: a value nobody
    // enumerated is not a measurement.
    return schema::FrontEndState::UNMEASURED;
}

schema::RdsRegion to_schema(decode::Region region) {
    // Exhaustive with no default, for the reason the two switches above
    // give. A third region added to decode::Region alone would otherwise
    // reach the wire as an ordinal no reader has a name for, and the reader
    // that matters is the one deciding which PTY table to draw.
    switch (region) {
        case decode::Region::kRds:  return schema::RdsRegion::RDS;
        case decode::Region::kRbds: return schema::RdsRegion::RBDS;
    }
    return schema::RdsRegion::RDS;
}

schema::RdsLock to_schema(decode::RdsLock lock) {
    switch (lock) {
        case decode::RdsLock::Unlocked:  return schema::RdsLock::UNLOCKED;
        case decode::RdsLock::Acquiring: return schema::RdsLock::ACQUIRING;
        case decode::RdsLock::Locked:    return schema::RdsLock::LOCKED;
    }
    return schema::RdsLock::UNLOCKED;
}

schema::RdsSync to_schema(decode::SyncState sync) {
    switch (sync) {
        case decode::SyncState::kHunting: return schema::RdsSync::HUNTING;
        case decode::SyncState::kPreSync: return schema::RdsSync::PRE_SYNC;
        case decode::SyncState::kSynced:  return schema::RdsSync::SYNCED;
    }
    return schema::RdsSync::HUNTING;
}

schema::RetuneCause to_schema(engine::RetuneCause cause) {
    // A switch and not an ordinal cast, because the schema has unknown at
    // zero and the engine has no such value, so the two are one apart.
    switch (cause) {
        case engine::RetuneCause::OutsideSpan:  return schema::RetuneCause::OUTSIDE_SPAN;
        case engine::RetuneCause::Unplaceable:  return schema::RetuneCause::UNPLACEABLE;
        case engine::RetuneCause::ShapeChanged: return schema::RetuneCause::SHAPE_CHANGED;
    }
    // Unreachable, and unknown rather than any cause: a value nobody
    // enumerated is not a cause a client should act on.
    return schema::RetuneCause::UNKNOWN;
}

Expected<decode::Region> from_schema(schema::RdsRegion region) {
    const auto ordinal = static_cast<std::uint16_t>(region);
    if (ordinal > static_cast<std::uint16_t>(decode::Region::kRbds)) {
        return fail(std::format(
            "RDS region ordinal {} is not one this engine knows; the caller was built "
            "against a newer schema",
            ordinal));
    }
    return static_cast<decode::Region>(ordinal);
}

Expected<engine::Demod> from_schema(schema::Demod mode) {
    const auto ordinal = static_cast<std::uint16_t>(mode);
    if (ordinal > static_cast<std::uint16_t>(engine::Demod::Sam)) {
        return fail(std::format(
            "demodulator ordinal {} is not one this engine knows; the caller was built "
            "against a newer schema",
            ordinal));
    }
    return static_cast<engine::Demod>(ordinal);
}

namespace {

// What a truncated passband does to this mode, for the modes where it breaks
// the output rather than narrowing it, and nothing for the rest.
//
// PER MODE, because the reason differs. This used to be one sentence about a
// discriminator attached to every mode engine::clamp_breaks_demodulator
// names, which was true when that meant NFM and WFM. The digital voice modes
// joined the predicate with their fine stage on 2026-09-22, and TETRA is not
// discriminated at all: it is pi/4-DQPSK read through a root raised cosine
// matched filter, and what a clamp costs it is intersymbol interference.
// Exhaustive with no default, so a twelfth mode has to say something here.
[[nodiscard]] std::string_view clamp_consequence(engine::Demod mode) {
    switch (mode) {
        case engine::Demod::Nfm:
        case engine::Demod::Wfm:
            return "the discriminator recovers the instantaneous frequency of whatever reaches "
                   "it, so what comes out is the wrong audio rather than less of the right "
                   "audio";
        case engine::Demod::P25p1:
        case engine::Demod::Dstar:
        case engine::Demod::Dmr:
            return "core/decode discriminates it to recover the symbols, so a cut sideband "
                   "moves the symbol levels rather than lowering them, and the decoder reads "
                   "wrong symbols from a carrier the waterfall shows as clean";
        case engine::Demod::Tetra:
            return "its receive filter is matched to the whole root raised cosine channel, so "
                   "cutting into it spreads every symbol into its neighbours, and the decoder "
                   "reads that intersymbol interference as bit errors on a carrier the "
                   "waterfall shows as clean";
        case engine::Demod::Raw:
        case engine::Demod::Am:
        case engine::Demod::Usb:
        case engine::Demod::Lsb:
        case engine::Demod::Dsb:
        case engine::Demod::Cw:
        case engine::Demod::Sam:
            return {};
    }
    return {};
}

// The sentence VrxPlacement::clampReason carries, or nothing.
//
// Built from the request and the grant together, which is why this is here
// and not in core/engine: the engine struct holds the grant, VrxParams holds
// the request, and neither alone can say by how much. It is composed once
// per vrxStatus call, which is a poll rather than the sample path.
[[nodiscard]] std::string clamp_sentence(const engine::VrxPlacement& placement,
                                         const engine::VrxParams& request) {
    if (!placement.bandwidth_clamped) {
        return {};
    }

    const std::int64_t got = placement.granted_high - placement.granted_low;
    const dsp::Hertz room = dsp::max_channel_bandwidth(placement);

    // The same expansion engine::place ran, so the numbers compared here are
    // the ones it compared. It resolved for this same request a moment ago,
    // so a failure is not reachable through vrxStatus; saying what is known
    // is still better than saying nothing.
    auto asked = dsp::resolve_passband(request);
    if (!asked) {
        return std::format(
            "this receiver's passband was fitted to one grid channel and came back as {} to "
            "{} Hz from its centre, {} Hz wide",
            placement.granted_low, placement.granted_high, got);
    }

    const std::int64_t wanted = asked->width();
    std::string out = std::format(
        "this receiver asked for {} Hz of passband, {} to {} Hz from its centre, and one "
        "channel of this grid could carry {} Hz of it, {} to {}",
        wanted, asked->low, asked->high, got, placement.granted_low, placement.granted_high);

    if (wanted > 0 && got < wanted) {
        out += std::format(", which is {} percent of what was asked for",
                           (100 * got) / wanted);
        // engine::clamp_breaks_demodulator, which used to be a copy here.
        // engine::place reads the same predicate to decide which clamps it
        // refuses outright, and two copies of that would be two policies:
        // this sentence would keep describing a receiver the engine had
        // already declined to build, or stop describing one it still does.
        if (engine::clamp_breaks_demodulator(request.demod)) {
            out += std::format(
                ". A {} receiver on a truncated passband is not a narrower version of the "
                "same receiver: {}",
                engine::demod_name(request.demod), clamp_consequence(request.demod));
        }
    }

    out += std::format(
        ". The widest a receiver placed here can be is {} Hz, which is a property of the "
        "channel grid rather than of this receiver: the grid is sized when the source is "
        "opened, so widening it is revenant-engine's --channels and nothing this session "
        "can set",
        room);
    return out;
}

}  // namespace

void write_rational(schema::Rational::Builder out, std::int64_t numerator,
                    std::int64_t denominator) {
    out.setNumerator(numerator);
    // Never zero on the wire. A reader dividing by it would get a NaN
    // frequency that shows up as a blank axis label three layers away.
    out.setDenominator(denominator == 0 ? 1 : denominator);
}

void write_device(schema::DeviceInfo::Builder out, const gpu::DeviceInfo& in) {
    out.setIndex(in.index);
    out.setName(in.name);
    out.setVendor(in.vendor_name());
    out.setDiscrete(in.type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
    out.setApiVersion(in.api_version);
    out.setDriverVersion(in.driver_version);
}

// An enum written by name rather than by cast, on the same ground convert.h
// gives for every other ordinal in this file: a static_assert pins the two
// enumerations together and a switch means a value added to one of them without
// the other fails to compile rather than crossing the wire as a number the far
// side reads as something else.
[[nodiscard]] schema::SampleFormat to_schema(source::SampleFormat in) {
    switch (in) {
        case source::SampleFormat::Cu8:
            return schema::SampleFormat::CU8;
        case source::SampleFormat::Cs8:
            return schema::SampleFormat::CS8;
        case source::SampleFormat::Cs16:
            return schema::SampleFormat::CS16;
        case source::SampleFormat::Cf32:
            return schema::SampleFormat::CF32;
        case source::SampleFormat::Cs24:
            return schema::SampleFormat::CS24;
    }
    return schema::SampleFormat::CF32;
}

[[nodiscard]] schema::FlowControl to_schema(source::FlowControl in) {
    switch (in) {
        case source::FlowControl::Paced:
            return schema::FlowControl::PACED;
        case source::FlowControl::Demand:
            return schema::FlowControl::DEMAND;
    }
    return schema::FlowControl::DEMAND;
}

void write_source_descriptor(schema::SourceDescriptor::Builder out,
                             const source::SourceCapabilities& in) {
    out.setUri(in.uri);
    out.setBackend(in.backend);
    out.setDisplayName(in.display_name);
    out.setUnavailable(in.unavailable);

    auto notes = out.initNotes(static_cast<std::uint32_t>(in.notes.size()));
    for (std::uint32_t i = 0; i < notes.size(); ++i) {
        notes.set(i, in.notes[i]);
    }

    // A RANGE WHOSE HIGH IS BELOW ITS LOW IS DROPPED RATHER THAN CARRIED, which
    // is the same filter Engine::source_tuning applies for the same reason: a
    // backend that could not describe its tuner leaves an empty or inverted
    // entry rather than guessing, and librtlsdr has no driver for a tuner it did
    // not recognise, so nothing on such a dongle can be tuned at all. Carrying
    // the inverted pair would offer a client a control that refuses everything.
    std::uint32_t usable = 0;
    for (const source::TuneRange& range : in.tune_ranges) {
        if (range.high >= range.low) {
            ++usable;
        }
    }
    auto ranges = out.initTuneRanges(usable);
    std::uint32_t at = 0;
    for (const source::TuneRange& range : in.tune_ranges) {
        if (range.high < range.low) {
            continue;
        }
        auto one = ranges[at++];
        one.setLowHz(range.low);
        one.setHighHz(range.high);
        one.setStepHz(range.step);
    }

    auto rates = out.initSampleRates(static_cast<std::uint32_t>(in.sample_rates.size()));
    for (std::uint32_t i = 0; i < rates.size(); ++i) {
        rates.set(i, to_wire_rate(in.sample_rates[i]));
    }
    out.setMinRate(to_wire_rate(in.min_rate));
    out.setMaxRate(to_wire_rate(in.max_rate));

    out.setNativeFormat(to_schema(in.native_format));
    out.setBitsPerComponent(in.bits_per_component);

    auto stages = out.initGainStages(static_cast<std::uint32_t>(in.gain_stages.size()));
    for (std::uint32_t i = 0; i < stages.size(); ++i) {
        const source::GainStage& stage = in.gain_stages[i];
        auto one = stages[i];
        one.setName(stage.name);
        one.setMinDb(stage.min_db);
        one.setMaxDb(stage.max_db);
        one.setHasAuto(stage.has_auto);
        one.setInForceKnown(stage.in_force_db.has_value());
        one.setInForceDb(stage.in_force_db.value_or(0.0));
        one.setInForceAuto(stage.in_force_auto);

        auto steps = one.initStepsDb(static_cast<std::uint32_t>(stage.steps_db.size()));
        for (std::uint32_t step = 0; step < steps.size(); ++step) {
            steps.set(step, stage.steps_db[step]);
        }
    }

    out.setFlow(to_schema(in.flow));
    out.setSeekable(in.seekable);
    out.setLengthSamples(in.length_samples);
    out.setSerial(in.serial);
    out.setDirectSamplingAvailable(in.direct_sampling_available);
    out.setDirectSampling(static_cast<schema::DirectSamplingMode>(in.direct_sampling_mode));
    out.setUpconverter(in.upconverter);
    out.setOffsetTuningAvailable(in.offset_tuning_available);
}

source::DeviceCalibration read_calibration_settings(schema::CalibrationSettings::Reader in) {
    source::DeviceCalibration out;
    out.correction_ppb = in.getCorrectionPpb();
    out.dc_removal = in.getDcRemoval();
    out.iq_correction = in.getIqCorrection();
    return out;
}

void write_calibration(schema::Calibration::Builder out, const engine::CalibrationState& in) {
    out.setOpen(in.open);
    out.setKey(in.key);
    auto settings = out.initSettings();
    settings.setCorrectionPpb(in.settings.correction_ppb);
    settings.setDcRemoval(in.settings.dc_removal);
    settings.setIqCorrection(in.settings.iq_correction);
    out.setCorrectionApplied(in.correction_applied);
    out.setPersisted(in.persisted);
    out.setNote(in.note);
    out.setDeviceCenterHz(in.device_center);

    const dsp::FrontEndEstimate& estimate = in.front_end.estimate;
    out.setMeasured(estimate.measured);
    out.setBlocksMeasured(in.front_end.blocks_measured);
    if (estimate.measured) {
        out.setDcDbfs(estimate.dc_dbfs());
        out.setGainErrorDb(estimate.gain_error_db());
        out.setPhaseErrorDeg(estimate.phase_error_deg());
        out.setImageRejectionDb(estimate.image_rejection_db());
        out.setIqPlausible(estimate.iq_plausible);
    } else {
        out.setDcDbfs(-300.0);
    }
}

void write_grid(schema::GridParams::Builder out, const dsp::GridParams& in) {
    out.setChannels(in.channels);
    out.setTapsPerBranch(in.taps_per_branch);
    out.setDecimation(in.decimation);
}

void write_spectrum_geometry(schema::SpectrumGeometry::Builder out,
                             const engine::SpectrumGeometry& in) {
    out.setTransform(in.transform);
    out.setBinsPerChannel(in.bins_per_channel);
    out.setChannels(in.channels);
    out.setBins(in.bins);
    write_rational(out.initBinWidth(), in.bin_width_numerator, in.bin_width_denominator);
    write_rational(out.initBinZero(), in.bin_zero_numerator, in.bin_zero_denominator);
}

void write_engine_info(schema::EngineInfo::Builder out, const engine::EngineInfo& in,
                       const engine::SourcePacing& pacing) {
    write_device(out.initDevice(), in.device);
    write_grid(out.initGrid(), in.grid);
    out.setSourceRate(to_wire_rate(in.source_rate));
    out.setChannelRate(to_wire_rate(in.channel_rate));
    out.setChannelSpacing(in.channel_spacing);
    write_spectrum_geometry(out.initSpectrum(), in.spectrum);
    out.setSourceCenter(in.source_center);
    out.setRingSamples(in.ring.capacity_samples);
    out.setRingSeconds(in.ring.seconds_retained);
    out.setRingClamped(in.ring.clamped);
    out.setRingClampReason(in.ring.clamp_reason);
    out.setRealtimeFactor(pacing.realtime_factor);
    out.setSourcePacedBy(pacing.paced_by);
    out.setSourceEpoch(in.source_epoch);
    out.setRealtimeWindowSeconds(pacing.window_seconds);
}

// The casts in write_source_stats and write_source_descriptor rest on these.
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::OFF) ==
              static_cast<std::uint16_t>(source::DirectSamplingMode::Off));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::I_BRANCH) ==
              static_cast<std::uint16_t>(source::DirectSamplingMode::IBranch));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::Q_BRANCH) ==
              static_cast<std::uint16_t>(source::DirectSamplingMode::QBranch));
static_assert(static_cast<std::uint16_t>(schema::DirectSamplingMode::AUTO) ==
              static_cast<std::uint16_t>(source::DirectSamplingMode::Auto));
static_assert(static_cast<std::uint16_t>(source::DirectSampling::QBranch) ==
              static_cast<std::uint16_t>(source::DirectSamplingMode::QBranch));

void write_source_stats(schema::SourceStats::Builder out, const source::SourceStats& in,
                        const detect::FrontEndObservation& front_end,
                        const engine::GraphConditions& conditions) {
    out.setBlocksDelivered(in.blocks_delivered);
    out.setSamplesDelivered(in.samples_delivered);
    out.setOverrunEvents(in.overrun_events);
    out.setSamplesLost(in.samples_lost);
    out.setLastLossIndex(in.last_loss_index);
    out.setWriteIndex(in.write_index);
    out.setFrontEnd(to_schema(front_end.verdict));
    out.setFrontEndSlope(front_end.slope);
    out.setFrontEndFloorLiftDb(front_end.floor_lift_db);

    // The graph's two, on the source's message because that is the one this
    // wire already polls once a second and neither is worth a call of its own.
    // engine::GraphConditions is where the argument lives for why they are not
    // fields on source::SourceStats.
    out.setVrxRetuneRefusals(conditions.vrx_retune_refusals);
    out.setFrameStalls(conditions.frame_stalls);
    out.setImpulseExcision(conditions.impulse_excision.on);
    out.setExcisionExamined(conditions.impulse_excision.samples_examined);
    out.setExcisedSamples(conditions.impulse_excision.samples_excised);
    out.setExcisionEvents(conditions.impulse_excision.events);
    out.setExcisionSpared(conditions.impulse_excision.spared);
    const engine::CombCancelStatus& comb = conditions.comb_cancel;
    out.setCombCancel(comb.on);
    out.setCombLock(static_cast<std::uint8_t>(comb.status.lock));
    out.setCombLines(comb.status.lines_cancelled);
    out.setCombSuppressionDb(comb.status.suppression_db);
    out.setCombSpacingHz(comb.status.comb.spacing_hz);
    out.setCombOffsetHz(comb.status.comb.offset_hz);
    out.setCombDriftHzPerS(comb.status.spacing_drift_hz_per_s);
    out.setCombLinesFound(comb.status.comb.lines_found);
    out.setDirectSampling(static_cast<schema::DirectSamplingMode>(in.direct_sampling));
}

void write_vrx_params(schema::VrxParams::Builder out, const engine::VrxParams& in) {
    out.setCenter(in.center);
    out.setBandwidth(in.bandwidth);
    out.setDemod(to_schema(in.demod));
    out.setAudioRate(to_wire_rate(in.audio_rate));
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
    // All four, entry 0 from the single notch fields that an older peer
    // reads instead of the list.
    auto notches = out.initNotches(static_cast<unsigned>(engine::kMaxVrxNotches));
    notches[0].setEnabled(in.notch_enabled);
    notches[0].setHz(in.notch_hz);
    notches[0].setDepthDb(in.notch_depth_db);
    notches[0].setWidthHz(in.notch_width_hz);
    for (unsigned i = 1; i < notches.size(); ++i) {
        notches[i].setEnabled(in.notches[i].enabled);
        notches[i].setHz(in.notches[i].hz);
        notches[i].setDepthDb(in.notches[i].depth_db);
        notches[i].setWidthHz(in.notches[i].width_hz);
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

void write_vrx_placement(schema::VrxPlacement::Builder out, const engine::VrxPlacement& in,
                         const engine::VrxParams& request) {
    out.setChannel(in.channel);
    write_rational(out.initChannelCentre(), in.channel_centre.numerator,
                   in.channel_centre.denominator);
    write_rational(out.initResidual(), in.residual_numerator, in.residual_denominator);
    out.setChannelRate(to_wire_rate(in.channel_rate));
    out.setBandwidthClamped(in.bandwidth_clamped);
    out.setGrantedLow(in.granted_low);
    out.setGrantedHigh(in.granted_high);
    out.setClampReason(clamp_sentence(in, request));
}

void write_vrx_status(schema::VrxStatus::Builder out, const engine::VrxStatus& in) {
    out.setId(in.id.value);
    write_vrx_params(out.initParams(), in.params);

    // The params as given, which is what the clamp sentence has to compare
    // the grant against. VrxStatus hands back the request verbatim, so this
    // is the request and not a reading of the result.
    write_vrx_placement(out.initPlacement(), in.placement, in.params);
    out.setDemodRate(to_wire_rate(in.demod_rate));
    out.setResolvedAudioRate(to_wire_rate(in.resolved_audio_rate));
    out.setLevelDbfs(in.level_dbfs);
    out.setSquelchOpen(in.squelch_open);
    out.setAudioSamples(in.audio_samples);
    out.setAudioDropped(in.audio_dropped);

    // The pair a client reads as a dropout, which no other field on this
    // message carries: the frames between a re-anchor's two cursors were
    // never produced, so audioSamples cannot show them and audioDropped
    // counts something else.
    out.setReanchors(in.reanchors);
    out.setReanchorFramesSkipped(in.reanchor_frames_skipped);
}

void write_spectrum_frame(schema::SpectrumFrame::Builder out,
                          const engine::SpectrumFrame& in) {
    auto bins = out.initPowerDb(static_cast<unsigned>(in.power_db.size()));
    for (unsigned i = 0; i < bins.size(); ++i) {
        bins.set(i, in.power_db[i]);
    }
    write_spectrum_geometry(out.initGeometry(), in.geometry);
    out.setStart(in.start);
    out.setCount(in.count);
    out.setSequence(in.sequence);
    out.setFloorDb(in.floor_db);
    out.setCeilingDb(in.ceiling_db);
    out.setPercentileLowDb(in.percentile_low_db);
    out.setPercentileHighDb(in.percentile_high_db);
    out.setTimeShiftReplay(in.timeshift_replay);  // Time-shift
    out.setTimeShiftWallNs(in.timeshift_wall_ns);
}

void write_passband_geometry(schema::PassbandGeometry::Builder out,
                             const engine::PassbandGeometry& in) {
    out.setTransform(in.transform);
    out.setBins(in.bins);
    out.setRate(to_wire_rate(in.rate));
    write_rational(out.initBinWidth(), in.bin_width_numerator, in.bin_width_denominator);
    write_rational(out.initBinZero(), in.bin_zero_numerator, in.bin_zero_denominator);
}

void write_passband_frame(schema::PassbandFrame::Builder out,
                          const engine::PassbandFrame& in) {
    out.setVrx(in.vrx.value);
    auto bins = out.initPowerDb(static_cast<unsigned>(in.power_db.size()));
    for (unsigned i = 0; i < bins.size(); ++i) {
        bins.set(i, in.power_db[i]);
    }
    write_passband_geometry(out.initGeometry(), in.geometry);
    out.setStart(in.start);
    out.setCount(in.count);
    out.setSequence(in.sequence);
    out.setFloorDb(in.floor_db);
    out.setCeilingDb(in.ceiling_db);
    out.setPercentileLowDb(in.percentile_low_db);
    out.setPercentileHighDb(in.percentile_high_db);

    auto marks = out.initNotchMarks(static_cast<unsigned>(in.notch_marks.size()));
    for (unsigned i = 0; i < marks.size(); ++i) {
        marks[i].setOffsetHz(in.notch_marks[i].offset_hz);
        marks[i].setWidthHz(in.notch_marks[i].width_hz);
        marks[i].setDepthDb(in.notch_marks[i].depth_db);
        marks[i].setNotch(in.notch_marks[i].notch);
    }
    out.setNotchAudioOnly(in.notch_audio_only);

    auto carriers = out.initCarriers(static_cast<unsigned>(in.carriers.size()));
    for (unsigned i = 0; i < carriers.size(); ++i) {
        carriers[i].setOffsetHz(in.carriers[i].offset_hz);
        carriers[i].setWidthHz(in.carriers[i].width_hz);
        carriers[i].setLevelDb(in.carriers[i].level_db);
        carriers[i].setAgeSeconds(in.carriers[i].age_seconds);
    }

    if (!in.raw_power_db.empty()) {
        auto raw = out.initRawPowerDb(static_cast<unsigned>(in.raw_power_db.size()));
        for (unsigned i = 0; i < raw.size(); ++i) {
            raw.set(i, in.raw_power_db[i]);
        }
    }

    if (!in.audio_power_db.empty()) {
        auto audio = out.initAudioPowerDb(static_cast<unsigned>(in.audio_power_db.size()));
        for (unsigned i = 0; i < audio.size(); ++i) {
            audio.set(i, in.audio_power_db[i]);
        }
        out.setAudioBinHz(in.audio_bin_hz);
        auto ticks = out.initAudioNotchHz(static_cast<unsigned>(in.audio_notch_hz.size()));
        for (unsigned i = 0; i < ticks.size(); ++i) {
            ticks.set(i, in.audio_notch_hz[i]);
        }
    }

    // Constellation and eye panel (#17).
    if (in.symbols != nullptr) {
        const engine::SymbolScope& scope = *in.symbols;
        auto symbols = out.initSymbols();
        switch (scope.kind) {
            case engine::SymbolKind::Levels: symbols.setKind(schema::SymbolKind::LEVELS); break;
            case engine::SymbolKind::Constellation:
                symbols.setKind(schema::SymbolKind::CONSTELLATION);
                break;
            case engine::SymbolKind::None: symbols.setKind(schema::SymbolKind::NONE); break;
        }
        symbols.setSymbolRateHz(scope.symbol_rate_hz);
        const auto put = [](capnp::List<float>::Builder to, const std::vector<float>& from) {
            for (unsigned i = 0; i < to.size(); ++i) {
                to.set(i, from[i]);
            }
        };
        put(symbols.initPoints(static_cast<unsigned>(scope.points.size())), scope.points);
        put(symbols.initIdeal(static_cast<unsigned>(scope.ideal.size())), scope.ideal);
        put(symbols.initEye(static_cast<unsigned>(scope.eye.size())), scope.eye);
        symbols.setEyeTraceLength(scope.eye_trace_length);
        symbols.setErrorRms(scope.error_rms);
        symbols.setTimingOffset(scope.timing_offset);
        symbols.setRateErrorPpm(scope.rate_error_ppm);
    }
}

void write_detection(schema::Detection::Builder out, const detect::Track& in) {
    out.setId(in.id);
    out.setCenterHz(in.center);
    out.setBandwidthHz(in.bandwidth);
    out.setSnr2500Db(in.snr_2500_db);
    out.setConfidence(in.confidence);
    out.setMarginConfidence(in.margin_confidence);
    out.setState(to_schema(in.state));
    out.setFirstSeen(in.first_seen);
    out.setLastSeen(in.last_seen);
    out.setLastDetected(in.last_detected);
    out.setChannel(in.channel);
    out.setChannelValid(in.channel_valid);
    out.setMergedInto(in.merged_into);
    out.setConcentration(in.shape.concentration);
    out.setShapeMeasured(in.shape.measured);

    out.setSpeechConfidence(in.refinement.speech.confidence());
    out.setSpeechLooks(in.refinement.speech.looks);

    const detect::TrackLabel label = detect::label_track(in);
    auto wire = out.initLabel();
    wire.setKind(static_cast<schema::LabelKind>(static_cast<std::uint16_t>(label.kind)));
    wire.setName(literal_text(label.name));
    wire.setConfidence(label.confidence);
    wire.setMayDrive(label.may_drive);
    wire.setSymbolRateHz(label.symbol_rate_hz);
    wire.setProbes(in.probes);
    auto path = wire.initPath(static_cast<unsigned>(label.path_size));
    for (std::size_t i = 0; i < label.path_size; ++i) {
        auto step = path[static_cast<unsigned>(i)];
        step.setName(literal_text(label.path[i].name));
        step.setConfidence(label.path[i].confidence);
        step.setConfirmed(label.path[i].confirmed);
    }
    wire.setConfirmedDepth(static_cast<std::uint32_t>(label.confirmed_depth));
    wire.setHdHybrid(label.hd_hybrid);
    wire.setHdSidebandLowerDbc(label.hd_lower_dbc);
    wire.setHdSidebandUpperDbc(label.hd_upper_dbc);
}

void write_rds_bits_status(schema::RdsHealth::Builder out, const decode::RdsBitsStatus& in) {
    out.setLock(to_schema(in.lock));
    out.setQuality(in.quality);
    out.setBiphaseConsistency(in.biphase_consistency);
    out.setCarrierCoherence(in.carrier_coherence);
    out.setCarrierOffsetHz(in.carrier_offset_hz);
    out.setBitRateHz(in.bit_rate_hz);
    out.setPilotLocked(in.pilot_locked);
    out.setPilotLevel(in.pilot_level);
    out.setSamplesConsumed(in.samples_consumed);
    out.setBitsEmitted(in.bits_emitted);
    out.setReacquisitions(in.reacquisitions);
}

void write_rds_station(schema::RdsStation::Builder out, const decode::StationState& in,
                       decode::Region region) {
    out.setPi(in.pi);
    out.setPiValid(in.pi_valid);

    // Derived here rather than left to the client, because the derivation is
    // region dependent and a client with one rule shows the wrong call sign
    // on the other continent. An empty string means no call sign is
    // derivable from this PI in this region, which is a different answer
    // from "no PI yet" and piValid is what separates them.
    if (in.pi_valid) {
        if (auto call = decode::callsign_from_pi(region, in.pi); call.has_value()) {
            out.setCallSign(*call);
        }
    }

    out.setPty(in.pty);
    out.setPtyValid(in.pty_valid);

    // Both widths, always, and not only when ptyValid. A reader that checks
    // the flag gets the same answer either way, and a name computed for code
    // zero is the standard's own row for zero rather than a placeholder.
    const std::string_view short_name =
        decode::pty_name(region, in.pty, decode::PtyWidth::kShort);
    const std::string_view long_name =
        decode::pty_name(region, in.pty, decode::PtyWidth::kLong);
    out.setPtyShortName(literal_text(short_name));
    out.setPtyLongName(literal_text(long_name));

    out.setTp(in.tp);
    out.setTpValid(in.tp_valid);
    out.setTa(in.ta);
    out.setTaValid(in.ta_valid);

    out.setMusic(in.music);
    out.setMusicValid(in.music_valid);

    out.setDiStereo(in.di.stereo);
    out.setDiArtificialHead(in.di.artificial_head);
    out.setDiCompressed(in.di.compressed);
    out.setDiDynamicPty(in.di.dynamic_pty);
    out.setDiReceived(in.di.received);

    // Data and not Text for the three text fields, because they are EN 50067
    // Annex E code points. See the note on schema::RdsStation::ps: a station
    // transmitting an accented character would put invalid UTF-8 on the wire
    // through a Text field, the C++ runtime would not notice, and a Python
    // or Rust client would fail to decode it or silently replace it.
    out.setPs(to_bytes(in.ps));
    out.setPsReceived(in.ps_received);

    out.setRt(to_bytes(in.rt));
    out.setRtReceived(in.rt_received);
    out.setRtLength(static_cast<std::uint32_t>(in.rt_length));
    out.setRtAb(in.rt_ab);
    out.setRtAbValid(in.rt_ab_valid);
    out.setRtVersionB(in.rt_version_b);

    out.setPtyn(to_bytes(in.ptyn));
    out.setPtynReceived(in.ptyn_received);
    out.setPtynAb(in.ptyn_ab);
    out.setPtynAbValid(in.ptyn_ab_valid);
    out.setPtynCorrected(in.ptyn_corrected);

    auto tmc = out.initTmc();
    tmc.setAnnounced(in.tmc.announced);
    tmc.setAid(in.tmc.aid);
    tmc.setGroupType(in.tmc.group_type);
    tmc.setVersionB(in.tmc.version_b);
    tmc.setOdaMessage(in.tmc.oda_message);
    tmc.setIdentification(in.tmc.identification);
    tmc.setIdentificationValid(in.tmc.identification_valid);
    tmc.setGroups(in.tmc.groups);
    tmc.setOdaGroups(in.tmc.oda_groups);
    tmc.setIncomplete(in.tmc.incomplete);
    tmc.setEvicted(in.tmc.evicted);
    auto messages = tmc.initMessages(static_cast<unsigned>(in.tmc.messages.size()));
    for (unsigned i = 0; i < messages.size(); ++i) {
        const decode::TmcMessage& row = in.tmc.messages[i];
        messages[i].setX(row.x);
        messages[i].setY(row.y);
        messages[i].setZ(row.z);
        messages[i].setReceptions(row.receptions);
        messages[i].setCorrectedReceptions(row.corrected_receptions);
    }

    auto ews = out.initEws();
    ews.setGroups(in.ews.groups);
    ews.setGroupType(in.ews.last.group_type);
    ews.setVersionB(in.ews.last.version_b);
    ews.setBlock2Low(in.ews.last.block2_low);
    ews.setBlock3(in.ews.last.block3);
    ews.setBlock3Valid(in.ews.last.block3_valid);
    ews.setBlock4(in.ews.last.block4);
    ews.setBlock4Valid(in.ews.last.block4_valid);
    ews.setCorrected(in.ews.last.corrected);
    out.setEwsChannelIdentification(in.ews_channel_identification);
    out.setEwsChannelIdentificationValid(in.ews_channel_identification_valid);

    auto clock = out.initClock();
    clock.setMjd(in.clock.mjd);
    clock.setYear(in.clock.date.year);
    clock.setMonth(in.clock.date.month);
    clock.setDay(in.clock.date.day);
    clock.setHour(in.clock.hour);
    clock.setMinute(in.clock.minute);
    clock.setOffsetHalfHours(in.clock.offset_half_hours);
    clock.setValid(in.clock.valid);

    out.setPinDay(in.pin.day);
    out.setPinHour(in.pin.hour);
    out.setPinMinute(in.pin.minute);
    out.setPinValid(in.pin.valid);

    out.setEcc(in.ecc);
    out.setEccValid(in.ecc_valid);
    out.setEccContradictsRegion(in.ecc_contradicts_region);

    out.setLanguage(in.language);
    out.setLanguageValid(in.language_valid);

    out.setLinkageActuator(in.linkage_actuator);
    out.setLinkageActuatorValid(in.linkage_actuator_valid);

    write_frequencies(out.initAf(static_cast<unsigned>(in.af.size())), in.af);
    out.setAfAnnounced(in.af_announced);
    out.setAfRepeats(in.af_repeats);

    auto odas = out.initOda(static_cast<unsigned>(in.oda.size()));
    for (unsigned i = 0; i < odas.size(); ++i) {
        const decode::OdaAnnouncement& row = in.oda[i];
        odas[i].setGroupType(row.group_type);
        odas[i].setVersionB(row.version_b);
        odas[i].setMessage(row.message);
        odas[i].setAid(row.aid);
    }

    auto networks = out.initEon(static_cast<unsigned>(in.eon.size()));
    for (unsigned i = 0; i < networks.size(); ++i) {
        const decode::EonEntry& row = in.eon[i];
        networks[i].setPi(row.pi);
        networks[i].setPs(to_bytes(row.ps));
        networks[i].setPsReceived(row.ps_received);
        networks[i].setTp(row.tp);
        networks[i].setTa(row.ta);
        networks[i].setTaValid(row.ta_valid);
        networks[i].setPty(row.pty);
        networks[i].setPtyValid(row.pty_valid);
        networks[i].setLinkage(row.linkage);
        networks[i].setLinkageValid(row.linkage_valid);
        write_frequencies(networks[i].initAf(static_cast<unsigned>(row.af.size())), row.af);
    }
}

Expected<engine::VrxParams> read_vrx_params(schema::VrxParams::Reader in) {
    auto mode = from_schema(in.getDemod());
    if (!mode) {
        return std::unexpected(mode.error());
    }

    engine::VrxParams out;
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

    // Entry 0 is the single notch above, which stays authoritative and is
    // mirrored into the list; an older peer sends no list and leaves 1 to 3
    // off.
    const auto notches = in.getNotches();
    if (notches.size() > engine::kMaxVrxNotches) {
        return fail(std::format("{} notches asked for where at most {} run", notches.size(),
                                engine::kMaxVrxNotches));
    }
    for (std::uint32_t i = 1; i < notches.size(); ++i) {
        out.notches[i] = engine::VrxNotch{notches[i].getEnabled(), notches[i].getHz(),
                                          notches[i].getDepthDb(), notches[i].getWidthHz()};
    }
    out.notches[0] = engine::VrxNotch{out.notch_enabled, out.notch_hz, out.notch_depth_db,
                                      out.notch_width_hz};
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

void write_decoded_message(schema::DecodedMessage::Builder out, const DecodedMessage& in) {
    out.setVrx(in.vrx);
    out.setDecoder(in.decoder);
    out.setKind(in.kind);
    out.setStartSample(in.start_sample);
    out.setEndSample(in.end_sample);
    out.setSampleRate(in.sample_rate);
    out.setText(in.text);
    out.setSequence(in.sequence);
    out.setDroppedBefore(in.dropped_before);

    auto fields = out.initFields(static_cast<unsigned>(in.fields.size()));
    for (unsigned i = 0; i < fields.size(); ++i) {
        const DecodedField& field = in.fields[i];
        fields[i].setKey(field.key);
        auto value = fields[i].initValue();

        // By index and exhaustively, so a sixth alternative added to
        // DecodedValue fails to compile here rather than crossing as the
        // union's default, which is an integer zero.
        static_assert(std::variant_size_v<DecodedValue> == 5,
                      "a new DecodedValue alternative needs a case here and in client.cpp");
        switch (field.value.index()) {
            case 0: value.setInteger(std::get<0>(field.value)); break;
            case 1: value.setReal(std::get<1>(field.value)); break;
            case 2: value.setFlag(std::get<2>(field.value)); break;
            case 3: value.setText(std::get<3>(field.value)); break;
            case 4: {
                const std::vector<std::uint8_t>& bytes = std::get<4>(field.value);
                value.setBytes(capnp::Data::Reader(bytes.data(), bytes.size()));
                break;
            }
            default: break;
        }
    }
}

void write_decoded_image(schema::DecodedImageEvent::Builder out, const DecodedImageEvent& in) {
    out.setVrx(in.vrx);
    out.setDecoder(in.decoder);
    out.setImageId(in.image_id);
    out.setDroppedBefore(in.dropped_before);
    switch (in.kind) {
        case DecodedImageEvent::Kind::Open: {
            auto open = out.initOpen();
            open.setWidth(in.width);
            open.setColour(in.colour == ImageColour::Rgb888 ? schema::ImageColour::RGB888
                                                            : schema::ImageColour::GRAY8);
            open.setLineRate(in.line_rate_hz);
            open.setMode(in.mode);
            open.setStartSample(in.start_sample);
            open.setSampleRate(in.sample_rate);
            break;
        }
        case DecodedImageEvent::Kind::Row: {
            auto row = out.initRow();
            row.setRow(in.row);
            row.setPixels(capnp::Data::Reader(in.pixels.data(), in.pixels.size()));
            break;
        }
        case DecodedImageEvent::Kind::Close: out.initClose().setComplete(in.complete); break;
    }
}

void write_decoder_info(schema::DecoderInfo::Builder out, std::string_view name,
                        DecoderInput input, std::string_view description,
                        std::span<const std::string_view> modes) {
    out.setName(std::string(name));
    out.setDescription(std::string(description));

    std::vector<std::string> named;
    if (modes.empty()) {
        const bool complex = input == DecoderInput::ComplexBaseband;
        for (auto ordinal = static_cast<std::uint16_t>(engine::Demod::Raw);
             ordinal <= static_cast<std::uint16_t>(engine::Demod::Sam); ++ordinal) {
            const auto mode = static_cast<engine::Demod>(ordinal);
            if (engine::is_complex_tap(mode) == complex) {
                named.emplace_back(engine::demod_name(mode));
            }
        }
    } else {
        for (const std::string_view mode : modes) {
            named.emplace_back(mode);
        }
    }
    auto list = out.initModes(static_cast<unsigned>(named.size()));
    for (unsigned i = 0; i < list.size(); ++i) {
        list.set(i, named[i].c_str());
    }

    // Exhaustive and with no default, per docs/conventions.md, so a third
    // input kind stops the build here.
    switch (input) {
        case DecoderInput::ComplexBaseband:
            out.setInput(schema::DecoderInput::COMPLEX_BASEBAND);
            return;
        case DecoderInput::RealAudio:
            out.setInput(schema::DecoderInput::REAL_AUDIO);
            return;
    }
}

namespace {

// UTF-8, because the wire's Text is, and path::string() narrows through the
// active code page and throws on a name it cannot represent.
[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

}  // namespace

void write_engine_plugins(schema::EnginePlugins::Builder out,
                          const plugin::EnginePluginSet* set, std::span<const bool> running) {
    if (set == nullptr) {
        out.setScanned(false);
        return;
    }
    out.setScanned(true);
    out.setDisabled(set->disabled());
    out.setDirectory(path_text(set->directory()));
    out.setDirectoryPresent(set->directory_present());
    out.setStatus(set->status_line());

    const auto reports = set->reports();
    auto files = out.initFiles(static_cast<unsigned>(reports.size()));
    std::size_t module = 0;
    for (unsigned i = 0; i < files.size(); ++i) {
        const plugin::EnginePluginReport& report = reports[i];
        auto file = files[i];
        file.setFile(path_text(report.path.filename()));
        file.setLoaded(report.loaded);
        if (report.loaded) {
            file.setRunning(module < running.size() && running[module]);
            ++module;
        }
        file.setRefusal(std::string(plugin::engine_plugin_refusal_name(report.refusal)));
        file.setDetail(report.detail);
        file.setName(report.name);
        file.setVersion(report.version);
    }
}

void write_vocoder_plugins(schema::VocoderPlugins::Builder out,
                           const decode::VocoderPluginSet* set) {
    if (set == nullptr) {
        out.setScanned(false);
        return;
    }
    out.setScanned(true);
    out.setDirectory(path_text(set->directory()));
    out.setDirectoryPresent(set->directory_present());
    out.setStatus(set->status_line());

    const auto reports = set->reports();
    auto files = out.initFiles(static_cast<unsigned>(reports.size()));
    for (unsigned i = 0; i < files.size(); ++i) {
        const decode::VocoderPluginReport& report = reports[i];
        auto file = files[i];
        file.setFile(path_text(report.path.filename()));
        file.setLoaded(report.loaded);
        file.setRefusal(std::string(decode::plugin_refusal_name(report.refusal)));
        file.setDetail(report.detail);

        auto offers = file.initOffers(static_cast<unsigned>(report.offers.size()));
        for (unsigned j = 0; j < offers.size(); ++j) {
            const decode::VocoderOffer& offer = report.offers[j];
            offers[j].setName(offer.name);
            offers[j].setKind(std::string(decode::vocoder_kind_name(offer.frame.kind)));
            offers[j].setBitCount(offer.frame.bit_count);
            offers[j].setPcmFrames(offer.frame.pcm_frames);
            offers[j].setSampleRate(offer.frame.sample_rate);

            // By the rule open_for_mode applies, against the frame each routed
            // mode hands over, so this list cannot disagree with what plays.
            std::vector<std::string> serves;
            for (const PluginVoiceMode mode : {PluginVoiceMode::Dstar, PluginVoiceMode::Dmr}) {
                if (offer.frame.bit_count == plugin_voice_unit_bits(mode) &&
                    decode::vocoder_offer_serves(offer.name, plugin_voice_mode_name(mode))) {
                    serves.emplace_back(plugin_voice_mode_name(mode));
                }
            }
            auto modes = offers[j].initModes(static_cast<unsigned>(serves.size()));
            for (unsigned k = 0; k < modes.size(); ++k) {
                modes.set(k, serves[k].c_str());
            }
        }
    }
}

void write_signal_decoder_plugins(schema::SignalDecoderPlugins::Builder out,
                                  const decode::SignalDecoderSet* set) {
    if (set == nullptr) {
        out.setScanned(false);
        return;
    }
    out.setScanned(true);
    out.setDirectory(path_text(set->directory()));
    out.setDirectoryPresent(set->directory_present());
    out.setStatus(set->status_line());

    const auto reports = set->reports();
    auto files = out.initFiles(static_cast<unsigned>(reports.size()));
    for (unsigned i = 0; i < files.size(); ++i) {
        const decode::SignalDecoderReport& report = reports[i];
        auto file = files[i];
        file.setFile(path_text(report.path.filename()));
        file.setLoaded(report.loaded);
        file.setRefusal(std::string(decode::plugin_refusal_name(report.refusal)));
        file.setDetail(report.detail);
        if (!report.info) {
            continue;
        }

        const decode::SignalDecoderInfo& info = *report.info;
        file.setName(info.name);
        file.setVersion(info.version);
        auto modes = file.initModes(static_cast<unsigned>(info.modes.size()));
        for (unsigned j = 0; j < modes.size(); ++j) {
            modes.set(j, info.modes[j].c_str());
        }
        file.setBandwidthHz(info.bandwidth_hz);
        file.setMinSampleRate(info.min_rate);
        file.setPreferredSampleRate(info.preferred_rate);
        file.setMaxSampleRate(info.max_rate);
    }
}

void write_signal_decoder_status(schema::SignalDecoderStatus::Builder out,
                                 const SignalDecoderStatus& status) {
    out.setOn(status.on);
    out.setPlugin(status.plugin);
    out.setLocked(status.locked);
    out.setAudible(status.audible);
    out.setQuality(status.quality);
    auto programs = out.initPrograms(static_cast<unsigned>(status.programs.size()));
    for (unsigned i = 0; i < programs.size(); ++i) {
        programs[i].setId(status.programs[i].id);
        programs[i].setName(status.programs[i].name);
    }
    out.setHasProgram(status.program.has_value());
    out.setProgram(status.program.value_or(0));
    out.setStation(status.station);
    out.setSlogan(status.slogan);
    out.setTitle(status.title);
    out.setArtist(status.artist);
    out.setAlbum(status.album);
    out.setGenre(status.genre);
    out.setMessage(status.message);
    out.setNote(status.note);
    out.setFault(status.fault);
    out.setSampleRate(status.sample_rate);
    out.setBlocksDropped(status.blocks_dropped);
}

}  // namespace revenant::rpc
