#include "tools/gateway/commands.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <memory>
#include <span>

#include <capnp/message.h>

namespace revenant::gateway {

namespace {

using capnp::JsonValue;

enum class Kind : std::uint8_t {
    Whole,   // a whole number in [least, most]
    Number,  // any finite number in [least, most]
    Text,    // a string of 1 to `most` bytes
    Label,   // a string of 0 to `most` bytes
    Flag,
    Object,
    Mode,
    Any,     // checked where it is used
};

struct Argument {
    std::string_view name;
    Kind kind = Kind::Any;
    bool required = true;
    double least = 0.0;
    double most = 0.0;
};

constexpr bool kOptional = false;
constexpr double kHz = static_cast<double>(kMaxHz);
constexpr double kId = 4294967295.0;

constexpr Argument kVrx{"vrx", Kind::Whole, true, 1.0, kId};
constexpr Argument kOn{"on", Kind::Flag};

constexpr Argument kRename[] = {{"name", Kind::Label, true, 0, 1024}};
constexpr Argument kOnOnly[] = {kOn};
constexpr Argument kLabelSource[] = {{"serial", Kind::Text, true, 0, 128},
                                     {"label", Kind::Label, true, 0, 128}};
constexpr Argument kOpenSource[] = {{"uri", Kind::Text, true, 0, 2048}};
constexpr Argument kSetCenter[] = {{"hz", Kind::Whole, true, 0, kHz}};
constexpr Argument kSetGain[] = {{"stage", Kind::Text, true, 0, 64},
                                 {"db", Kind::Number, true, -200, 200}};
constexpr Argument kSetGainAuto[] = {{"stage", Kind::Text, true, 0, 64}, kOn};
constexpr Argument kSetView[] = {{"view", Kind::Text, true, 0, 16},
                                 {"on", Kind::Flag, kOptional},
                                 {"centerHz", Kind::Number, kOptional, -kHz, kHz},
                                 {"spanHz", Kind::Number, kOptional, 1, kHz},
                                 {"widthPx", Kind::Whole, kOptional, kLeastWidthPx, kMostWidthPx},
                                 {"maxRate", Kind::Number, kOptional, 1, 240}};
constexpr Argument kHistory[] = {{"view", Kind::Text, true, 0, 16},
                                 {"rows", Kind::Whole, true, 1, kMostHistoryRows}};
constexpr Argument kAddVrx[] = {{"hz", Kind::Whole, true, 0, kHz},
                                {"mode", Kind::Mode, kOptional},
                                {"lowHz", Kind::Whole, kOptional, -kHz, kHz},
                                {"highHz", Kind::Whole, kOptional, -kHz, kHz},
                                {"bandwidthHz", Kind::Whole, kOptional, 0, kHz},
                                {"squelchDbfs", Kind::Number, kOptional, kSquelchOpen, 100},
                                {"noise", Kind::Object, kOptional},
                                {"mix", Kind::Object, kOptional},
                                {"replay", Kind::Flag, kOptional},
                                {"n", Kind::Whole, kOptional, 1, 999}};
constexpr Argument kVrxOnly[] = {kVrx};
constexpr Argument kTune[] = {kVrx, {"hz", Kind::Whole, true, 0, kHz}};
constexpr Argument kSetMode[] = {kVrx, {"mode", Kind::Mode}};
constexpr Argument kSetBandwidth[] = {kVrx, {"hz", Kind::Whole, true, 0, kHz}};
constexpr Argument kSetEdges[] = {kVrx,
                                  {"lowHz", Kind::Whole, true, -kHz, kHz},
                                  {"highHz", Kind::Whole, true, -kHz, kHz}};
constexpr Argument kSetSquelch[] = {kVrx, {"dbfs", Kind::Number, true, kSquelchOpen, 100}};
constexpr Argument kSetAgc[] = {kVrx,
                                kOn,
                                {"attackMs", Kind::Number, kOptional, 0.1, 10'000},
                                {"decayMs", Kind::Number, kOptional, 0.1, 60'000}};
constexpr Argument kSetMix[] = {{"vrx", Kind::Whole, kOptional, 1, kId},
                                {"gainDb", Kind::Number, kOptional, kMixLeastDb, kMixMostDb},
                                {"muted", Kind::Flag, kOptional},
                                {"solo", Kind::Flag, kOptional},
                                {"spatial", Kind::Flag, kOptional},
                                {"voiceGainDb", Kind::Number, kOptional, 0, kVoiceGainMostDb}};
constexpr Argument kPassband[] = {kVrx,
                                  kOn,
                                  {"raw", Kind::Flag, kOptional},
                                  {"audio", Kind::Flag, kOptional},
                                  {"symbols", Kind::Flag, kOptional}};
constexpr Argument kAudio[] = {
    kOn, {"vrx", Kind::Whole, kOptional, 1, kId}, {"stereo", Kind::Flag, kOptional}};
constexpr Argument kSetSetting[] = {{"name", Kind::Text, true, 0, 64}, {"value", Kind::Any}};

struct Operation {
    std::string_view op;
    std::span<const Argument> arguments;
};

constexpr Operation kOperations[] = {
    {"unpair", {}},
    {"rename", kRename},
    {"pong", {}},
    {"takeOver", {}},
    {"release", {}},
    {"foreground", kOnOnly},
    {"engineInfo", {}},
    {"restartEngine", {}},
    {"streamStats", {}},
    {"listSources", {}},
    {"labelSource", kLabelSource},
    {"openSource", kOpenSource},
    {"closeSource", {}},
    {"setCenter", kSetCenter},
    {"setGain", kSetGain},
    {"setGainAuto", kSetGainAuto},
    {"setView", kSetView},
    {"history", kHistory},
    {"addVrx", kAddVrx},
    {"removeVrx", kVrxOnly},
    {"tune", kTune},
    {"setMode", kSetMode},
    {"setBandwidth", kSetBandwidth},
    {"setEdges", kSetEdges},
    {"setSquelch", kSetSquelch},
    {"setAgc", kSetAgc},
    {"setMix", kSetMix},
    {"passband", kPassband},
    {"audio", kAudio},
    {"setSetting", kSetSetting},
};

// Named by the protocol and served by a later version of the gateway.
constexpr std::string_view kLaterOps[] = {
    "setPace",          "setLoop",          "getCalibration",   "setCalibration",
    "setRadioNoise",    "setDetection",     "setNoise",         "setAft",
    "setAutoFilter",    "setVrxTranscribe", "setTranscription", "listDecoders",
    "setDecoders",      "widebandDecode",   "setRdsRegion",     "listImages",
    "getImage",         "clearImages",      "autoDv",           "autoVoice",
    "trunkFollow",      "setTrunkRules",    "setTrunkAliases",  "clearCalls",
    "listRecordings",   "captureCatalog",   "captureSearch",    "captureOccupancy",
    "captureSettings",  "setTimeShift",     "startReplay",      "stopReplay",
    "listMemories",     "saveMemory",       "deleteMemory",     "importMemories",
    "exportMemories",   "listVocoders",     "listPlugins",      "setPluginReceivers",
};

struct ModeName {
    std::string_view name;
    rpc::Demod demod;
};
constexpr ModeName kModes[] = {
    {"raw", rpc::Demod::Raw},     {"am", rpc::Demod::Am},     {"sam", rpc::Demod::Sam},
    {"nfm", rpc::Demod::Nfm},     {"wfm", rpc::Demod::Wfm},   {"usb", rpc::Demod::Usb},
    {"lsb", rpc::Demod::Lsb},     {"dsb", rpc::Demod::Dsb},   {"cw", rpc::Demod::Cw},
    {"p25p1", rpc::Demod::P25p1}, {"dmr", rpc::Demod::Dmr},   {"dstar", rpc::Demod::Dstar},
    {"tetra", rpc::Demod::Tetra},
};

[[nodiscard]] std::optional<JsonValue::Reader> value_of(const Command& command,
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

[[nodiscard]] Refusal bad(std::string message)
{
    return Refusal{code::kBadArgs, std::move(message)};
}

[[nodiscard]] std::optional<Refusal> check(const Command& command, const Argument& a)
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

[[nodiscard]] std::optional<Refusal> check_all(const Command& command,
                                               std::span<const Argument> arguments)
{
    for (const Argument& a : arguments) {
        if (auto refusal = check(command, a)) {
            return refusal;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_edges(const Command& command)
{
    if (given(command, "lowHz") != given(command, "highHz")) {
        return bad("lowHz and highHz go together.");
    }
    if (given(command, "lowHz") && !(*command.get_i64("lowHz") < *command.get_i64("highHz"))) {
        return bad("lowHz must be below highHz.");
    }
    return std::nullopt;
}

constexpr Argument kNoise[] = {
    {"blanker", Kind::Flag, kOptional},
    {"blankerDb", Kind::Number, kOptional, 3, 40},
    {"autoNotch", Kind::Flag, kOptional},
    {"reduction", Kind::Flag, kOptional},
    {"reductionStrength", Kind::Number, kOptional, 0, 1},
    {"profile", Kind::Flag, kOptional},
    {"profileDb", Kind::Number, kOptional, 0, 20},
    {"profileAutoLearn", Kind::Flag, kOptional},
    {"split", Kind::Flag, kOptional},
};
constexpr Argument kNotch[] = {
    {"offsetHz", Kind::Whole, true, -kHz, kHz},
    {"widthHz", Kind::Whole, true, 10, 2000},
    {"depthDb", Kind::Number, true, 3, 80},
    {"on", Kind::Flag, true},
};

}  // namespace

std::optional<Refusal> check_args(const Command& command)
{
    const auto it = std::ranges::find(kOperations, std::string_view(command.op), &Operation::op);
    if (it == std::end(kOperations)) {
        return Refusal{code::kUnknownOp,
                       std::format("This gateway has no operation called {}.",
                                   std::string_view(command.op).substr(0, 64))};
    }
    if (auto refusal = check_all(command, it->arguments)) {
        return refusal;
    }

    const std::string_view op = command.op;
    if (op == "setView" || op == "history") {
        const std::string view = *command.get_string("view");
        if (view != "main" && view != "lens") {
            return bad("view must be main or lens.");
        }
    }
    if (op == "setView" && command.get_bool("on").value_or(true)) {
        for (const std::string_view key : {"centerHz", "spanHz", "widthPx"}) {
            if (!given(command, key)) {
                return bad(std::format("{} is missing.", key));
            }
        }
    }
    if (op == "addVrx" || op == "setEdges") {
        if (auto refusal = check_edges(command)) {
            return refusal;
        }
    }
    if (op == "addVrx") {
        if (const auto noise = object_arg(command, "noise")) {
            rpc::VrxParams scratch;
            if (auto refusal = apply_noise(*noise, scratch)) {
                return refusal;
            }
        }
        if (const auto mix = object_arg(command, "mix")) {
            if (auto refusal = check_all(*mix, kSetMix)) {
                return refusal;
            }
        }
    }
    if (op == "setMix" && !given(command, "vrx")) {
        if (!given(command, "voiceGainDb") || given(command, "gainDb") ||
            given(command, "muted") || given(command, "solo") || given(command, "spatial")) {
            return bad("setMix needs vrx, or voiceGainDb alone.");
        }
    }
    return std::nullopt;
}

bool is_protocol_op(std::string_view op)
{
    return op == "pair" || op == "auth" || is_served_op(op) ||
           std::ranges::find(kLaterOps, op) != std::end(kLaterOps);
}

std::string_view mode_name(rpc::Demod demod)
{
    const auto it = std::ranges::find(kModes, demod, &ModeName::demod);
    return it == std::end(kModes) ? "raw" : it->name;
}

std::optional<rpc::Demod> mode_from(std::string_view name)
{
    const auto it = std::ranges::find(kModes, name, &ModeName::name);
    return it == std::end(kModes) ? std::nullopt : std::optional(it->demod);
}

std::optional<Command> object_arg(const Command& command, std::string_view key)
{
    const auto value = value_of(command, key);
    if (!value || value->which() != JsonValue::OBJECT) {
        return std::nullopt;
    }
    auto message = std::make_shared<capnp::MallocMessageBuilder>();
    message->setRoot(*value);
    Command out;
    out.id = command.id;
    out.op = command.op;
    out.args = webgate::JsonArgs(std::move(message));
    return out;
}

bool given(const Command& command, std::string_view key)
{
    const auto value = value_of(command, key);
    return value && value->which() != JsonValue::NULL_;
}

std::optional<Refusal> apply_noise(const Command& noise, rpc::VrxParams& params)
{
    if (auto refusal = check_all(noise, kNoise)) {
        return refusal;
    }
    const auto flag = [&](std::string_view key, bool& into) {
        into = noise.get_bool(key).value_or(into);
    };
    const auto number = [&](std::string_view key, double& into) {
        into = noise.get_double(key).value_or(into);
    };
    flag("blanker", params.nb_enabled);
    number("blankerDb", params.nb_threshold_db);
    flag("autoNotch", params.auto_notch_enabled);
    flag("reduction", params.nr_enabled);
    number("reductionStrength", params.nr_strength);
    flag("profile", params.profile_enabled);
    number("profileDb", params.profile_strength_db);
    flag("profileAutoLearn", params.profile_auto_learn);
    flag("split", params.display_split);

    const auto notches = value_of(noise, "notches");
    if (!notches || notches->which() == JsonValue::NULL_) {
        return std::nullopt;
    }
    if (notches->which() != JsonValue::ARRAY || notches->getArray().size() > rpc::kMaxNotches) {
        return bad(std::format("notches must be a list of at most {}.", rpc::kMaxNotches));
    }
    std::array<rpc::NotchEntry, rpc::kMaxNotches> entries{};
    std::size_t i = 0;
    for (const auto item : notches->getArray()) {
        if (item.which() != JsonValue::OBJECT) {
            return bad("a notch must be an object.");
        }
        auto message = std::make_shared<capnp::MallocMessageBuilder>();
        message->setRoot(item);
        Command notch;
        notch.args = webgate::JsonArgs(std::move(message));
        if (auto refusal = check_all(notch, kNotch)) {
            return refusal;
        }
        entries[i++] = rpc::NotchEntry{*notch.get_bool("on"), *notch.get_i64("offsetHz"),
                                       *notch.get_double("depthDb"), *notch.get_i64("widthHz")};
    }
    params.notches = entries;
    // The first notch has fields of its own from before there were four.
    params.notch_enabled = entries[0].enabled;
    params.notch_hz = entries[0].hz;
    params.notch_depth_db = entries[0].depth_db;
    params.notch_width_hz = entries[0].width_hz;
    return std::nullopt;
}

}  // namespace revenant::gateway
