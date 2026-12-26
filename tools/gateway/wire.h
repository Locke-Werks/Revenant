// The JSON half of the gateway protocol: commands in, replies and events out.
// docs/gateway-protocol.md is the contract.
//
// JsonArgs, JsonObject and the argument getters are the web gateway's, which
// are not specific to it; what differs is that an error carries a code here,
// and that an operation is checked against this protocol's list.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "core/error.h"
#include "tools/webgate/protocol.h"

namespace revenant::gateway {

using webgate::JsonObject;
using webgate::json_number;
using webgate::json_string;

inline constexpr int kProtocolVersion = 1;
inline constexpr int kOldestProtocolVersion = 1;

// The codes a refusal carries, as the protocol spells them.
namespace code {
inline constexpr std::string_view kBadArgs = "bad_args";
inline constexpr std::string_view kUnknownOp = "unknown_op";
inline constexpr std::string_view kNoLease = "no_lease";
inline constexpr std::string_view kNoEngine = "no_engine";
inline constexpr std::string_view kNoSource = "no_source";
inline constexpr std::string_view kGone = "gone";
inline constexpr std::string_view kRefused = "refused";
inline constexpr std::string_view kTimeout = "timeout";
inline constexpr std::string_view kBusy = "busy";
// While opening.
inline constexpr std::string_view kCodeWrong = "code_wrong";
inline constexpr std::string_view kCodeExpired = "code_expired";
inline constexpr std::string_view kRevoked = "revoked";
inline constexpr std::string_view kBadSignature = "bad_sig";
inline constexpr std::string_view kVersion = "version";
}  // namespace code

struct Refusal {
    std::string_view code = code::kRefused;
    std::string message;
};

template <class T>
using Answer = std::expected<T, Refusal>;

[[nodiscard]] inline std::unexpected<Refusal> refuse(std::string_view why, std::string message)
{
    return std::unexpected(Refusal{why, std::move(message)});
}

// The engine's failure as the client is told it: a passed deadline is
// `timeout`, a dropped connection `no_engine`, anything else `refused` in the
// engine's own words.
[[nodiscard]] Refusal engine_refusal(const Error& error);

// The operations this gateway serves. One the protocol names and this list does
// not belongs to a later stage and answers unknown_op.
[[nodiscard]] bool is_served_op(std::string_view op);

// Marked S in the protocol: may take 60 s and holds up nothing else.
[[nodiscard]] bool is_slow_op(std::string_view op);

struct ParsedCommand {
    webgate::Command command;
    // Set for an operation this gateway does not serve.
    std::optional<Refusal> refusal;
};

// {"id": positive integer, "op": "...", "args": {...}?}. An error here is a
// message that cannot be answered, for want of a usable id; the connection
// closes. A command with an id and any other fault comes back with a refusal.
[[nodiscard]] Expected<ParsedCommand> parse_client_message(std::string_view json);

// A JSON object that is not a command, to read its members with a command's
// getters. Nothing when it is not an object.
[[nodiscard]] std::optional<webgate::Command> as_args(std::string_view json);

[[nodiscard]] std::string ok_reply(std::uint64_t id, std::string_view result_json = "{}");
[[nodiscard]] std::string error_reply(std::uint64_t id, const Refusal& refusal);

using webgate::event;

// A number as a decimal string: track ids, sample indices, byte counts and
// nanoseconds, which a JSON number would round past 2^53.
[[nodiscard]] std::string decimal(std::int64_t value);
[[nodiscard]] std::string decimal_unsigned(std::uint64_t value);

}  // namespace revenant::gateway
