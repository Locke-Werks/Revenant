#include "tools/gateway/parts/bursts/part.h"

namespace revenant::gateway {

namespace {

class Bursts final : public Part {
public:
    std::string_view name() const override { return "bursts"; }
    std::span<const Operation> operations() const override { return bursts_operations(); }
};

}  // namespace

std::span<const Operation> bursts_operations() { return {}; }

std::unique_ptr<Part> make_bursts() { return std::make_unique<Bursts>(); }

}  // namespace revenant::gateway
