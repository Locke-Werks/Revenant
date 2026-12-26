#include <algorithm>
#include <chrono>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/plugins/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

using Calls = std::vector<std::string>;

const std::string kAllow = "set_plugin_receivers true";
const std::string kRefuse = "set_plugin_receivers false";

struct Rig {
    std::unique_ptr<Part> part = make_plugins();
    test::FakeBench bench{*part};

    // What the engine was told since the last time.
    [[nodiscard]] Calls told() { return std::exchange(bench.engine.calls, {}); }
    void commanded(const std::string& op, std::string result)
    {
        webgate::Command command;
        command.op = op;
        part->commanded(bench, command, Outcome{.json = std::move(result)});
    }
};

[[nodiscard]] bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST_CASE("The published plugins examples are accepted or refused as they say", "[gateway][plugins]")
{
    fixtures::Cases cases;
    fixtures::add_plugins(cases);
    fixtures::check_cases(cases, plugins_operations());
}

TEST_CASE("The lists are the engine's, with its folder named once", "[gateway][plugins]")
{
    Rig rig;
    auto& vocoders = rig.bench.engine.vocoders;
    vocoders.scanned = true;
    vocoders.directory = R"(D:\Example\vocoders)";
    vocoders.status = R"(no vocoder: 1 file(s) in D:\Example\vocoders, none usable)";
    vocoders.files = {{.file = "a.dll",
                       .refusal = "load-failed",
                       .detail = "D:\\Example\\vocoders\\a.dll did\nnot load"}};
    auto done = rig.bench.send("listVocoders");
    REQUIRE(done.has_value());
    CHECK(done->json == R"({"directory":"D:\\Example\\vocoders",)"
                        R"("status":"no vocoder: 1 file(s) in vocoders, none usable",)"
                        R"("files":[{"file":"a.dll","loaded":false,"refusal":"load-failed",)"
                        R"("detail":"vocoders\\a.dll did not load","offers":[]}]})");

    done = rig.bench.send("listPlugins");
    REQUIRE(done.has_value());
    CHECK(has(done->json, "did not look for plugins"));

    rig.bench.engine.failing["engine_plugins"] = "not implemented";
    done = rig.bench.send("listPlugins");
    REQUIRE_FALSE(done.has_value());
    CHECK(done.error().code == code::kRefused);
    rig.bench.engine.failing["vocoder_plugins"] = "not implemented";
    CHECK_FALSE(rig.bench.send("listVocoders").has_value());
}

TEST_CASE("The lists are bounded", "[gateway][plugins]")
{
    const std::string longest(5'000, '\x01');
    rpc::VocoderOfferInfo offer{.name = longest, .kind = longest};
    offer.modes.assign(100, "dmr");
    rpc::VocoderPluginFile file{.file = longest, .refusal = longest, .detail = longest};
    file.offers.assign(40, offer);
    rpc::VocoderPlugins vocoders{.scanned = true, .directory = longest, .status = longest};
    vocoders.files.assign(70, file);
    const std::string json = vocoders_json(vocoders);
    CHECK(json.size() < 2'000'000);
    CHECK_FALSE(has(json, "\\u00"));
    vocoders.files.resize(1);  // as_args reads no more than a client may send
    CHECK(as_args(vocoders_json(vocoders)).has_value());

    rpc::EnginePlugins plugins{.scanned = true, .directory = "/", .status = "in / still"};
    plugins.files.assign(1'000, {.file = longest, .name = longest, .version = longest});
    CHECK(plugins_json(plugins).size() < 200'000);
    CHECK(has(plugins_json(plugins), "in / still"));
}

TEST_CASE("The choice about plugins' receivers is kept and applied again", "[gateway][plugins]")
{
    Rig rig;
    rig.part->started(rig.bench);
    CHECK(rig.told().empty());  // never chosen, so left as it is

    const auto done = rig.bench.send("setPluginReceivers", R"({"allowed":false})");
    REQUIRE(done.has_value());
    CHECK(done->json == R"({"allowed":false})");
    CHECK(rig.told() == Calls{kRefuse});

    rig.part->stopped();
    rig.part->started(rig.bench);
    CHECK(rig.told() == Calls{kRefuse});

    rig.part->leaving(rig.bench);
    CHECK(rig.told() == Calls{kAllow});
    rig.part->stopped();
    rig.part->reset();

    SECTION("the same client comes back")
    {
        rig.part->started(rig.bench);
        CHECK(rig.told() == Calls{kRefuse});
    }
    SECTION("another client has its own")
    {
        rig.bench.stored.clear();
        rig.part->started(rig.bench);
        rig.part->leaving(rig.bench);
        CHECK(rig.told().empty());
    }
    SECTION("a damaged one is no choice")
    {
        rig.bench.stored["plugins:receivers"] = "{";
        rig.part->started(rig.bench);
        CHECK(rig.told().empty());
    }
}

TEST_CASE("A refused change is not kept", "[gateway][plugins]")
{
    Rig rig;
    rig.part->started(rig.bench);
    rig.bench.engine.failing["set_plugin_receivers"] = "not implemented";
    const auto done = rig.bench.send("setPluginReceivers", R"({"allowed":false})");
    REQUIRE_FALSE(done.has_value());
    CHECK(done.error().code == code::kRefused);
    CHECK(rig.bench.stored.empty());
    static_cast<void>(rig.told());
    rig.part->tick(rig.bench, Part::Clock::time_point(1h));
    CHECK(rig.told().empty());
}

TEST_CASE("Auto DV and the client's choice both keep plugins off", "[gateway][plugins]")
{
    Rig rig;
    rig.part->started(rig.bench);
    REQUIRE(rig.bench.send("setPluginReceivers", R"({"allowed":false})").has_value());
    rig.commanded("autoDv", R"({"on":true,"follow":false})");
    static_cast<void>(rig.told());

    SECTION("refused stays refused when Auto DV ends")
    {
        rig.commanded("autoDv", R"({"on":false,"follow":false})");
        CHECK(rig.told() == Calls{kRefuse});
    }
    SECTION("also when following ends it")
    {
        rig.commanded("trunkFollow", R"({"vrx":1,"on":true,"maxFollowers":4,"autoDv":false})");
        CHECK(rig.told() == Calls{kRefuse});
    }
    SECTION("allowed waits for Auto DV to end")
    {
        REQUIRE(rig.bench.send("setPluginReceivers", R"({"allowed":true})").has_value());
        CHECK(std::ranges::find(rig.bench.engine.calls, kAllow) == rig.bench.engine.calls.end());
        static_cast<void>(rig.told());
        rig.part->stopped();
        rig.part->started(rig.bench);
        CHECK(rig.told() == Calls{kRefuse});
        rig.commanded("autoDv", R"({"on":false,"follow":false})");
        CHECK(rig.told().empty());  // the voice part allows them
    }
}
