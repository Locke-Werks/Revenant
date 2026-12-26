// Automatic tuning and the automatic filter.
//
// The desktop's own, from ui/models/receiver_tuning.h, once for each receiver
// that has either on.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "models/aft.h"
#include "models/auto_filter.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

// The clock the frames are timed by. Only a test gives another.
struct TuningOptions {
    std::function<Part::Clock::time_point()> now = [] { return Part::Clock::now(); };
};

[[nodiscard]] std::span<const Operation> tuning_operations();
[[nodiscard]] std::unique_ptr<Part> make_tuning(TuningOptions options = {});

// The error is null while there is no estimate.
[[nodiscard]] std::string aft_event(std::uint32_t vrx, ui::AftState state,
                                    std::optional<double> error_hz);
[[nodiscard]] std::string auto_filter_event(std::uint32_t vrx, ui::AutoFilterOutcome state,
                                            const Edges& from, const Edges& to);

}  // namespace revenant::gateway
