// RDS: what each broadcast receiver's station says about itself, read once a
// second.

#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> rds_operations();
[[nodiscard]] std::unique_ptr<Part> make_rds();

// `refusal` is why there is no station to read; without one it is the decoder's
// own reason to have stopped, if it has.
[[nodiscard]] std::string rds_event(std::uint32_t vrx, rpc::RdsStation station,
                                    std::string_view refusal = {});
[[nodiscard]] std::string rds_region_reply(std::uint32_t vrx, rpc::RdsRegion region);

}  // namespace revenant::gateway
