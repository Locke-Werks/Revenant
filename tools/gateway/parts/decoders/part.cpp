#include "tools/gateway/parts/decoders/part.h"

namespace revenant::gateway {

namespace {

class Decoders final : public Part {
public:
    std::string_view name() const override { return "decoders"; }
    std::span<const Operation> operations() const override { return decoders_operations(); }
};

}  // namespace

std::span<const Operation> decoders_operations() { return {}; }

std::unique_ptr<Part> make_decoders() { return std::make_unique<Decoders>(); }

}  // namespace revenant::gateway
