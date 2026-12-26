// What each command's arguments must look like, in one table.
//
// check_args() runs before anything reaches the engine, so a command that gets
// past it has every argument the protocol requires, of the right kind and in
// range. What it cannot know, whether the receiver exists or the radio can tune
// there, is the session's and the engine's to say.

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "core/rpc/types.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway {

using webgate::Command;

// Nothing when the arguments are as docs/gateway-protocol.md has them, else a
// bad_args refusal naming the argument. Unknown arguments are ignored.
[[nodiscard]] std::optional<Refusal> check_args(const Command& command);

// Every operation the protocol names, whether this gateway serves it or not.
[[nodiscard]] bool is_protocol_op(std::string_view op);

// "raw am sam nfm wfm usb lsb dsb cw p25p1 dmr dstar tetra"
[[nodiscard]] std::string_view mode_name(rpc::Demod demod);
[[nodiscard]] std::optional<rpc::Demod> mode_from(std::string_view name);

// An argument that is an object, as a command of its own so the same getters
// read it. Nothing when it is absent or null.
[[nodiscard]] std::optional<Command> object_arg(const Command& command, std::string_view key);

// Whether the argument is there and not null.
[[nodiscard]] bool given(const Command& command, std::string_view key);

// Lays a `noise` object over a receiver's settings. An object from a receiver
// this gateway described always fits.
[[nodiscard]] std::optional<Refusal> apply_noise(const Command& noise, rpc::VrxParams& params);

// Ranges the protocol states, which more than one place reads.
inline constexpr std::int64_t kMaxHz = 1'000'000'000'000;
inline constexpr double kSquelchOpen = -200.0;
inline constexpr double kMixLeastDb = -60.0;
inline constexpr double kMixMostDb = 12.0;
inline constexpr double kVoiceGainMostDb = 30.0;
inline constexpr std::uint32_t kLeastWidthPx = 64;
inline constexpr std::uint32_t kMostWidthPx = 8192;
inline constexpr std::uint32_t kMostHistoryRows = 1024;

}  // namespace revenant::gateway
