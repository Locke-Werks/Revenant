// Pictures from the image decoders.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> images_operations();
[[nodiscard]] std::unique_ptr<Part> make_images();

}  // namespace revenant::gateway
