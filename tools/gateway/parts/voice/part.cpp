#include "tools/gateway/parts/voice/part.h"

namespace revenant::gateway {

namespace {

class Voice final : public Part {
public:
    std::string_view name() const override { return "voice"; }
    std::span<const Operation> operations() const override { return voice_operations(); }
};

}  // namespace

std::span<const Operation> voice_operations() { return {}; }

std::unique_ptr<Part> make_voice() { return std::make_unique<Voice>(); }

}  // namespace revenant::gateway
