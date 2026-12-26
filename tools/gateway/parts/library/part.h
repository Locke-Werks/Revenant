// Recordings, and what the engine captured.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> library_operations();
[[nodiscard]] std::unique_ptr<Part> make_library();

}  // namespace revenant::gateway
