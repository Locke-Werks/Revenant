// Vocoders and plugins, as the engine found them.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> plugins_operations();
[[nodiscard]] std::unique_ptr<Part> make_plugins();

}  // namespace revenant::gateway
