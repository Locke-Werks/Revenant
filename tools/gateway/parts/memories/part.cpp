#include "tools/gateway/parts/memories/part.h"

namespace revenant::gateway {

namespace {

class Memories final : public Part {
public:
    std::string_view name() const override { return "memories"; }
    std::span<const Operation> operations() const override { return memories_operations(); }
};

}  // namespace

std::span<const Operation> memories_operations() { return {}; }

std::unique_ptr<Part> make_memories() { return std::make_unique<Memories>(); }

}  // namespace revenant::gateway
