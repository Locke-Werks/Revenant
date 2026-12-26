// Automatic tuning and the automatic filter.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> tuning_operations();
[[nodiscard]] std::unique_ptr<Part> make_tuning();

}  // namespace revenant::gateway
