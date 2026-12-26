#include "tools/gateway/parts/speech/part.h"

namespace revenant::gateway {

namespace {

class Speech final : public Part {
public:
    std::string_view name() const override { return "speech"; }
    std::span<const Operation> operations() const override { return speech_operations(); }
};

}  // namespace

std::span<const Operation> speech_operations() { return {}; }

std::unique_ptr<Part> make_speech() { return std::make_unique<Speech>(); }

}  // namespace revenant::gateway
