// The list of transmissions heard in the band, the desktop's burst timeline kept
// for a paired client: models/burst_feed.h has the rules of both.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "models/burst_timeline.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

struct BurstsConfig {
    // Unix nanoseconds. Empty is the system's clock.
    std::function<std::int64_t()> now_ns;
    // Rows a client is given.
    std::size_t most = 500;
};

[[nodiscard]] std::span<const Operation> bursts_operations();
[[nodiscard]] std::unique_ptr<Part> make_bursts(BurstsConfig config = {});

[[nodiscard]] std::string burst_json(const ui::Burst& burst);
// `items` are burst_json's. `total` is how many rows the client has after this
// event, whichever kind it is.
[[nodiscard]] std::string bursts_event(const std::vector<std::string>& items);
[[nodiscard]] std::string bursts_change_event(const std::vector<std::string>& items,
                                              const std::vector<std::uint64_t>& removed,
                                              std::size_t total);

}  // namespace revenant::gateway
