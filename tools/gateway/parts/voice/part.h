// Digital voice, calls, talkgroups and trunk following.
//
// WHAT IS THE DESKTOP'S. Which detections get a receiver (models/dv_spawn.h and
// voice_spawn.h, through tools/gateway/base/dv_feed.h), how decoded messages become
// calls (models/call_log.h), and how the rule and alias texts are read. Here is
// what the desktop's window does around them.
//
// ALL OF IT GOES ON WITH NOBODY LOOKING, as an unattended desktop would, until
// the client gives the radio up.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

struct VoiceConfig {
    // Unix milliseconds. Empty is the computer's clock.
    std::function<std::int64_t()> wall_ms;
};

[[nodiscard]] std::span<const Operation> voice_operations();
[[nodiscard]] std::unique_ptr<Part> make_voice(VoiceConfig config = {});

}  // namespace revenant::gateway
