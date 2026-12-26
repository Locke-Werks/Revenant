// Digital voice, calls, talkgroups and trunk following.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> voice_operations();
[[nodiscard]] std::unique_ptr<Part> make_voice();

}  // namespace revenant::gateway
