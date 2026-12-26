// The parts a command's arguments are checked with. A table says what each one
// must be, so nothing past the check sees an argument of the wrong kind or out of
// range; what an operation needs beyond that is its own `check`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <capnp/compat/json.capnp.h>

#include "tools/gateway/wire.h"

namespace revenant::gateway {

using webgate::Command;

enum class Kind : std::uint8_t {
    Whole,    // a whole number in [least, most]
    Number,   // any finite number in [least, most]
    Decimal,  // a whole number in [least, most] as a decimal string
    Text,     // a string of 1 to `most` bytes
    Label,    // a string of 0 to `most` bytes
    Flag,
    Object,
    List,     // at most `most` items, whose kind is checked where they are read
    Mode,
    Any,      // checked where it is used
};

struct Argument {
    std::string_view name;
    Kind kind = Kind::Any;
    bool required = true;
    double least = 0.0;
    double most = 0.0;
};

inline constexpr bool kOptional = false;
inline constexpr std::int64_t kMaxHz = 1'000'000'000'000;
inline constexpr double kHz = static_cast<double>(kMaxHz);
// Above any recording there is, and low enough that the engine's sizes hold it.
inline constexpr double kMostSampleRate = 1e9;
inline constexpr double kId = 4294967295.0;
// 2200-01-01. A time past it is a mistake, and far enough below 2^63 to add to.
inline constexpr double kMostUnixNs = 7'258'118'400e9;

inline constexpr Argument kVrx{"vrx", Kind::Whole, true, 1.0, kId};
inline constexpr Argument kOn{"on", Kind::Flag};

// One command: its name, its arguments, whether it may take a minute (S in the
// protocol), and what the table cannot say.
struct Operation {
    std::string_view op;
    std::span<const Argument> arguments = {};
    bool slow = false;
    std::optional<Refusal> (*check)(const Command&) = nullptr;
};

[[nodiscard]] Refusal bad(std::string message);

[[nodiscard]] std::optional<capnp::JsonValue::Reader> value_of(const Command& command,
                                                               std::string_view key);
// Whether the argument is there and not null.
[[nodiscard]] bool given(const Command& command, std::string_view key);
[[nodiscard]] std::optional<Refusal> check(const Command& command, const Argument& argument);
[[nodiscard]] std::optional<Refusal> check_all(const Command& command,
                                               std::span<const Argument> arguments);

// An argument that is an object, as a command of its own so the same getters
// read it. Nothing when it is absent or null.
[[nodiscard]] std::optional<Command> object_arg(const Command& command, std::string_view key);
// The items of a list that are objects, the same way. Nothing when the argument
// is absent, null or no list, or an item is not an object.
[[nodiscard]] std::optional<std::vector<Command>> objects_arg(const Command& command,
                                                              std::string_view key);
// The items of a list of texts. Nothing as above.
[[nodiscard]] std::optional<std::vector<std::string>> texts_arg(const Command& command,
                                                                std::string_view key);
// The items of a list of whole numbers from 0 to 2^53. Nothing as above.
[[nodiscard]] std::optional<std::vector<std::uint64_t>> numbers_arg(const Command& command,
                                                                    std::string_view key);
// A Kind::Decimal argument. Nothing when it is absent, null or no such text.
[[nodiscard]] std::optional<std::int64_t> decimal_arg(const Command& command,
                                                      std::string_view key);

}  // namespace revenant::gateway
