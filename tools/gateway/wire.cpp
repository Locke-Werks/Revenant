#include "tools/gateway/wire.h"

#include <cmath>
#include <memory>
#include <utility>

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <kj/exception.h>

#include "tools/gateway/frames.h"

namespace revenant::gateway {

namespace {

using capnp::JsonValue;

[[nodiscard]] std::optional<JsonValue::Reader> field(JsonValue::Reader object, std::string_view key)
{
    for (const auto f : object.getObject()) {
        if (std::string_view(f.getName().begin(), f.getName().size()) == key) {
            return f.getValue();
        }
    }
    return std::nullopt;
}

}  // namespace

Refusal engine_refusal(const Error& error)
{
    std::string message = engine_sentence(error);
    switch (error.category) {
    case ErrorCategory::TimedOut:
        return {code::kTimeout, std::move(message)};
    case ErrorCategory::Unreachable:
    case ErrorCategory::Disconnected:
        return {code::kNoEngine, std::move(message)};
    default:
        return {code::kRefused, std::move(message)};
    }
}

Refusal unsaved_refusal(const Error& error)
{
    return {code::kRefused, unsaved_sentence(error)};
}

Expected<ParsedCommand> parse_client_message(std::string_view json)
{
    if (json.size() > kMaxClientFrame) {
        return fail("the message is too long");
    }
    try {
        capnp::MallocMessageBuilder message;
        capnp::JsonCodec codec;
        // Bounds the parser's stack on hostile input.
        codec.setMaxNestingDepth(16);
        const auto builder = message.initRoot<JsonValue>();
        codec.decodeRaw(kj::arrayPtr(json.data(), json.size()), builder);
        const JsonValue::Reader root = builder.asReader();
        if (root.which() != JsonValue::OBJECT) {
            return fail("the message is not an object");
        }

        ParsedCommand out;
        const auto id = field(root, "id");
        const double number = id && id->which() == JsonValue::NUMBER ? id->getNumber() : 0.0;
        if (!(number >= 1.0) || number > 9007199254740992.0 || number != std::floor(number)) {
            return fail("the message has no usable id");
        }
        out.command.id = static_cast<std::uint64_t>(number);

        const auto op = field(root, "op");
        if (!op || op->which() != JsonValue::STRING) {
            out.refusal = Refusal{code::kBadArgs, "The message names no operation."};
            return out;
        }
        out.command.op.assign(op->getString().begin(), op->getString().size());

        auto args = std::make_shared<capnp::MallocMessageBuilder>();
        const auto given = field(root, "args");
        if (!given) {
            args->initRoot<JsonValue>().initObject(0);
        } else if (given->which() == JsonValue::OBJECT) {
            args->setRoot(*given);
        } else {
            out.refusal = Refusal{code::kBadArgs, "args must be an object."};
            return out;
        }
        out.command.args = webgate::JsonArgs(std::move(args));
        return out;
    } catch (const kj::Exception&) {
        return fail("the message is not JSON");
    }
}

std::optional<webgate::Command> as_args(std::string_view json)
{
    auto parsed =
        parse_client_message(R"({"id":1,"op":"args","args":)" + std::string(json) + "}");
    if (!parsed || parsed->refusal) {
        return std::nullopt;
    }
    return std::move(parsed->command);
}

std::string ok_reply(std::uint64_t id, std::string_view result_json)
{
    return webgate::ok_reply(id, result_json);
}

std::string error_reply(std::uint64_t id, const Refusal& refusal)
{
    const std::string error = JsonObject()
                                  .add_string("code", refusal.code)
                                  .add_string("message", refusal.message)
                                  .str();
    return JsonObject().add_u64("id", id).add_bool("ok", false).add_raw("error", error).str();
}

std::string decimal(std::int64_t value) { return json_string(std::to_string(value)); }

std::string decimal_unsigned(std::uint64_t value) { return json_string(std::to_string(value)); }

}  // namespace revenant::gateway
