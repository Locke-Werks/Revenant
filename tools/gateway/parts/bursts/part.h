// The list of transmissions heard in the band.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> bursts_operations();
[[nodiscard]] std::unique_ptr<Part> make_bursts();

}  // namespace revenant::gateway
