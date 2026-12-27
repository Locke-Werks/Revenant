#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/replay/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;
using fixtures::kNoonNs;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::string_view kStart = R"({"atNs":"1767268755000000000"})";  // 45 s before noon

struct Rig {
    std::unique_ptr<Part> part = make_replay();
    test::FakeBench bench{*part};
    Part::Clock::time_point now = Part::Clock::now();

    Rig()
    {
        bench.engine.extent.available = true;
        bench.engine.extent.oldest_ns = kNoonNs - 120 * kSecond;
        bench.engine.extent.newest_ns = kNoonNs;
        bench.engine.extent.capacity_seconds = 120.0;
    }
    void start() { part->started(bench); }
    void pass(std::chrono::milliseconds time)
    {
        for (; time > 0ms; time -= 100ms) {
            part->tick(bench, now += 100ms);
        }
    }
    bool on_replay(std::uint32_t vrx) const { return bench.held.at(vrx).params.timeshift_replay; }
    // The engine refuses every change of this one from here on.
    void jam(std::uint32_t vrx) { bench.engine.receivers.erase(bench.engine_ids.at(vrx)); }
    std::string state() const { return bench.states.at("timeShift"); }
    bool says(std::string_view text) const { return state().find(text) != std::string::npos; }
    long long count(std::string_view call) const
    {
        return std::ranges::count_if(bench.engine.calls,
                                     [&](const std::string& c) { return c.starts_with(call); });
    }
    // The command's job, to be finished by hand.
    Part::Job job(std::string_view args)
    {
        const auto parsed = parse_client_message(R"({"id":1,"op":"startReplay","args":)" +
                                                 std::string(args) + "}");
        auto begun = part->begin(parsed->command, bench);
        REQUIRE(begun.has_value());
        return *begun;
    }
};

}  // namespace

TEST_CASE("The published replay examples are accepted or refused as they say", "[gateway][replay]")
{
    fixtures::Cases cases;
    fixtures::add_replay(cases);
    fixtures::check_cases(cases, replay_operations());
}

TEST_CASE("The buffer is told of once a second while live", "[gateway][replay]")
{
    Rig rig;
    rig.start();
    CHECK(rig.says(R"("newestNs":"1767268800000000000")"));
    CHECK(rig.says(R"("replaying":false)"));
    CHECK_FALSE(rig.says("replayNs"));
    CHECK(rig.says(R"("limits":{"seconds":120,"budgetBytes":"2147483648"})"));

    rig.bench.told.clear();
    for (int i = 0; i < 100; ++i) {
        rig.bench.engine.extent.newest_ns += kSecond / 10;
        rig.pass(100ms);
    }
    CHECK(rig.bench.told.size() >= 9);
    CHECK(rig.bench.told.size() <= 11);

    // Nothing moves, nothing is said.
    rig.pass(2s);
    rig.bench.told.clear();
    rig.pass(5s);
    CHECK(rig.bench.told.empty());

    rig.bench.engine.failing["timeshift"] = "no";
    rig.pass(3s);
    CHECK(rig.bench.told.empty());
}

TEST_CASE("Limits are set, kept, and left alone when they are the same", "[gateway][replay]")
{
    Rig rig;
    rig.start();
    REQUIRE(rig.bench.send("setTimeShift", R"({"seconds":120,"budgetBytes":"2147483648"})"));
    CHECK(rig.count("timeshift ") == 0);
    CHECK(rig.bench.stored.contains("replay:limits"));

    const auto done = rig.bench.send("setTimeShift", R"({"seconds":300.5})");
    REQUIRE(done.has_value());
    CHECK(rig.bench.engine.called("timeshift 300.5 2147483648"));
    CHECK(done->json.find(R"("seconds":300.5)") != std::string::npos);
    CHECK(rig.says(R"("seconds":300.5)"));

    // Nothing named reads them.
    REQUIRE(rig.bench.send("setTimeShift"));
    CHECK(rig.count("timeshift ") == 1);

    // Another engine has its own, and one that has them is not told again.
    rig.part->stopped();
    rig.bench.engine.extent.limits = {};
    rig.start();
    INFO(rig.state());
    INFO(rig.bench.stored.at("replay:limits"));
    CHECK(rig.count("timeshift ") == 2);
    CHECK(rig.says(R"("seconds":300.5)"));
    rig.part->stopped();
    rig.start();
    CHECK(rig.count("timeshift ") == 2);

    SECTION("the engine refuses")
    {
        rig.bench.engine.failing["timeshift"] = "no memory";
        const auto refused = rig.bench.send("setTimeShift", R"({"seconds":60})");
        REQUIRE_FALSE(refused.has_value());
        CHECK(rig.bench.stored.at("replay:limits").find("300.5") != std::string::npos);
    }
    SECTION("what was kept is not to be trusted")
    {
        rig.bench.stored["replay:limits"] = R"({"seconds":1e9,"budgetBytes":"7"})";
        rig.start();
        CHECK(rig.count("timeshift ") == 2);
        rig.bench.stored["replay:limits"] = "[";
        rig.start();
        CHECK(rig.count("timeshift ") == 2);
    }
}

TEST_CASE("The client's receivers go to the replay and come back", "[gateway][replay]")
{
    Rig rig;
    const auto first = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    const auto second = rig.bench.add(99'900'000, rpc::Demod::Am);
    const auto other = rig.bench.add(100'200'000, rpc::Demod::Am);
    rig.bench.held.at(other).opened_by = "engine";
    rig.start();
    rig.bench.engine.calls.clear();

    const auto begun = rig.bench.send("startReplay", kStart);
    REQUIRE(begun.has_value());
    INFO(begun->json);
    CHECK(begun->json.find(R"("replaying":true,"replayNs":"1767268755000000000","speed":1)") !=
          std::string::npos);
    CHECK(rig.bench.engine.calls.front() == "start_timeshift_replay 1767268755000000000 1");
    CHECK(rig.on_replay(first));
    CHECK(rig.on_replay(second));
    CHECK_FALSE(rig.on_replay(other));

    // Four times a second.
    rig.bench.told.clear();
    for (int i = 0; i < 20; ++i) {
        rig.bench.engine.extent.replay_ns += kSecond / 10;
        rig.pass(100ms);
    }
    CHECK(rig.bench.told.size() >= 7);
    CHECK(rig.bench.told.size() <= 9);

    // Moved, on the lane and at the pace it has.
    rig.bench.engine.extent.replay_speed = 4.0;
    rig.pass(300ms);
    REQUIRE(rig.bench.send("startReplay", R"({"atNs":"1767268700000000000"})"));
    CHECK(rig.bench.engine.called("start_timeshift_replay 1767268700000000000 4"));
    CHECK(rig.says(R"("replayNs":"1767268700000000000","speed":4)"));
    // Before what is held.
    REQUIRE(rig.bench.send("startReplay", R"({"atNs":"1"})"));
    CHECK(rig.says(R"("replayNs":"1767268680000000000")"));

    rig.bench.engine.calls.clear();
    const auto ended = rig.bench.send("stopReplay");
    REQUIRE(ended.has_value());
    CHECK(ended->json.find(R"("replaying":false)") != std::string::npos);
    CHECK_FALSE(rig.on_replay(first));
    CHECK_FALSE(rig.on_replay(second));
    CHECK(rig.bench.held.size() == 3);
    // The engine takes with a replay what is still on it.
    CHECK(rig.bench.engine.calls.back() == "stop_timeshift_replay");

    // With none there is nothing to do.
    REQUIRE(rig.bench.send("stopReplay"));
    CHECK(rig.count("stop_timeshift_replay") == 1);
}

TEST_CASE("A replay that cannot begin leaves everything live", "[gateway][replay]")
{
    Rig rig;
    const auto first = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    const auto second = rig.bench.add(99'900'000, rpc::Demod::Am);
    rig.start();

    SECTION("no radio")
    {
        rig.bench.source_now.open = false;
        CHECK(rig.bench.send("startReplay", kStart).error().code == code::kNoSource);
    }
    SECTION("nothing held")
    {
        rig.bench.engine.extent.available = false;
        CHECK(rig.bench.send("startReplay", kStart).error().code == code::kRefused);
        CHECK(rig.count("start_timeshift_replay") == 0);
    }
    SECTION("the engine refuses")
    {
        rig.bench.engine.failing["start_timeshift_replay"] = "no memory";
        CHECK_FALSE(rig.bench.send("startReplay", kStart).has_value());
        CHECK(rig.count("set_vrx_params") == 0);
    }
    SECTION("one receiver will not go")
    {
        rig.jam(second);
        const auto refused = rig.bench.send("startReplay", kStart);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message ==
              "A receiver could not move to the replay. The engine refused that. The gateway's "
              "log says why.");
        // There, and back again.
        CHECK(rig.count("set_vrx_params " + std::to_string(rig.bench.engine_ids.at(first))) == 2);
        CHECK(rig.count("stop_timeshift_replay") == 1);
    }
    CHECK_FALSE(rig.on_replay(first));
    CHECK_FALSE(rig.on_replay(second));
    CHECK_FALSE(rig.bench.engine.extent.replaying);
    CHECK(rig.says(R"("replaying":false)"));
}

TEST_CASE("A receiver that cannot return is closed, and a replay that will not end is ended later",
          "[gateway][replay]")
{
    Rig rig;
    const auto first = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    const auto second = rig.bench.add(99'900'000, rpc::Demod::Am);
    rig.start();
    REQUIRE(rig.bench.send("startReplay", kStart));

    SECTION("the receiver")
    {
        rig.jam(second);
        REQUIRE(rig.bench.send("stopReplay"));
        CHECK_FALSE(rig.on_replay(first));
        REQUIRE(rig.bench.closed.size() == 1);
        CHECK(rig.bench.closed.front().first == second);
    }
    SECTION("the replay")
    {
        rig.bench.engine.failing["timeshift"] = "busy";  // so that it is still taken to run
        rig.bench.engine.failing["stop_timeshift_replay"] = "busy";
        CHECK_FALSE(rig.bench.send("stopReplay").has_value());
        CHECK(rig.says(R"("replaying":true)"));
        rig.bench.engine.failing.clear();
        rig.pass(1s);
        CHECK(rig.bench.closed.empty());
        CHECK_FALSE(rig.on_replay(second));
        CHECK(rig.count("stop_timeshift_replay") == 2);
    }
    CHECK(rig.says(R"("replaying":false)"));
}

TEST_CASE("A receiver added during a replay goes there unless told where to be",
          "[gateway][replay]")
{
    Rig rig;
    rig.start();
    const auto add = [&](std::string_view args) {
        const auto parsed =
            parse_client_message(R"({"id":1,"op":"addVrx","args":)" + std::string(args) + "}");
        const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
        rig.part->commanded(rig.bench, parsed->command,
                            Outcome{.receiver = rig.bench.held.at(vrx)});
        return vrx;
    };
    CHECK_FALSE(rig.on_replay(add(R"({"hz":100100000})")));
    REQUIRE(rig.bench.send("startReplay", kStart));
    const auto there = add(R"({"hz":100100000})");
    CHECK(rig.on_replay(there));
    CHECK_FALSE(rig.on_replay(add(R"({"hz":100100000,"replay":false})")));

    rig.bench.remove(there);
    REQUIRE(rig.bench.send("stopReplay"));
    CHECK(rig.bench.held.size() == 2);
}

TEST_CASE("A replay ends with its centre, and the receivers keep their frequency",
          "[gateway][replay]")
{
    Rig rig;
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.start();
    REQUIRE(rig.bench.send("startReplay", kStart));
    // The engine moves only what is live, so the offset is still the old one.
    rig.bench.source_now.center_hz = 100'300'000;
    rig.part->source_changed(rig.bench);
    CHECK_FALSE(rig.on_replay(vrx));
    CHECK(rig.bench.held.at(vrx).params.center == -200'000);
    CHECK(rig.bench.held.at(vrx).hz == 100'100'000);
    CHECK_FALSE(rig.bench.engine.extent.replaying);
    CHECK(rig.says(R"("replaying":false)"));
}

TEST_CASE("A replay the engine ended or gave up is over", "[gateway][replay]")
{
    Rig rig;
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.start();
    REQUIRE(rig.bench.send("startReplay", kStart));
    SECTION("ended")
    {
        rig.bench.engine.extent.replaying = false;
        rig.pass(500ms);
    }
    SECTION("standing still")
    {
        for (int i = 0; i < 40; ++i) {
            rig.bench.engine.extent.newest_ns += kSecond / 10;
            rig.pass(100ms);
        }
        CHECK(rig.on_replay(vrx));
        for (int i = 0; i < 20; ++i) {
            rig.bench.engine.extent.newest_ns += kSecond / 10;
            rig.pass(100ms);
        }
    }
    CHECK_FALSE(rig.on_replay(vrx));
    CHECK(rig.says(R"("replaying":false)"));
}

TEST_CASE("Another size of the buffer ends the replay first", "[gateway][replay]")
{
    Rig rig;
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.start();
    REQUIRE(rig.bench.send("startReplay", kStart));
    REQUIRE(rig.bench.send("setTimeShift", R"({"seconds":120})"));
    CHECK(rig.on_replay(vrx));
    REQUIRE(rig.bench.send("setTimeShift", R"({"seconds":60})"));
    CHECK_FALSE(rig.on_replay(vrx));
    const auto& calls = rig.bench.engine.calls;
    CHECK(std::ranges::find(calls, "stop_timeshift_replay") <
          std::ranges::find(calls, "timeshift 60 2147483648"));
}

TEST_CASE("A replay still starting can be given up", "[gateway][replay]")
{
    Rig rig;
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.start();
    const auto job = rig.job(kStart);
    auto begun = job.work(rig.bench.engine);
    // It is not taken for a stranger's meanwhile.
    rig.pass(2s);
    CHECK(rig.bench.engine.extent.replaying);
    CHECK(rig.says(R"("replaying":false)"));

    SECTION("stopped")
    {
        REQUIRE(rig.bench.send("stopReplay"));
        CHECK_FALSE(job.after(begun, rig.bench).has_value());
    }
    SECTION("another centre")
    {
        rig.part->source_changed(rig.bench);
        CHECK_FALSE(job.after(begun, rig.bench).has_value());
    }
    SECTION("stopped and asked for again")
    {
        REQUIRE(rig.bench.send("stopReplay"));
        const auto again = rig.job(kStart);
        CHECK_FALSE(job.after(begun, rig.bench).has_value());
        CHECK(rig.bench.engine.extent.replaying);
        CHECK(again.after(again.work(rig.bench.engine), rig.bench).has_value());
        CHECK(rig.on_replay(vrx));
        REQUIRE(rig.bench.send("stopReplay"));
    }
    SECTION("the answer came too late")
    {
        CHECK_FALSE(job.after(refuse(code::kTimeout, "late"), rig.bench).has_value());
        rig.pass(1s);
    }
    CHECK_FALSE(rig.bench.engine.extent.replaying);
    CHECK_FALSE(rig.on_replay(vrx));
}

TEST_CASE("Leaving, a restart and another client end the replay", "[gateway][replay]")
{
    Rig rig;
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.start();
    REQUIRE(rig.bench.send("startReplay", kStart));

    SECTION("leaving")
    {
        rig.part->leaving(rig.bench);
        CHECK(rig.count("stop_timeshift_replay") == 1);
        rig.part->stopped();
        rig.part->reset();
    }
    SECTION("restart")
    {
        rig.part->stopped();
        rig.bench.engine.extent.replaying = false;
    }
    SECTION("a connection lost with the replay still running")
    {
        rig.part->stopped();
    }
    // The receivers are put back live.
    rig.bench.held.at(vrx).params.timeshift_replay = false;
    rig.start();
    CHECK_FALSE(rig.bench.engine.extent.replaying);
    CHECK(rig.says(R"("replaying":false)"));
    const auto starts = rig.count("start_timeshift_replay");
    rig.pass(2s);
    CHECK(rig.count("start_timeshift_replay") == starts);

    // Leaving with none does not ask for one to end.
    const auto stops = rig.count("stop_timeshift_replay");
    rig.part->leaving(rig.bench);
    CHECK(rig.count("stop_timeshift_replay") == stops);
}
