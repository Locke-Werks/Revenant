#include "tools/gateway/arguments.h"

#include <charconv>
#include <cmath>
#include <format>
#include <memory>

#include <capnp/message.h>

#include "tools/gateway/commands.h"

namespace revenant::gateway {

using capnp::JsonValue;

namespace {

[[nodiscard]] Command nested(const Command& from, JsonValue::Reader object)
{
    auto message = std::make_shared<capnp::MallocMessageBuilder>();
    message->setRoot(object);
    Command out;
    out.id = from.id;
    out.op = from.op;
    out.args = webgate::JsonArgs(std::move(message));
    return out;
}

// Every item of a list through `read`, or nothing when one does not fit.
template <class T, class Read>
[[nodiscard]] std::optional<std::vector<T>> items_of(const Command& command, std::string_view key,
                                                     Read&& read)
{
    const auto value = value_of(command, key);
    if (!value || value->which() != JsonValue::ARRAY) {
        return std::nullopt;
    }
    std::vector<T> out;
    for (const auto item : value->getArray()) {
        std::optional<T> one = read(item);
        if (!one) {
            return std::nullopt;
        }
        out.push_back(std::move(*one));
    }
    return out;
}

}  // namespace

std::optional<JsonValue::Reader> value_of(const Command& command,
                                                        std::string_view key)
{
    const JsonValue::Reader root = command.args.reader();
    if (root.which() != JsonValue::OBJECT) {
        return std::nullopt;
    }
    for (const auto field : root.getObject()) {
        if (std::string_view(field.getName().begin(), field.getName().size()) == key) {
            return field.getValue();
        }
    }
    return std::nullopt;
}

Refusal bad(std::string message)
{
    return Refusal{code::kBadArgs, std::move(message)};
}

std::optional<Refusal> check(const Command& command, const Argument& a)
{
    const auto value = value_of(command, a.name);
    // Null is the same as absent, except for an argument that may be anything,
    // where it means something of its own.
    if (!value || (value->which() == JsonValue::NULL_ && a.kind != Kind::Any)) {
        return a.required ? std::optional(bad(std::format("{} is missing.", a.name)))
                          : std::nullopt;
    }
    switch (a.kind) {
    case Kind::Whole:
    case Kind::Number: {
        const double v = value->which() == JsonValue::NUMBER ? value->getNumber() : NAN;
        const bool whole = a.kind == Kind::Whole;
        if (!(v >= a.least && v <= a.most) || (whole && v != std::floor(v))) {
            return bad(std::format("{} must be a {}number from {} to {}.", a.name,
                                   whole ? "whole " : "", a.least, a.most));
        }
        return std::nullopt;
    }
    case Kind::Text:
    case Kind::Label: {
        const bool text = value->which() == JsonValue::STRING;
        const std::size_t size = text ? value->getString().size() : 0;
        if (!text || (a.kind == Kind::Text && size == 0) || static_cast<double>(size) > a.most) {
            return bad(std::format("{} must be text of at most {} bytes{}.", a.name, a.most,
                                   a.kind == Kind::Text ? ", and not empty" : ""));
        }
        return std::nullopt;
    }
    case Kind::Flag:
        return value->which() == JsonValue::BOOLEAN
                   ? std::nullopt
                   : std::optional(bad(std::format("{} must be true or false.", a.name)));
    case Kind::Decimal: {
        const auto v = decimal_arg(command, a.name);
        if (!v || static_cast<double>(*v) < a.least || static_cast<double>(*v) > a.most) {
            return bad(std::format("{} must be a whole number from {:.0f} to {:.0f}, as text.",
                                   a.name, a.least, a.most));
        }
        return std::nullopt;
    }
    case Kind::List:
        return value->which() == JsonValue::ARRAY &&
                       static_cast<double>(value->getArray().size()) <= a.most
                   ? std::nullopt
                   : std::optional(bad(std::format("{} must be a list of at most {}.", a.name,
                                                   a.most)));
    case Kind::Object:
        return value->which() == JsonValue::OBJECT
                   ? std::nullopt
                   : std::optional(bad(std::format("{} must be an object.", a.name)));
    case Kind::Mode:
        return command.get_string(a.name) && mode_from(*command.get_string(a.name))
                   ? std::nullopt
                   : std::optional(bad("mode must be one of raw am sam nfm wfm usb lsb dsb cw "
                                       "p25p1 dmr dstar tetra."));
    case Kind::Any:
        break;
    }
    return std::nullopt;
}

std::optional<Refusal> check_all(const Command& command,
                                               std::span<const Argument> arguments)
{
    for (const Argument& a : arguments) {
        if (auto refusal = check(command, a)) {
            return refusal;
        }
    }
    return std::nullopt;
}

bool given(const Command& command, std::string_view key)
{
    const auto value = value_of(command, key);
    return value && value->which() != JsonValue::NULL_;
}

std::optional<Command> object_arg(const Command& command, std::string_view key)
{
    const auto value = value_of(command, key);
    if (!value || value->which() != JsonValue::OBJECT) {
        return std::nullopt;
    }
    return nested(command, *value);
}

std::optional<std::vector<Command>> objects_arg(const Command& command, std::string_view key)
{
    return items_of<Command>(command, key, [&](JsonValue::Reader item) {
        return item.which() == JsonValue::OBJECT ? std::optional(nested(command, item))
                                                 : std::nullopt;
    });
}

std::optional<std::vector<std::string>> texts_arg(const Command& command, std::string_view key)
{
    return items_of<std::string>(command, key, [](JsonValue::Reader item) {
        return item.which() == JsonValue::STRING
                   ? std::optional<std::string>(std::in_place, item.getString().begin(),
                                                item.getString().size())
                   : std::nullopt;
    });
}

std::optional<std::vector<std::uint64_t>> numbers_arg(const Command& command, std::string_view key)
{
    return items_of<std::uint64_t>(
        command, key, [](JsonValue::Reader item) -> std::optional<std::uint64_t> {
            const double v = item.which() == JsonValue::NUMBER ? item.getNumber() : -1.0;
            if (!(v >= 0.0 && v <= 9007199254740992.0) || v != std::floor(v)) {
                return std::nullopt;
            }
            return static_cast<std::uint64_t>(v);
        });
}

std::optional<std::int64_t> decimal_arg(const Command& command, std::string_view key)
{
    const auto value = value_of(command, key);
    if (!value || value->which() != JsonValue::STRING) {
        return std::nullopt;
    }
    const std::string_view text(value->getString().begin(), value->getString().size());
    std::int64_t out = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    if (error != std::errc() || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return out;
}

}  // namespace revenant::gateway
