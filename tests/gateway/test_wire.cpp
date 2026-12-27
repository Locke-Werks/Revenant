#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>

#include "tests/gateway/fixtures.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/events.h"
#include "tools/gateway/parts/parts.h"
#include "tools/gateway/wire.h"

using namespace revenant;
using namespace revenant::gateway;

namespace {

[[nodiscard]] std::filesystem::path fixture_dir()
{
    return std::filesystem::path(REVENANT_SOURCE_DIR) / "tests" / "gateway" / "fixtures";
}

[[nodiscard]] std::string read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(in), {}};
    if (path.extension() != ".bin") {
        std::erase(text, '\r');  // a checkout may have the platform's line ends
    }
    return text;
}

[[nodiscard]] ParsedCommand parsed(std::string_view json)
{
    auto out = parse_client_message(json);
    REQUIRE(out.has_value());
    return std::move(*out);
}

[[nodiscard]] const std::vector<Operation>& operations()
{
    static const std::vector<Operation> all = [] {
        std::vector<Operation> out = part_operations();
        const auto base = base_operations();
        out.insert(out.end(), base.begin(), base.end());
        return out;
    }();
    return all;
}

[[nodiscard]] const Operation* known(std::string_view op)
{
    const auto it = std::ranges::find(operations(), op, &Operation::op);
    return it == operations().end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE("The published fixtures are what this code makes", "[gateway][fixtures]")
{
    for (const auto& [name, contents] : fixtures::all_files()) {
        INFO(name);
        const auto path = fixture_dir() / name;
        REQUIRE(std::filesystem::exists(path));
        // Not CHECK(a == b), which would print kilobytes of colour table.
        const bool same = read_file(path) == contents;
        CHECK(same);
    }
}

TEST_CASE("Every command in a published session is one this code reads", "[gateway][fixtures]")
{
    int files = 0;
    int commands = 0;
    for (const auto& entry : std::filesystem::directory_iterator(fixture_dir() / "sessions")) {
        ++files;
        std::ifstream in(entry.path());
        for (std::string line; std::getline(in, line);) {
            INFO(entry.path().filename().string() << ": " << line);
            const auto message = as_args(line);
            REQUIRE(message.has_value());
            const auto json = line.find(R"("json":)");
            if (json == std::string::npos || message->get_string("from").value_or("") != "client") {
                continue;
            }
            const auto command = parse_client_message(
                std::string_view(line).substr(json + 7, line.size() - json - 8));
            REQUIRE(command.has_value());
            CHECK_FALSE(command->refusal.has_value());
            ++commands;
        }
    }
    CHECK(files == 3);
    CHECK(commands == 10);
}

TEST_CASE("Write the fixtures", "[.write-fixtures]")
{
    for (const auto& [name, contents] : fixtures::all_files()) {
        const auto path = fixture_dir() / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << contents;
    }
}

TEST_CASE("Each command example is accepted or refused as published", "[gateway][fixtures]")
{
    std::set<std::string> seen;
    for (const fixtures::CommandCase& c : fixtures::command_cases()) {
        INFO(c.name << ": " << c.message);
        const ParsedCommand p = parsed(c.message);
        const auto refusal = p.refusal ? p.refusal : check_args(p.command, known(p.command.op));
        if (c.error.empty()) {
            CHECK_FALSE(refusal.has_value());
            CHECK((known(p.command.op) != nullptr));
            seen.insert(p.command.op);
        } else {
            REQUIRE(refusal.has_value());
            CHECK(refusal->code == c.error);
            CHECK_FALSE(refusal->message.empty());
            CHECK((c.error != code::kUnknownOp || known(p.command.op) == nullptr));
        }
    }
    std::set<std::string_view> names;
    for (const Operation& operation : operations()) {
        INFO(operation.op);
        CHECK(names.insert(operation.op).second);
        CHECK(seen.contains(std::string(operation.op)));
    }
}

TEST_CASE("A message without a usable id cannot be answered", "[gateway][wire]")
{
    for (const std::string_view text :
         {"", "{", "[]", "7", R"({"op":"pong"})", R"({"id":0,"op":"pong"})",
          R"({"id":-1,"op":"pong"})", R"({"id":1.5,"op":"pong"})", R"({"id":"1","op":"pong"})",
          R"({"id":1e300,"op":"pong"})"}) {
        INFO(text);
        CHECK_FALSE(parse_client_message(text).has_value());
    }
    CHECK_FALSE(parse_client_message(std::string(100'000, '[')).has_value());

    CHECK(parsed(R"({"id":4})").refusal->code == code::kBadArgs);
    CHECK(parsed(R"({"id":4,"op":"pong","args":3})").refusal->code == code::kBadArgs);
    CHECK_FALSE(parsed(R"({"id":4,"op":"pong","new":3})").refusal.has_value());
}

TEST_CASE("The engine's failures become the protocol's codes", "[gateway][wire]")
{
    CHECK(engine_refusal(Error("x", ErrorCategory::TimedOut)).code == code::kTimeout);
    CHECK(engine_refusal(Error("x", ErrorCategory::Disconnected)).code == code::kNoEngine);
    const Refusal other = engine_refusal(Error("The tuner stops at 1766 MHz."));
    CHECK(other.code == code::kRefused);
    CHECK(error_reply(7, other) ==
          R"({"id":7,"ok":false,"error":{"code":"refused","message":"The tuner stops at 1766 MHz."}})");
}

TEST_CASE("What the engine says is worded for a person", "[gateway][wire]")
{
    const auto said = [](std::string_view raw) { return engine_refusal(Error(std::string(raw))).message; };
    CHECK(said("set_vrx_params: remote exception: Engine::set_vrx_params: place: a notch at +0 Hz "
               "from the carrier lands on no audio frequency in nfm: 0 to 0 Hz") ==
          "A notch cannot be set at 0 Hz from the carrier: nothing there can be heard in NFM.");
    CHECK(said("set_vrx_params: remote exception: Engine::set_vrx_params: place: the noise blanker "
               "is not offered on wfm: x") ==
          "The noise blanker cannot be used in WFM: there is no sound for it to work on.");
    CHECK(said("set_vrx_params: remote exception: Engine::set_vrx_params: place: a noise blanker "
               "threshold of 99 dB is outside [6, 40]") ==
          "The noise blanker's threshold has to be between 6 and 40 dB.");
    CHECK(said("subscribe_decoded: there is no decoder called \"x\"") ==
          "The engine has no decoder called x.");

    // One nobody has worded names the call and not the engine's insides.
    CHECK(said("set_source_gain: remote exception: Rtl::gain: -9") ==
          "The engine could not set the gain. The gateway's log says why.");
    CHECK(said("remote exception: Engine::x: y") ==
          "The engine refused that. The gateway's log says why.");
    CHECK(engine_sentence("Engine::x: y", "The decoder stopped.") ==
          "The decoder stopped. The gateway's log says why.");
    CHECK(engine_sentence(Error("info: z", ErrorCategory::TimedOut)) ==
          "The engine did not answer in time.");

    // The gateway's own stay, and nothing stays nothing.
    CHECK(engine_sentence("No radio is open.") == "No radio is open.");
    CHECK(engine_sentence("").empty());

    const Refusal unsaved = unsaved_refusal(Error("devices.json: access is denied"));
    CHECK(unsaved.code == code::kRefused);
    CHECK(unsaved.message ==
          "This computer could not save the change. The gateway's log says why.");
}

TEST_CASE("Noise settings go over a receiver's own and leave the rest", "[gateway][commands]")
{
    rpc::VrxParams params;
    params.nr_enabled = true;
    const ParsedCommand p = parsed(
        R"({"id":1,"op":"addVrx","args":{"hz":1,"noise":{"blanker":true,"blankerDb":20,)"
        R"("notches":[{"offsetHz":-400,"widthHz":50,"depthDb":30,"on":true}]}}})");
    const auto noise = object_arg(p.command, "noise");
    REQUIRE(noise.has_value());
    REQUIRE_FALSE(apply_noise(*noise, params).has_value());
    CHECK(params.nr_enabled);
    CHECK(params.nb_enabled);
    CHECK(params.nb_threshold_db == 20.0);
    CHECK(params.notches[0].hz == -400);
    CHECK(params.notch_enabled);
    CHECK_FALSE(params.notches[1].enabled);
}

TEST_CASE("Edges follow the mode when only a width is given", "[gateway][events]")
{
    rpc::VrxParams p;
    rpc::VrxPlacement placement;
    placement.channel_rate = 48'000;
    placement.residual = {-2'000, 1};
    placement.granted_low = -7;
    placement.granted_high = 7;
    CHECK(edge_limit(placement) == 22'000);

    p.bandwidth = 3'000;
    p.demod = rpc::Demod::Usb;
    CHECK(asked_edges(p, placement).low == 0);
    CHECK(asked_edges(p, placement).high == 3'000);
    p.demod = rpc::Demod::Lsb;
    CHECK(asked_edges(p, placement).low == -3'000);
    p.demod = rpc::Demod::Am;
    CHECK(asked_edges(p, placement).high == 1'500);
    p.bandwidth = 0;
    CHECK(asked_edges(p, placement).high == 7);
    p.passband_low = 100;
    p.passband_high = 900;
    CHECK(asked_edges(p, placement).low == 100);
}

TEST_CASE("The strongest tracks are kept and the rest are counted", "[gateway][events]")
{
    rpc::DetectionList list;
    for (int i = 0; i < 10; ++i) {
        rpc::Detection d;
        d.id = static_cast<std::uint64_t>(i);
        d.center_hz = 1000 - i;
        d.snr_2500_db = i;
        d.state = i == 9 ? rpc::TrackState::Merged : rpc::TrackState::Live;
        list.detections.push_back(d);
    }
    const std::string json = detections_event(
        list, 2, [](const rpc::Detection&) { return true; }, [](std::uint64_t) { return 0; });
    CHECK(json.find(R"("id":"8")") != std::string::npos);
    CHECK(json.find(R"("id":"7")") != std::string::npos);
    CHECK(json.find(R"("id":"6")") == std::string::npos);
    CHECK(json.find(R"("id":"9")") == std::string::npos);
    CHECK(json.find(R"("total":9)") != std::string::npos);
}
