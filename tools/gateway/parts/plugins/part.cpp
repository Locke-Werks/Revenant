#include "tools/gateway/parts/plugins/part.h"

namespace revenant::gateway {

namespace {

class Plugins final : public Part {
public:
    std::string_view name() const override { return "plugins"; }
    std::span<const Operation> operations() const override { return plugins_operations(); }
};

}  // namespace

std::span<const Operation> plugins_operations() { return {}; }

std::unique_ptr<Part> make_plugins() { return std::make_unique<Plugins>(); }

}  // namespace revenant::gateway
