// Stored frequencies and scan lists, shared with the desktop.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> memories_operations();
[[nodiscard]] std::unique_ptr<Part> make_memories();

}  // namespace revenant::gateway
