// Every part of the gateway, in the order they are called in.

#pragma once

#include <vector>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] Parts make_parts();
// The parts' commands without the parts, for the tests of the protocol.
[[nodiscard]] std::vector<Operation> part_operations();

}  // namespace revenant::gateway
