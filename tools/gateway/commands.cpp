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

constexpr Argument kRename[] = {{"name", Kind::Label, true, 0, 1024}};
constexpr Argument kOnOnly[] = {kOn};
constexpr Argument kLabelSource[] = {{"serial", Kind::Text, true, 0, 128},
                                     {"label", Kind::Label, true, 0, 128}};
constexpr Argument kOpenSource[] = {{"uri", Kind::Text, true, 0, 2048},
                                    {"centerHz", Kind::Whole, kOptional, 1, kHz},
                                    {"sampleRate", Kind::Whole, kOptional, 1, kMostSampleRate},
                                    {"format", Kind::Text, kOptional, 0, 8}};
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
    {"profileLearn", Kind::Flag, kOptional},
    {"profileReset", Kind::Flag, kOptional},
    {"split", Kind::Flag, kOptional},
};
constexpr Argument kNotch[] = {
    {"offsetHz", Kind::Whole, true, -kHz, kHz},
    {"widthHz", Kind::Whole, true, 10, 2000},
    {"depthDb", Kind::Number, true, 3, 80},
    {"on", Kind::Flag, true},
};

[[nodiscard]] std::optional<Refusal> check_open(const Command& command)
{
    constexpr std::string_view kFormats[] = {"cu8", "cs8", "cs16", "cs24", "cf32"};
    if (given(command, "format") &&
        std::ranges::find(kFormats, *command.get_string("format")) == std::end(kFormats)) {
        return bad("format must be one of cu8 cs8 cs16 cs24 cf32.");
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_view(const Command& command)
{
    const std::string view = *command.get_string("view");
    if (view != "main" && view != "lens") {
        return bad("view must be main or lens.");
    }
    if (command.op == "setView" && command.get_bool("on").value_or(true)) {
        for (const std::string_view key : {"centerHz", "spanHz", "widthPx"}) {
            if (!given(command, key)) {
                return bad(std::format("{} is missing.", key));
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_add(const Command& command)
{
    if (auto refusal = check_edges(command)) {
        return refusal;
    }
    if (const auto noise = object_arg(command, "noise")) {
        rpc::VrxParams scratch;
        if (auto refusal = apply_noise(*noise, scratch)) {
            return refusal;
        }
    }
    if (const auto mix = object_arg(command, "mix")) {
        return check_all(*mix, kSetMix);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_mix(const Command& command)
{
    if (!given(command, "vrx") &&
        (!given(command, "voiceGainDb") || given(command, "gainDb") || given(command, "muted") ||
         given(command, "solo") || given(command, "spatial"))) {
        return bad("setMix needs vrx, or voiceGainDb alone.");
    }
    return std::nullopt;
}

constexpr Operation kOperations[] = {
    {"unpair", {}},
    {"rename", kRename},
    {"pong", {}},
    {"takeOver", {}, true},
    {"release", {}},
    {"exit", {}, true},
    {"foreground", kOnOnly},
    {"engineInfo", {}},
    {"restartEngine", {}, true},
    {"streamStats", {}},
    {"listSources", {}, true},
    {"labelSource", kLabelSource},
    {"openSource", kOpenSource, true, check_open},
    {"closeSource", {}, true},
    {"setCenter", kSetCenter},
    {"setGain", kSetGain},
    {"setGainAuto", kSetGainAuto},
    {"setView", kSetView, false, check_view},
    {"history", kHistory, false, check_view},
    {"addVrx", kAddVrx, false, check_add},
    {"removeVrx", kVrxOnly},
    {"tune", kTune},
    {"setMode", kSetMode},
    {"setBandwidth", kSetBandwidth},
    {"setEdges", kSetEdges, false, check_edges},
    {"setSquelch", kSetSquelch},
    {"setAgc", kSetAgc},
    {"setMix", kSetMix, false, check_mix},
    {"passband", kPassband},
    {"audio", kAudio},
    {"setSetting", kSetSetting},
};


}  // namespace

std::span<const Operation> base_operations() { return kOperations; }

std::optional<Refusal> check_args(const Command& command, const Operation* operation)
{
    if (operation == nullptr) {
        return Refusal{code::kUnknownOp,
                       std::format("This gateway has no operation called {}.",
                                   std::string_view(command.op).substr(0, 64))};
    }
    if (auto refusal = check_all(command, operation->arguments)) {
        return refusal;
    }
    return operation->check != nullptr ? operation->check(command) : std::nullopt;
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
    // Presses and not settings: the engine acts when a count moves.
    params.profile_learn_count += noise.get_bool("profileLearn").value_or(false) ? 1U : 0U;
    params.profile_reset_count += noise.get_bool("profileReset").value_or(false) ? 1U : 0U;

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
        notch.args = base::JsonArgs(std::move(message));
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
