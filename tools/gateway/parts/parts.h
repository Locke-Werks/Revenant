// Every part of the gateway, in the order they are called in.

#pragma once

#include <vector>

#include "tools/gateway/part.h"
#include "tools/gateway/parts/library/part.h"
#include "tools/gateway/parts/memories/part.h"

namespace revenant::gateway {

// Left out, no file of the desktop is read or written.
[[nodiscard]] Parts make_parts(LibraryConfig library = {}, MemoriesConfig memories = {});
// The parts' commands without the parts, for the tests of the protocol.
[[nodiscard]] std::vector<Operation> part_operations();

}  // namespace revenant::gateway
