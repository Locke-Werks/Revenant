// Text decoders on receivers and on the whole band.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> decoders_operations();
[[nodiscard]] std::unique_ptr<Part> make_decoders();

}  // namespace revenant::gateway
