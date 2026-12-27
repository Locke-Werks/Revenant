// JSON as the gateway reads and writes it: a command's arguments, and the
// objects, replies and events it answers with. docs/gateway-protocol.md is the
// protocol; wire.h parses what a client sends.
//
// JSON goes through capnp's JsonValue and JsonCodec, already in the capnproto
// package, so the dependency list stays closed.

#pragma once

#include <capnp/compat/json.h>
#include <capnp/message.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "core/error.h"

namespace revenant::gateway::base {

// A parsed JSON value that owns its storage. Copies share one immutable
// message (the reader points into heap segments, so moving or copying the
// holder never invalidates it). Default constructed means "no value".
class JsonArgs {
public:
    JsonArgs() = default;
    explicit JsonArgs(std::shared_ptr<capnp::MallocMessageBuilder> message);

    [[nodiscard]] bool empty() const { return message_ == nullptr; }

    // For callers that want to walk the value themselves. A default constructed
    // JsonArgs yields a null value.
    [[nodiscard]] capnp::JsonValue::Reader reader() const;

private:
    std::shared_ptr<capnp::MallocMessageBuilder> message_;
};

// Wire shape: {"id": <non-negative integer>, "op": "<name>", "args": {...}}.
// "args" is optional and defaults to an empty object; when present it must be
// an object. Every other member is ignored.
//
// The getters read args by key and return an error naming the key when it is
// absent or the wrong type.
// get_u64 accepts only whole numbers from 0 to 2^53, the largest range a JSON
// number carries exactly.
struct Command {
    std::uint64_t id = 0;
    std::string op;
    JsonArgs args;

    [[nodiscard]] bool has(std::string_view key) const;
    [[nodiscard]] Expected<std::uint64_t> get_u64(std::string_view key) const;
    [[nodiscard]] Expected<std::int64_t> get_i64(std::string_view key) const;
    [[nodiscard]] Expected<double> get_double(std::string_view key) const;
    [[nodiscard]] Expected<std::string> get_string(std::string_view key) const;
    [[nodiscard]] Expected<bool> get_bool(std::string_view key) const;
};

// ---- Replies and events from the gateway ----------------------------------

// A JSON object under construction. Values are appended as finished JSON
// text; the typed adders escape and format for you. add_raw takes text that is
// already valid JSON (a result built elsewhere) and does not check it.
// Non-finite doubles are written as null, since JSON has no spelling for them.
// The key "event" is reserved for event() and silently dropped.
class JsonObject {
public:
    JsonObject& add_null(std::string_view key);
    JsonObject& add_bool(std::string_view key, bool value);
    JsonObject& add_u64(std::string_view key, std::uint64_t value);
    JsonObject& add_i64(std::string_view key, std::int64_t value);
    JsonObject& add_double(std::string_view key, double value);
    JsonObject& add_string(std::string_view key, std::string_view value);
    JsonObject& add_raw(std::string_view key, std::string_view json);

    [[nodiscard]] std::string str() const;

private:
    std::string body_;
};

// A JSON string literal with quotes. Control characters are escaped and bytes
// that are not valid UTF-8 become U+FFFD, because a client's JSON parser refuses
// the whole message on one bad byte.
[[nodiscard]] std::string json_string(std::string_view text);

// A JSON number for a double: shortest text that round-trips, "null" when not
// finite (JSON has no spelling for NaN or infinity).
[[nodiscard]] std::string json_number(double value);

// {"id":n,"ok":true,"result":<result_json>}. result_json must be valid JSON.
[[nodiscard]] std::string ok_reply(std::uint64_t id, std::string_view result_json = "null");

// {"event":"<name>", ...fields}.
[[nodiscard]] std::string event(std::string_view name, const JsonObject& fields = {});

}  // namespace revenant::gateway::base
