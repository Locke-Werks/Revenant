// Time shift and its replay.
//
// The engine keeps the last minutes of the band and can play them on a second
// graph beside the live one. It belongs to the engine as a whole and to no
// connection, so a replay goes on until somebody ends it: when the client
// leaves, and when one is found running that this session did not start, this
// part does.
//
// During a replay the client's own receivers are on it. They go there after it
// has begun and come back before it ends, because the engine removes whatever is
// still on a replay that ends.

#pragma once

#include <memory>
#include <span>
#include <string>

#include "core/rpc/types.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

// The desktop's own bounds, ui/qml/SettingsPanel.qml. 0 seconds is off.
inline constexpr double kMostShiftSeconds = 600.0;
inline constexpr double kLeastShiftBytes = 512.0 * 1024 * 1024;
inline constexpr double kMostShiftBytes = 16.0 * 1024 * 1024 * 1024;
inline constexpr double kMostReplaySpeed = 16.0;

[[nodiscard]] std::span<const Operation> replay_operations();
[[nodiscard]] std::unique_ptr<Part> make_replay();

// The `timeShift` event, and its fields alone, which every reply is.
[[nodiscard]] std::string time_shift_json(const rpc::TimeShiftExtent& extent);
[[nodiscard]] std::string time_shift_event(const rpc::TimeShiftExtent& extent);

}  // namespace revenant::gateway
