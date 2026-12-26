#include "tools/gateway/parts/replay/part.h"

namespace revenant::gateway {

namespace {

class Replay final : public Part {
public:
    std::string_view name() const override { return "replay"; }
    std::span<const Operation> operations() const override { return replay_operations(); }
};

}  // namespace

std::span<const Operation> replay_operations() { return {}; }

std::unique_ptr<Part> make_replay() { return std::make_unique<Replay>(); }

}  // namespace revenant::gateway
