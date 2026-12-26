#include "tools/gateway/parts/controls/part.h"

namespace revenant::gateway {

namespace {

class Controls final : public Part {
public:
    std::string_view name() const override { return "controls"; }
    std::span<const Operation> operations() const override { return controls_operations(); }
};

}  // namespace

std::span<const Operation> controls_operations() { return {}; }

std::unique_ptr<Part> make_controls() { return std::make_unique<Controls>(); }

}  // namespace revenant::gateway
