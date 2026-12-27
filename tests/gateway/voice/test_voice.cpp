#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <memory>
#include <string>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/gateway/support/hostile.h"
#include "tools/gateway/parts/voice/aliases.h"
#include "tools/gateway/parts/voice/call_rows.h"
#include "tools/gateway/parts/voice/part.h"
#include "tools/gateway/parts/voice/rules.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t kNoonMs = fixtures::kNoonNs / 1'000'000;

struct Stage {
    std::int64_t wall = kNoonMs;
    std::unique_ptr<Part> part = make_voice({.wall_ms = [this] { return wall; }});
    test::FakeBench bench{*part};
    Part::Clock::time_point now = Part::Clock::time_point{} + 1h;

    Stage() { start(); }

    void start()
    {
        part->started(bench);
        part->tick(bench, now);
    }
    void restart()
    {
        bench.connected = false;
        part->stopped();
        bench.connected = true;
        bench.engine.calls.clear();
        for (auto& [vrx, id] : bench.engine_ids) {
            const auto params = bench.held.at(vrx).params;
            bench.engine.receivers.erase(id);
            id = *bench.engine.add_vrx(params, rpc::VrxLifetime::Session);
        }
        start();
    }
    void pass(std::chrono::milliseconds time)
    {
        now += time;
        wall += time.count();
        part->tick(bench, now);
    }
    std::uint32_t add(std::int64_t hz, rpc::Demod mode)
    {
        const auto vrx = bench.add(hz, mode);
        part->receivers_changed(bench);
        return vrx;
    }
    std::string send(std::string_view op, std::string_view args = "{}")
    {
        const auto done = bench.send(op, args);
        INFO(op << " " << args << ": " << (done ? "" : done.error().message));
        REQUIRE(done.has_value());
        return done->json;
    }
    std::string refused(std::string_view op, std::string_view args = "{}")
    {
        const auto done = bench.send(op, args);
        REQUIRE_FALSE(done.has_value());
        CHECK_FALSE(done.error().message.empty());
        return std::string(done.error().code);
    }
    std::string follow(std::uint32_t vrx)
    {
        auto reply = send("trunkFollow", std::format(R"({{"vrx":{},"on":true}})", vrx));
        bench.engine.trunk.enabled = true;
        bench.engine.trunk.control_vrx = bench.engine_ids.at(vrx);
        bench.engine.trunk.max_followers = 2;
        bench.engine.trunk.rules = bench.engine.trunk_rules;
        return reply;
    }
    void detect(std::vector<rpc::Detection> found)
    {
        if (part->wants_detections()) {
            rpc::DetectionList list;
            list.detections = std::move(found);
            part->detections(bench, list, 0);
        }
    }
    void decode(std::uint32_t vrx, std::string kind, std::vector<rpc::DecodedField> fields)
    {
        rpc::DecodedMessage m;
        m.vrx = bench.engine_ids.at(vrx);
        m.decoder = "p25p1";
        m.kind = std::move(kind);
        m.fields = std::move(fields);
        part->decoded(bench, vrx, m, wall * 1'000'000);
    }
    void talk(std::uint32_t vrx, std::int64_t talkgroup)
    {
        decode(vrx, "ldu1", {{"nac", std::int64_t{0x293}},
                             {"talkgroup", talkgroup},
                             {"source", std::int64_t{7001}}});
    }
    [[nodiscard]] std::size_t count(std::string_view call) const
    {
        return static_cast<std::size_t>(std::ranges::count(bench.engine.calls, call));
    }
    // The last thing told under a key, as a client that has the one before gets it.
    [[nodiscard]] std::string heard(std::string_view key) const
    {
        for (auto it = bench.told.rbegin(); it != bench.told.rend(); ++it) {
            if (it->key == key) {
                return it->change.value_or(it->whole);
            }
        }
        return {};
    }
};

[[nodiscard]] bool has(std::string_view text, std::string_view part)
{
    INFO(text);
    return text.find(part) != std::string_view::npos;
}

[[nodiscard]] rpc::Detection digital(std::int64_t hz, std::string name = "P25")
{
    rpc::Detection d;
    d.center_hz = hz;
    d.bandwidth_hz = 9'600;
    d.snr_2500_db = 20.0;
    d.state = rpc::TrackState::Live;
    d.label.kind = rpc::LabelKind::Protocol;
    d.label.name = std::move(name);
    d.label.confidence = 0.95;
    d.label.may_drive = true;
    return d;
}

[[nodiscard]] rpc::Detection talker(std::int64_t hz)
{
    rpc::Detection d = digital(hz, "NFM");
    d.label.kind = rpc::LabelKind::AnalogModulation;
    d.label.path = {{"NFM", 0.9, true}};
    d.label.confirmed_depth = 1;
    d.speech_confidence = 0.9;
    d.speech_looks = 3;
    return d;
}

[[nodiscard]] webgate::DesktopValueReader desktop(std::map<std::string, std::string> values)
{
    return [values = std::move(values)](std::string_view group, std::string_view name) {
        const auto it = values.find(std::format("{}/{}", group, name));
        return it == values.end() ? std::nullopt : std::optional(it->second);
    };
}

}  // namespace

TEST_CASE("The published voice examples are accepted or refused as they say", "[gateway][voice]")
{
    fixtures::Cases cases;
    fixtures::add_voice(cases);
    fixtures::check_cases(cases, voice_operations());
}

TEST_CASE("A voice session begins with its four states", "[gateway][voice]")
{
    Stage s;
    CHECK(s.bench.states.at("dv") ==
          R"({"event":"dv","autoDv":false,"autoVoice":false,"follow":null,"maxFollowers":2})");
    CHECK(s.bench.states.at("calls") == R"({"event":"calls","whole":true,"items":[]})");
    CHECK(s.bench.states.at("talkgroups") == R"({"event":"talkgroups","whole":true,"items":[]})");
    CHECK(has(s.bench.states.at("trunk"), R"("on":false,"vrx":0,"maxFollowers":2)"));
    CHECK_FALSE(s.part->wants_detections());
}

TEST_CASE("Auto DV opens a receiver for each digital voice nothing covers", "[gateway][voice]")
{
    Stage s;
    const auto mine = s.add(100'100'000, rpc::Demod::Nfm);
    CHECK(s.send("autoDv", R"({"on":true})") == R"({"on":true,"follow":null})");
    CHECK(s.bench.engine.called("set_plugin_receivers false"));
    CHECK(has(s.bench.states.at("dv"), R"("autoDv":true)"));

    s.detect({digital(100'100'500), digital(100'300'000), digital(100'500'000, "DMR"),
              digital(100'700'000, "P25 control"), talker(100'900'000)});
    REQUIRE(s.bench.held.size() == 3);
    CHECK(s.bench.held.at(mine + 1).params.demod == rpc::Demod::P25p1);
    CHECK(s.bench.held.at(mine + 2).params.demod == rpc::Demod::Dmr);
    s.detect({digital(100'300'000), digital(100'500'000, "DMR")});
    CHECK(s.bench.held.size() == 3);

    // Off leaves them, and lets the plugins open receivers again.
    CHECK(s.send("autoDv", R"({"on":false})") == R"({"on":false,"follow":null})");
    CHECK(s.bench.engine.called("set_plugin_receivers true"));
    CHECK(s.bench.held.size() == 3);
    CHECK_FALSE(s.part->wants_detections());
}

TEST_CASE("Auto DV takes back only its own receivers from a control channel", "[gateway][voice]")
{
    Stage s;
    const auto mine = s.add(100'100'000, rpc::Demod::P25p1);
    s.send("autoDv", R"({"on":true})");
    s.detect({digital(100'300'000), digital(100'500'000)});
    REQUIRE(s.bench.held.size() == 3);
    const auto touched = std::ranges::find_if(s.bench.held, [](const auto& entry) {
                             return entry.second.hz == 100'500'000;
                         })->first;
    const auto tune = as_args(std::format(R"({{"vrx":{},"hz":100500000}})", touched));
    webgate::Command command = *tune;
    command.op = "tune";
    s.part->commanded(s.bench, command, {});

    s.detect({digital(100'100'000, "P25 control"), digital(100'300'000, "P25 control"),
              digital(100'500'000, "P25 control")});
    REQUIRE(s.bench.closed.size() == 1);
    CHECK(s.bench.closed[0].second == "callEnded");
    CHECK(s.bench.held.contains(mine));
    CHECK(s.bench.held.contains(touched));
}

TEST_CASE("A receiver the client removes is not opened again", "[gateway][voice]")
{
    Stage s;
    s.send("autoDv", R"({"on":true})");
    s.detect({digital(100'300'000)});
    REQUIRE(s.bench.held.size() == 1);
    const Receiver was = s.bench.held.begin()->second;
    s.bench.remove(was.vrx);
    webgate::Command command;
    command.op = "removeVrx";
    s.part->commanded(s.bench, command, Outcome{.receiver = was});
    s.detect({digital(100'300'000)});
    CHECK(s.bench.held.empty());

    // Turning it on anew means all of them.
    s.send("autoDv", R"({"on":false})");
    s.send("autoDv", R"({"on":true})");
    s.detect({digital(100'300'000)});
    CHECK(s.bench.held.size() == 1);
}

TEST_CASE("Automatic receivers keep to the limit and to a few at a time", "[gateway][voice]")
{
    Stage s;
    s.send("autoDv", R"({"on":true})");
    std::vector<rpc::Detection> many;
    for (int i = 0; i < 80; ++i) {
        many.push_back(digital(99'000'000 + i * 20'000));
    }
    s.detect(many);
    CHECK(s.bench.held.size() == 4);
    for (int i = 0; i < 40; ++i) {
        s.detect(many);
    }
    CHECK(s.bench.held.size() == 64);
}

TEST_CASE("A refused receiver is not asked for at every pass", "[gateway][voice]")
{
    Stage s;
    s.send("autoDv", R"({"on":true})");
    s.bench.engine.failing["add_vrx"] = "no room";
    s.detect({digital(100'300'000)});
    s.detect({digital(100'300'000)});
    CHECK(s.count("add_vrx 100") + s.count("add_vrx 101") == 1);
    s.bench.engine.failing.clear();
    s.pass(11s);
    s.detect({digital(100'300'000)});
    CHECK(s.bench.held.size() == 1);
}

TEST_CASE("Auto voice opens analog receivers only where somebody talks", "[gateway][voice]")
{
    Stage s;
    CHECK(s.send("autoVoice", R"({"on":true})") == R"({"on":true})");
    CHECK_FALSE(s.bench.engine.called("set_plugin_receivers false"));
    rpc::Detection quiet = talker(100'500'000);
    quiet.speech_confidence = 0.1;
    s.detect({talker(100'300'000), quiet, digital(100'700'000)});
    REQUIRE(s.bench.held.size() == 1);
    CHECK(s.bench.held.begin()->second.params.demod == rpc::Demod::Nfm);
    CHECK(s.send("autoVoice", R"({"on":false})") == R"({"on":false})");
}

TEST_CASE("Following and Auto DV exclude each other", "[gateway][voice]")
{
    Stage s;
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    const auto engine = s.bench.engine_ids.at(control);
    s.send("autoDv", R"({"on":true})");
    CHECK(s.follow(control) == R"({"vrx":1,"on":true,"maxFollowers":2,"autoDv":false})");
    CHECK(s.bench.engine.called("set_plugin_receivers true"));
    CHECK(s.bench.engine.called(std::format("set_trunk_follow {} true 2", engine)));
    CHECK(has(s.bench.states.at("dv"),
              R"("autoDv":false,"autoVoice":false,"follow":{"vrx":1,"maxFollowers":2})"));
    CHECK(has(s.bench.states.at("trunk"), R"("on":true,"vrx":1)"));

    CHECK(s.send("autoDv", R"({"on":true})") == R"({"on":true,"follow":null})");
    CHECK(s.bench.engine.called(std::format("set_trunk_follow {} false 0", engine)));
    CHECK(has(s.bench.states.at("dv"), R"("autoDv":true,"autoVoice":false,"follow":null)"));
    CHECK(has(s.bench.states.at("trunk"), R"("on":false)"));
}

TEST_CASE("Following is refused where it cannot be", "[gateway][voice]")
{
    Stage s;
    const auto nfm = s.add(100'100'000, rpc::Demod::Nfm);
    const auto p25 = s.add(100'200'000, rpc::Demod::P25p1);
    CHECK(s.refused("trunkFollow", R"({"vrx":77,"on":true})") == code::kGone);
    CHECK(s.refused("trunkFollow", std::format(R"({{"vrx":{},"on":true}})", nfm)) ==
          code::kRefused);
    CHECK(s.refused("trunkFollow", R"({"vrx":1,"on":true,"maxFollowers":0})") == code::kBadArgs);

    s.send("autoDv", R"({"on":true})");
    s.bench.engine.failing["set_trunk_follow"] = "not today";
    CHECK(s.refused("trunkFollow", std::format(R"({{"vrx":{},"on":true}})", p25)) ==
          code::kRefused);
    // Auto DV is as it was, and so is its hold on the plugins.
    CHECK(has(s.bench.states.at("dv"), R"("autoDv":true)"));
    CHECK(s.bench.engine.calls.back() == "set_plugin_receivers false");
    // Off is fine when nothing is followed, the receiver gone or not.
    CHECK(s.send("trunkFollow", R"({"vrx":77,"on":false})") ==
          R"({"vrx":77,"on":false,"maxFollowers":2,"autoDv":true})");
}

TEST_CASE("The trunk event comes once a second with the gateway's numbers", "[gateway][voice]")
{
    Stage s;
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    const auto follower = s.add(100'300'000, rpc::Demod::P25p1);
    s.follow(control);
    s.decode(control, "tsbk", {{"nac", std::int64_t{0x293}},
                               {"group", std::int64_t{100}},
                               {"channel_frequency_hz", std::int64_t{100'300'000}}});
    s.send("setTrunkAliases",
           R"({"items":[{"system":"NAC 293","talkgroup":100,"alias":"Fire"}]})");
    rpc::TrunkCallInfo call;
    call.id = 1;
    call.talkgroup = 100;
    call.active = true;
    call.start_ns = fixtures::kNoonNs;
    call.end_ns = fixtures::kNoonNs + 1;
    call.vrx = s.bench.engine_ids.at(follower);
    s.bench.engine.trunk.calls = {call};
    s.bench.engine.trunk.tsbks = 40;

    const auto times = [&] {
        return std::ranges::count(s.bench.told, "trunk", &test::FakeBench::Told::key);
    };
    const auto before = times();
    for (int i = 0; i < 20; ++i) {
        ++s.bench.engine.trunk.tsbks;
        s.pass(100ms);
    }
    CHECK(times() - before == 2);
    const std::string trunk = s.heard("trunk");
    CHECK(has(trunk, std::format(R"("alias":"Fire","frequencyHz":0,"encrypted":false,)"
                                 R"("emergency":false,"vrx":{},"startMs":{}}})",
                                 follower, kNoonMs)));
    // The rules are as they were told, so only a new client gets them.
    CHECK_FALSE(has(trunk, R"("rules")"));
    CHECK(has(s.bench.states.at("trunk"), R"("rules":{"allow":"")"));

    s.bench.engine.failing["trunk_status"] = "what?";
    s.pass(1s);
    CHECK(has(s.heard("trunk"),
              R"("fault":"The engine refused that. The gateway's log says why.")"));
}

TEST_CASE("Following that the engine ends is over for the client too", "[gateway][voice]")
{
    Stage s;
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    s.follow(control);
    s.send("setTrunkRules", R"({"solo":100})");
    SECTION("outside the span")
    {
        s.bench.engine.trunk.enabled = false;
        s.bench.engine.trunk.note = "the control channel is outside the span";
        s.pass(1s);
        CHECK(has(s.bench.states.at("trunk"),
                  R"("note":"The control channel is outside the band the radio is receiving.")"));
    }
    SECTION("the receiver goes")
    {
        s.bench.remove(control);
        CHECK(has(s.bench.states.at("trunk"), R"("note":"The receiver)"));
    }
    SECTION("the receiver changes its mode")
    {
        s.bench.held.at(control).params.demod = rpc::Demod::Nfm;
        s.bench.renumber(control);
        s.part->receivers_changed(s.bench);
        CHECK(has(s.bench.states.at("trunk"), "no longer in p25p1"));
    }
    CHECK(has(s.bench.states.at("trunk"), R"("on":false,"vrx":0)"));
    CHECK(has(s.bench.states.at("trunk"), R"("solo":null)"));
    CHECK(has(s.bench.states.at("dv"), R"("follow":null)"));
}

TEST_CASE("The rules start as the desktop's and the client's own are kept", "[gateway][voice]")
{
    Stage s;
    s.bench.readers.settings = desktop({{"trunk/allow", "100,200"},
                                        {"trunk/priority", "100=5"},
                                        {"trunk/maxFollowers", "40"}});
    s.restart();
    CHECK(s.send("setTrunkRules") ==
          R"({"allow":"100,200","deny":"","priority":"100=5","solo":null,"skipped":[]})");
    CHECK(has(s.bench.states.at("dv"), R"("maxFollowers":16)"));
    CHECK(s.bench.stored.empty());

    CHECK(s.send("setTrunkRules", R"({"deny":"300, 300, x1","solo":300})") ==
          R"({"allow":"100,200","deny":"300, 300, x1","priority":"100=5","solo":300,)"
          R"("skipped":["x1"]})");
    // Nothing is followed, so the engine need not know.
    CHECK_FALSE(s.bench.engine.called("set_trunk_rules"));
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    s.follow(control);
    CHECK(s.bench.engine.trunk_rules.allow == std::vector<std::uint32_t>{300});
    CHECK(s.bench.engine.trunk_rules.deny.empty());
    CHECK(s.send("setTrunkRules", R"({"allow":null,"solo":null})").contains(R"("solo":null)"));
    CHECK(s.bench.engine.trunk_rules.allow == std::vector<std::uint32_t>{100, 200});
    CHECK(s.bench.engine.trunk_rules.deny == std::vector<std::uint32_t>{300});

    // The poll puts back what another program changed, and only then.
    s.bench.engine.trunk.rules = s.bench.engine.trunk_rules;
    s.bench.engine.trunk.max_followers = 16;
    s.bench.engine.calls.clear();
    s.pass(1s);
    CHECK(s.bench.engine.calls.empty());
    s.bench.engine.trunk.rules.deny.clear();
    s.pass(1s);
    CHECK(s.bench.engine.calls == std::vector<std::string>{"set_trunk_rules"});

    s.bench.engine.failing["set_trunk_rules"] = "no";
    CHECK(s.refused("setTrunkRules", R"({"allow":"7"})") == code::kRefused);
    CHECK(has(s.send("setTrunkRules"), R"("allow":"100,200")"));
    s.bench.engine.failing.clear();

    // Another turn of the same client has its texts, without the solo.
    s.part->stopped();
    s.part->reset();
    s.start();
    CHECK(has(s.send("setTrunkRules"), R"("deny":"300, 300, x1","priority":"100=5","solo":null)"));
}

TEST_CASE("Rules and aliases are bounded", "[gateway][voice]")
{
    Stage s;
    std::string many;
    for (std::size_t i = 0; i <= kMostRules; ++i) {
        many += "1,";
    }
    CHECK(s.refused("setTrunkRules", std::format(R"({{"allow":"{}"}})", many)) == code::kBadArgs);
    CHECK(s.refused("setTrunkRules", std::format(R"({{"allow":"{}"}})",
                                                 std::string(kMostRuleBytes + 1, ' '))) ==
          code::kBadArgs);
    CHECK(s.refused("setTrunkRules", R"({"solo":-1})") == code::kBadArgs);

    std::string items;
    for (std::size_t i = 0; i <= kMostAliases; ++i) {
        items += std::format(R"({}{{"talkgroup":{},"alias":"a"}})", i == 0 ? "" : ",", i);
    }
    CHECK(s.refused("setTrunkAliases", std::format(R"({{"items":[{}]}})", items)) ==
          code::kBadArgs);
    CHECK(s.refused("setTrunkAliases",
                    std::format(R"({{"items":[{{"talkgroup":1,"alias":"{}"}}]}})",
                                std::string(kMostAliasBytes + 1, 'a'))) == code::kBadArgs);
    CHECK(s.refused("setTrunkAliases", R"({"items":[7]})") == code::kBadArgs);
    CHECK(s.bench.stored.empty());

    // The desktop's texts are cut and not refused.
    s.bench.readers.settings = desktop({{"trunk/allow", many}});
    CHECK(rule_count(rules_in_force(s.bench).allow) == kMostRules);
}

TEST_CASE("An alias is the client's or else the desktop's", "[gateway][voice]")
{
    Stage s;
    s.bench.readers.settings = desktop({{"trunk/aliases", "100 = Fire\n200 = Works\n"}});
    s.restart();
    CHECK(alias_of(s.bench, "NAC 293", 100) == "Fire");
    CHECK_FALSE(alias_of(s.bench, "NAC 293", 101).has_value());
    CHECK(has(s.send("setTrunkAliases"),
              R"({"system":"","talkgroup":200,"alias":"Works"})"));

    s.send("setTrunkAliases",
           R"({"items":[{"system":"NAC 293","talkgroup":100,"alias":"North"},)"
           R"({"system":"NAC 111","talkgroup":100,"alias":"South"},)"
           R"({"system":"NAC 111","talkgroup":5,"alias":"Five"}]})");
    CHECK(alias_of(s.bench, "NAC 293", 100) == "North");
    CHECK_FALSE(alias_of(s.bench, "NAC 222", 100).has_value());
    CHECK_FALSE(alias_of(s.bench, "", 100).has_value());
    CHECK(alias_of(s.bench, "", 5) == "Five");
    CHECK_FALSE(alias_of(s.bench, "", 200).has_value());
    // An empty table is the client's own too.
    s.send("setTrunkAliases", R"({"items":[]})");
    CHECK_FALSE(alias_of(s.bench, "", 200).has_value());
}

TEST_CASE("Calls are told whole and then by the changed row", "[gateway][voice]")
{
    Stage s;
    const auto vrx = s.add(100'100'000, rpc::Demod::P25p1);
    CHECK(s.bench.decoders.at(vrx) == std::set<std::string>{"p25p1", "m17"});
    s.talk(vrx, 100);
    s.pass(500ms);
    CHECK(has(s.heard("calls"), R"({"event":"calls","whole":false,"items":[{"id":1,)"));
    CHECK(has(s.heard("calls"), R"("system":"NAC 293","target":"100","source":"7001")"));
    CHECK(has(s.heard("calls"), R"("frequencyHz":100100000,"vrx":1,)"));
    CHECK(has(s.heard("calls"), R"("owner":"client")"));
    CHECK(has(s.heard("calls"), R"("state":"live")"));
    CHECK(has(s.heard("talkgroups"), R"("whole":false,"items":[{"id":2,)"));

    // Silence ends it; a second call is a second row, and only that is sent.
    s.pass(2s);
    CHECK(has(s.heard("calls"), R"("state":"ended")"));
    s.talk(vrx, 200);
    s.pass(500ms);
    CHECK(has(s.heard("calls"), R"("target":"200")"));
    CHECK_FALSE(has(s.heard("calls"), R"("target":"100")"));
    CHECK(has(s.bench.states.at("calls"), R"("whole":true)"));
    CHECK(has(s.bench.states.at("calls"), R"("target":"100")"));

    // A new name is a change to the rows that carry it.
    s.send("setTrunkAliases", R"({"items":[{"talkgroup":100,"alias":"Fire"}]})");
    s.pass(500ms);
    CHECK(has(s.heard("calls"), R"("whole":false,"items":[{"id":1,"protocol":"P25",)"));
    CHECK(has(s.heard("calls"), R"("alias":"Fire")"));

    SECTION("a restart keeps them")
    {
        s.restart();
        CHECK(has(s.bench.states.at("calls"), R"("target":"100")"));
        CHECK(s.bench.decoders.at(vrx).contains("p25p1"));
    }
    SECTION("clearing empties both, and ids go on")
    {
        CHECK(s.send("clearCalls") == "{}");
        CHECK(s.heard("calls") == R"({"event":"calls","whole":true,"items":[]})");
        CHECK(s.heard("talkgroups") == R"({"event":"talkgroups","whole":true,"items":[]})");
        s.talk(vrx, 300);
        s.pass(500ms);
        CHECK(has(s.heard("calls"), R"("whole":false,"items":[{"id":5,)"));
    }
    SECTION("another client gets none of them")
    {
        s.part->stopped();
        s.part->reset();
        s.start();
        CHECK(s.heard("calls") == R"({"event":"calls","whole":true,"items":[]})");
    }
}

TEST_CASE("The call lists hold 500 rows", "[gateway][voice]")
{
    Stage s;
    const auto vrx = s.add(100'100'000, rpc::Demod::P25p1);
    for (std::int64_t i = 1; i <= 510; ++i) {
        s.talk(vrx, i);
    }
    s.pass(500ms);
    for (const auto* key : {"calls", "talkgroups"}) {
        const auto list = as_args(s.bench.states.at(key));
        REQUIRE(list.has_value());
        CHECK(objects_arg(*list, "items")->size() == 500);
    }
}

TEST_CASE("The decoders follow the receiver's mode", "[gateway][voice]")
{
    Stage s;
    const auto vrx = s.add(100'100'000, rpc::Demod::P25p1);
    s.bench.held.at(vrx).params.demod = rpc::Demod::Dmr;
    s.part->receivers_changed(s.bench);
    CHECK(s.bench.decoders.at(vrx) == std::set<std::string>{"dmr"});
    s.bench.held.at(vrx).params.demod = rpc::Demod::Nfm;
    s.part->receivers_changed(s.bench);
    CHECK(s.bench.decoders.at(vrx).empty());

    // A refusal is not asked about again until the mode changes.
    s.bench.engine.failing["subscribe_decoded"] = "no such decoder";
    s.bench.held.at(vrx).params.demod = rpc::Demod::Dstar;
    s.part->receivers_changed(s.bench);
    s.bench.engine.calls.clear();
    s.part->receivers_changed(s.bench);
    CHECK(s.bench.engine.calls.empty());
}

TEST_CASE("A restarted engine is made to match", "[gateway][voice]")
{
    Stage s;
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    SECTION("Auto DV")
    {
        s.send("autoDv", R"({"on":true})");
        s.restart();
        CHECK(s.bench.engine.called("set_plugin_receivers false"));
        CHECK(s.part->wants_detections());
    }
    SECTION("following")
    {
        s.follow(control);
        s.restart();
        CHECK(s.bench.engine.called(
            std::format("set_trunk_follow {} true 2", s.bench.engine_ids.at(control))));
        CHECK(has(s.bench.states.at("trunk"), R"("on":true)"));
    }
    SECTION("following that the new engine refuses")
    {
        s.follow(control);
        s.bench.engine.failing["set_trunk_follow"] = "no decoder";
        s.restart();
        CHECK(has(s.bench.states.at("trunk"),
                  R"("fault":"The engine refused that. The gateway's log says why.")"));
        CHECK(has(s.bench.states.at("dv"), R"("follow":null)"));
    }
}

TEST_CASE("Giving the radio up leaves the engine as it was", "[gateway][voice]")
{
    Stage s;
    const auto control = s.add(100'100'000, rpc::Demod::P25p1);
    SECTION("following")
    {
        s.follow(control);
        s.part->leaving(s.bench);
        CHECK(s.bench.engine.calls.back() ==
              std::format("set_trunk_follow {} false 0", s.bench.engine_ids.at(control)));
    }
    SECTION("Auto DV")
    {
        s.send("autoDv", R"({"on":true})");
        s.part->leaving(s.bench);
        CHECK(s.bench.engine.calls.back() == "set_plugin_receivers true");
    }
    s.part->stopped();
    s.part->reset();
    s.start();
    CHECK(has(s.bench.states.at("dv"), R"("autoDv":false,"autoVoice":false,"follow":null)"));
    CHECK_FALSE(s.part->wants_detections());
}

TEST_CASE("Auto DV leaves the client's own word on plugins alone", "[gateway][voice]")
{
    Stage s;
    webgate::Command command = *as_args(R"({"allowed":false})");
    command.op = "setPluginReceivers";
    s.part->commanded(s.bench, command, {});
    s.send("autoDv", R"({"on":true})");
    s.send("autoDv", R"({"on":false})");
    CHECK_FALSE(s.bench.engine.called("set_plugin_receivers true"));
}

TEST_CASE("Names of calls and trunks are cut and made text", "[gateway][voice]")
{
    const std::string bad = test::hostile();
    ui::CallRow row;
    row.protocol = row.system = row.target = row.source = row.owner = bad;
    test::check_sound(call_row_json(row, {}), 8 * 1024);

    TrunkState trunk;
    trunk.note = trunk.fault = trunk.system = bad;
    rpc::TrunkCallInfo call;
    call.skip = call.end_reason = bad;
    trunk.calls.assign(5'000, call);
    test::check_sound(trunk_event(trunk, {}, nullptr), 256 * 1024);
}
