#include "tools/gateway/parts/tuning/part.h"

namespace revenant::gateway {

namespace {

class Tuning final : public Part {
public:
    std::string_view name() const override { return "tuning"; }
    std::span<const Operation> operations() const override { return tuning_operations(); }
};

}  // namespace

std::span<const Operation> tuning_operations() { return {}; }

std::unique_ptr<Part> make_tuning() { return std::make_unique<Tuning>(); }

}  // namespace revenant::gateway
