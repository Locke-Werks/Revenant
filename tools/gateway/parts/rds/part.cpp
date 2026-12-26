#include "tools/gateway/parts/rds/part.h"

namespace revenant::gateway {

namespace {

class Rds final : public Part {
public:
    std::string_view name() const override { return "rds"; }
    std::span<const Operation> operations() const override { return rds_operations(); }
};

}  // namespace

std::span<const Operation> rds_operations() { return {}; }

std::unique_ptr<Part> make_rds() { return std::make_unique<Rds>(); }

}  // namespace revenant::gateway
