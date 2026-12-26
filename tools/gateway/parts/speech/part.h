// Transcription.

#pragma once

#include <memory>
#include <span>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> speech_operations();
[[nodiscard]] std::unique_ptr<Part> make_speech();

}  // namespace revenant::gateway
