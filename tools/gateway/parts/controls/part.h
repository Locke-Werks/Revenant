// Noise, calibration, detection thresholds, pace and loop.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> controls_operations();
[[nodiscard]] std::unique_ptr<Part> make_controls();

}  // namespace revenant::gateway
