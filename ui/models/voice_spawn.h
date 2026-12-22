// Automatic analog voice receivers: which detections get a receiver of their
// own because somebody is talking on them.
//
// THE OWNER'S REQUEST OF 2026-12-22. "Add AutoVoice button. What that means,
// it's like autodv but only on analog transmissions where speech can be heard
// with high confidence. A combination of signal ID confidence and speech
// detection."
//
// BOTH CONDITIONS, AND NEITHER STANDS IN FOR THE OTHER:
//   - signal ID has CONFIRMED the detection as AM, NFM, USB or LSB, the label
//     is one a receiver may be driven from, and its confidence is at least
//     kVoiceLabelConfidence;
//   - the engine has LISTENED to it and heard speech, with
//     Detection::speech_confidence at least kVoiceSpeechConfidence.
// Detection::confidence and marginConfidence are not read. They say how long
// and how strongly something has been there, and a data burst does as well on
// both as a talker.
//
// WHAT IS LEFT OUT. WFM and an HD hybrid station are broadcasts and not a voice
// mode, the line transcription draws too; CW is a mode with no voice in it. An
// NFM channel whose label leans to a digital child, "NFM > 4FSK?", is left
// until the lean is settled, since that is how digital voice reads for its
// first probes.
//
// THE REST IS AUTO DV'S RULE, models/dv_spawn.h: live and held tracks, the
// strongest first, a receiver of any mode covers what is within half a channel
// of it, one receiver for two detections of one transmitter, and what there
// was no room for is reported. There is no handing back. Auto DV hands back a
// receiver it opened on a control channel because it was never on voice; a
// talker who has stopped was.
//
// Qt-free and header-only, so ui/tests holds the rule on its own.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "models/dv_spawn.h"

namespace revenant::ui {

// The bar core/detect/refine.h confirms a node at, kPromote, which this
// process does not link. A label under it is one the engine itself has not
// settled on. Stated again here, rather than trusting confirmed_depth alone,
// so a label that has since lost support opens nothing.
inline constexpr double kVoiceLabelConfidence = 0.6;

// core/detect/refine.h's kSpeechConfirmed. One listening look reaches at most
// 0.67, so this is two that agreed.
inline constexpr double kVoiceSpeechConfidence = 0.75;

// core/detect/refine.h's kDemote: a child of NFM believed this much is one the
// engine would keep if it had confirmed it.
inline constexpr double kVoiceLeanConfidence = 0.4;

struct VoiceMode {
    // As core/detect/label.cpp names it.
    std::string_view name;
    rpc::Demod demod = rpc::Demod::Nfm;

    // How far a receiver may sit from the signal and still be on it.
    double tolerance_hz = 0.0;
};

inline constexpr std::array<VoiceMode, 4> kVoiceModes = {{
    // Half of the 10 kHz broadcast spacing, and inside the 8.33 kHz airband's.
    {"AM", rpc::Demod::Am, 4'000.0},
    // Half a 12.5 kHz land mobile channel.
    {"NFM", rpc::Demod::Nfm, 6'250.0},
    // Half a 3 kHz voice channel.
    {"USB", rpc::Demod::Usb, 1'500.0},
    {"LSB", rpc::Demod::Lsb, 1'500.0},
}};

[[nodiscard]] constexpr const VoiceMode* find_voice_mode(std::string_view name)
{
    for (const VoiceMode& mode : kVoiceModes) {
        if (mode.name == name) {
            return &mode;
        }
    }
    return nullptr;
}

// Signal ID's half of the rule.
[[nodiscard]] inline bool is_analog_voice(const rpc::Detection& detection)
{
    const rpc::DetectionLabel& label = detection.label;
    if (label.kind != rpc::LabelKind::AnalogModulation || !label.may_drive ||
        find_voice_mode(label.name) == nullptr || !(label.confidence >= kVoiceLabelConfidence)) {
        return false;
    }
    if (label.confirmed_depth == 0) {
        return false;
    }
    // The step after the confirmed ones, when there is one, is what the label
    // leans to. One stray reading is not a lean.
    return label.path.size() <= label.confirmed_depth ||
           label.path[label.confirmed_depth].confidence < kVoiceLeanConfidence;
}

// The speech detector's half.
[[nodiscard]] inline bool speech_heard(const rpc::Detection& detection)
{
    return detection.speech_looks > 0 && detection.speech_confidence >= kVoiceSpeechConfidence;
}

[[nodiscard]] inline bool is_spawnable_voice(const rpc::Detection& detection)
{
    return is_current_track(detection) && is_analog_voice(detection) && speech_heard(detection);
}

// Where the receiver goes. AM and NFM sit on the middle of the signal. A
// sideband receiver's centre is its suppressed carrier, which nothing
// measures: the band the detector drew starts where the voice does, about
// 300 Hz from it, so it is that far outside the band's near edge. Good to a
// couple of hundred hertz, which is a voice slightly high or low and never a
// receiver on the wrong side of it.
[[nodiscard]] inline double voice_centre_hz(const rpc::Detection& detection)
{
    constexpr double kVoiceEdgeHz = 300.0;
    const auto centre = static_cast<double>(detection.center_hz);
    const double half = static_cast<double>(detection.bandwidth_hz) / 2.0;
    if (detection.label.name == "USB") {
        return centre - half - kVoiceEdgeHz;
    }
    if (detection.label.name == "LSB") {
        return centre + half + kVoiceEdgeHz;
    }
    return centre;
}

struct VoiceSpawn {
    double centre_hz = 0.0;

    // The detection's own centre. Not the same place on a sideband, and a
    // receiver somebody clicked onto the signal sits here.
    double signal_hz = 0.0;

    rpc::Demod demod = rpc::Demod::Nfm;
    std::string_view mode;
    double tolerance_hz = 0.0;
};

struct VoiceSpawnPlan {
    std::vector<VoiceSpawn> open;

    // Wanted and not opened because the rack had no room, strongest first.
    std::vector<VoiceSpawn> no_room;
};

// Whether a receiver, or a dismissal, at `hz` is on this signal.
[[nodiscard]] inline bool covers_voice(const VoiceSpawn& spawn, double hz)
{
    return std::abs(hz - spawn.centre_hz) <= spawn.tolerance_hz ||
           std::abs(hz - spawn.signal_hz) <= spawn.tolerance_hz;
}

// As plan_dv_spawns.
[[nodiscard]] inline VoiceSpawnPlan plan_voice_spawns(std::span<const rpc::Detection> detections,
                                                      std::span<const double> covered_hz,
                                                      std::size_t room)
{
    std::vector<const rpc::Detection*> wanted;
    for (const rpc::Detection& detection : detections) {
        if (is_spawnable_voice(detection)) {
            wanted.push_back(&detection);
        }
    }
    std::stable_sort(wanted.begin(), wanted.end(), [](const auto* a, const auto* b) {
        return a->snr_2500_db > b->snr_2500_db;
    });

    VoiceSpawnPlan plan;
    for (const rpc::Detection* detection : wanted) {
        const VoiceMode& mode = *find_voice_mode(detection->label.name);
        const VoiceSpawn spawn{voice_centre_hz(*detection),
                               static_cast<double>(detection->center_hz), mode.demod, mode.name,
                               mode.tolerance_hz};
        const auto on_it = [&](double hz) { return covers_voice(spawn, hz); };
        const auto same = [&](const VoiceSpawn& other) {
            return on_it(other.centre_hz) || on_it(other.signal_hz);
        };
        if (std::any_of(covered_hz.begin(), covered_hz.end(), on_it) ||
            std::any_of(plan.open.begin(), plan.open.end(), same) ||
            std::any_of(plan.no_room.begin(), plan.no_room.end(), same)) {
            continue;
        }
        (plan.open.size() < room ? plan.open : plan.no_room).push_back(spawn);
    }
    return plan;
}

}  // namespace revenant::ui
