#include "tools/gateway/parts/images/part.h"

namespace revenant::gateway {

namespace {

class Images final : public Part {
public:
    std::string_view name() const override { return "images"; }
    std::span<const Operation> operations() const override { return images_operations(); }
};

}  // namespace

std::span<const Operation> images_operations() { return {}; }

std::unique_ptr<Part> make_images() { return std::make_unique<Images>(); }

}  // namespace revenant::gateway
