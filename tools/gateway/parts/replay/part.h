// Time shift and its replay.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> replay_operations();
[[nodiscard]] std::unique_ptr<Part> make_replay();

}  // namespace revenant::gateway
