#include "tools/gateway/parts/library/part.h"

namespace revenant::gateway {

namespace {

class Library final : public Part {
public:
    std::string_view name() const override { return "library"; }
    std::span<const Operation> operations() const override { return library_operations(); }
};

}  // namespace

std::span<const Operation> library_operations() { return {}; }

std::unique_ptr<Part> make_library() { return std::make_unique<Library>(); }

}  // namespace revenant::gateway
