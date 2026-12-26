// RDS.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> rds_operations();
[[nodiscard]] std::unique_ptr<Part> make_rds();

}  // namespace revenant::gateway
