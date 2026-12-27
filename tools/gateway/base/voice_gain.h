// The desktop's digital voice level, applied to what the phone is sent.
//
// The owner asked on 2026-11-03 whether upsampling the vocoder audio to 48 kHz
// could come with normalising it. The desktop deliberately does not AGC
// digital voice (ui/audio/voice_gain.h says why: levelling decoded voice rides
// each talker and pumps between syllables), so the phone does what the desktop
// does instead: one fixed boost, the desktop's audio/voiceGainDb, read here,
// then the desktop's own mix with its soft limiter, in sound.cpp.
//
// Only receivers whose audio is decoded voice get it. The engine already
// levels every analogue mode, and boosting those would stack a second gain on
// the first.
//
// The boost is read from the registry key the desktop writes, polled the same
// way the display settings are, so turning the control on the desktop reaches
// a phone that is already listening within a couple of seconds.

#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <string_view>

#include "audio/voice_gain.h"
#include "core/rpc/types.h"
#include "tools/gateway/base/display_sync.h"

namespace revenant::gateway::base {

// Whether a demodulator's audio is decoded voice, which the engine plays at
// whatever level the vocoder lands on and does not level.
[[nodiscard]] constexpr bool is_digital_voice(rpc::Demod demod)
{
    switch (demod) {
    case rpc::Demod::P25p1:
    case rpc::Demod::Dstar:
    case rpc::Demod::Tetra:
    case rpc::Demod::Dmr:
        return true;
    default:
        return false;
    }
}

// audio/voiceGainDb as the text QSettings stored ("30"), through the desktop's
// own rules: whole decibels, clamped to its travel, anything that is not a
// number is zero. Missing is zero too, which is the stream as the engine sent
// it.
[[nodiscard]] double parse_voice_gain_db(std::optional<std::string_view> text);

[[nodiscard]] double read_voice_gain_db(const DisplayValueReader& read);

// HKCU\Software\Locke Werks\Revenant\audio. Answers nothing off Windows.
[[nodiscard]] DisplayValueReader registry_audio_reader();

// The boost, re-read at most once an interval however often it is asked for.
// Any thread.
class VoiceGainSource {
public:
    using Clock = std::chrono::steady_clock;

    explicit VoiceGainSource(DisplayValueReader reader,
                             std::function<Clock::time_point()> clock = {},
                             std::chrono::milliseconds interval = std::chrono::seconds(2));

    [[nodiscard]] double current();

private:
    DisplayValueReader reader_;
    std::function<Clock::time_point()> clock_;
    std::chrono::milliseconds interval_;
    std::mutex mutex_;
    std::optional<Clock::time_point> read_at_;
    double db_ = 0.0;
};

}  // namespace revenant::gateway::base
