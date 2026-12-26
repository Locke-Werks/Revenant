#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/tuning/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

constexpr int kBins = 512;
constexpr double kBinHz = 37'500.0 / 1024.0;
constexpr float kNoiseDb = -100.0F;
constexpr auto kFrame = 27ms;

// One receiver with a signal in the air that does not move with it, and a clock
// that goes on with the frames.
struct Rig {
    Part::Clock::time_point now{1h};
    std::unique_ptr<Part> part = make_tuning({.now = [this] { return now; }});
    test::FakeBench bench{*part};
    // The signal: from low to high, or a carrier when they are the same.
    double low = 0.0;
    double high = 0.0;
    bool on_air = true;

    std::uint32_t add(std::int64_t hz, rpc::Demod mode)
    {
        const std::uint32_t vrx = bench.add(hz, mode);
        Receiver& r = bench.held.at(vrx);
        r.placement.channel_rate = 37'500;
        r.placement.granted_low = -6'000;
        r.placement.granted_high = 6'000;
        return vrx;
    }

    [[nodiscard]] rpc::PassbandFrame frame(std::uint32_t vrx) const
    {
        const Receiver& r = bench.held.at(vrx);
        rpc::PassbandFrame f;
        f.vrx = bench.engine_ids.at(vrx);
        f.geometry.transform = 1024;
        f.geometry.bins = kBins;
        f.geometry.rate = 37'500;
        f.geometry.bin_width = {37'500, 1024};
        f.geometry.bin_zero = {r.params.center - 9'375, 1};
        f.percentile_low_db = kNoiseDb - static_cast<float>(ui::kPercentileToNoiseMeanDb);
        const double first = static_cast<double>(r.hz) - 9'375.0;
        for (int i = 0; i < kBins; ++i) {
            const double hz = first + i * kBinHz;
            const double away = std::max({low - hz, hz - high, 0.0}) / kBinHz;
            const auto level = static_cast<float>(kNoiseDb + 30.0 - 3.0 * away * away);
            f.power_db.push_back(on_air ? std::max(kNoiseDb, level) : kNoiseDb);
        }
        return f;
    }

    void run(std::uint32_t vrx, std::chrono::milliseconds time)
    {
        for (const auto end = now + time; now < end; now += kFrame) {
            part->passband(bench, vrx, frame(vrx), bench.source_now.center_hz);
        }
    }

    // A command of the gateway's own, carried out by it and then told.
    void base(const std::string& op, const std::string& args)
    {
        const auto parsed =
            parse_client_message(R"({"id":1,"op":")" + op + R"(","args":)" + args + "}");
        REQUIRE(parsed.has_value());
        part->commanded(bench, parsed->command, {});
    }

    [[nodiscard]] std::string aft_state(std::uint32_t vrx) const
    {
        const auto it = bench.states.find("aft:" + std::to_string(vrx));
        if (it == bench.states.end()) {
            return "none";
        }
        return as_args(it->second)->get_string("state").value_or("");
    }
};

}  // namespace

TEST_CASE("The published tuning examples are accepted or refused as they say", "[gateway][tuning]")
{
    fixtures::Cases cases;
    fixtures::add_tuning(cases);
    fixtures::check_cases(cases, tuning_operations());
}

TEST_CASE("Automatic tuning follows a carrier and is told at most four times a second",
          "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    rig.low = rig.high = 100'500'260.0;

    rig.run(vrx, 1s);
    CHECK(rig.bench.told.empty());

    const auto on = rig.bench.send("setAft", R"({"vrx":1,"on":true})");
    REQUIRE(on.has_value());
    REQUIRE(on->receiver.has_value());
    CHECK(on->receiver->aft);
    CHECK_FALSE(on->receiver->auto_filter);
    CHECK(rig.bench.passbands.contains(vrx));
    CHECK(rig.aft_state(vrx) == "noSignal");

    rig.run(vrx, 5s);
    CHECK(std::abs(rig.bench.held.at(vrx).hz - 100'500'260) <= 37);
    CHECK(rig.aft_state(vrx) == "locked");
    CHECK(rig.bench.told.size() > 2);
    CHECK(rig.bench.told.size() <= 21);

    const auto off = rig.bench.send("setAft", R"({"vrx":1,"on":false})");
    REQUIRE(off.has_value());
    CHECK_FALSE(off->receiver->aft);
    CHECK(rig.aft_state(vrx) == "none");
    CHECK_FALSE(rig.bench.passbands.contains(vrx));
    const auto told = rig.bench.told.size();
    rig.low = rig.high = 100'500'500.0;
    rig.run(vrx, 3s);
    CHECK(rig.bench.told.size() == told);
    CHECK(std::abs(rig.bench.held.at(vrx).hz - 100'500'260) <= 37);
}

TEST_CASE("A state held back by the rate is told by the tick", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    rig.now += 10ms;
    rig.base("tune", R"({"vrx":1,"hz":100500000})");
    CHECK(rig.aft_state(vrx) == "noSignal");
    rig.part->tick(rig.bench, {});
    CHECK(rig.aft_state(vrx) == "noSignal");
    rig.now += 250ms;
    rig.part->tick(rig.bench, {});
    CHECK(rig.aft_state(vrx) == "yielding");
}

TEST_CASE("The client's own tuning holds automatic tuning for three seconds", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    rig.low = rig.high = 100'500'260.0;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));

    const std::vector<std::pair<std::string, std::string>> hands = {
        {"tune", R"({"vrx":1,"hz":100500000})"},
        {"setMode", R"({"vrx":1,"mode":"am"})"},
        {"setEdges", R"({"vrx":1,"lowHz":-6000,"highHz":6000})"},
        {"setBandwidth", R"({"vrx":1,"hz":12000})"}};
    for (const auto& [op, args] : hands) {
        INFO(op);
        REQUIRE(rig.bench.change(vrx, [](rpc::VrxParams& p) { p.center = 500'000; }));
        rig.base(op, args);
        rig.run(vrx, 2900ms);
        CHECK(rig.bench.held.at(vrx).hz == 100'500'000);
        CHECK(rig.aft_state(vrx) == "yielding");
        rig.run(vrx, 4s);
        CHECK(rig.bench.held.at(vrx).hz != 100'500'000);
        CHECK(rig.aft_state(vrx) == "locked");
    }

    // Another command, and one for another receiver, are not that.
    rig.base("setSquelch", R"({"vrx":1,"dbfs":-90})");
    rig.base("tune", R"({"vrx":9,"hz":100500000})");
    rig.run(vrx, 500ms);
    CHECK(rig.aft_state(vrx) == "locked");
}

TEST_CASE("A mode with nothing to aim at keeps automatic tuning on and says so",
          "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Raw);
    // A raw receiver has no frames at all.
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    CHECK(rig.aft_state(vrx) == "noRule");
    CHECK_FALSE(given(*as_args(rig.bench.states.at("aft:1")), "errorHz"));

    rig.now += 1s;
    REQUIRE(rig.bench.change(vrx, [](rpc::VrxParams& p) { p.demod = rpc::Demod::Am; }));
    rig.bench.renumber(vrx);
    rig.base("setMode", R"({"vrx":1,"mode":"am"})");
    CHECK(rig.bench.held.at(vrx).aft);
    CHECK(rig.aft_state(vrx) == "yielding");
}

TEST_CASE("The automatic filter fits once, when it is switched on", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Nfm);
    rig.low = 100'497'000.0;
    rig.high = 100'503'000.0;

    const auto on = rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})");
    REQUIRE(on.has_value());
    CHECK(on->receiver->auto_filter);
    CHECK_FALSE(on->receiver->aft);
    CHECK(rig.bench.passbands.contains(vrx));
    rig.run(vrx, 2s);

    REQUIRE(rig.bench.said.size() == 1);
    const auto event = as_args(rig.bench.said[0]);
    CHECK(event->get_string("event") == "autoFilter");
    CHECK(event->get_string("state") == "fitted");
    const rpc::VrxParams& p = rig.bench.held.at(vrx).params;
    CHECK(object_arg(*event, "from")->get_i64("lowHz") == -6'000);
    CHECK(object_arg(*event, "from")->get_i64("highHz") == 6'000);
    CHECK(object_arg(*event, "to")->get_i64("lowHz") == p.passband_low);
    CHECK(object_arg(*event, "to")->get_i64("highHz") == p.passband_high);
    CHECK(p.passband_low == -p.passband_high);
    CHECK(p.passband_high > 3'000);
    CHECK(p.passband_high < 3'300);
    CHECK(p.bandwidth == 0);
    CHECK(rig.aft_state(vrx) == "none");

    // On still, and quiet until it is asked for again.
    rig.high = 100'501'000.0;
    rig.run(vrx, 2s);
    CHECK(rig.bench.said.size() == 1);
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.run(vrx, 2s);
    CHECK(rig.bench.said.size() == 1);
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":false})"));
    CHECK_FALSE(rig.bench.passbands.contains(vrx));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.low = 100'499'000.0;
    rig.run(vrx, 2s);
    CHECK(rig.bench.said.size() == 2);
}

TEST_CASE("A fit still measuring is dropped by the client's own hand", "[gateway][tuning]")
{
    const std::vector<std::pair<std::string, std::string>> hands = {
        {"tune", R"({"vrx":1,"hz":100500000})"},
        {"setMode", R"({"vrx":1,"mode":"nfm"})"},
        {"setEdges", R"({"vrx":1,"lowHz":-6000,"highHz":6000})"},
        {"setBandwidth", R"({"vrx":1,"hz":12000})"}};
    for (const auto& [op, args] : hands) {
        INFO(op);
        Rig rig;
        const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Nfm);
        rig.low = 100'497'000.0;
        rig.high = 100'503'000.0;
        REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
        rig.run(vrx, 200ms);
        rig.base(op, args);
        rig.run(vrx, 2s);
        CHECK(rig.bench.said.empty());
        CHECK(rig.bench.held.at(vrx).auto_filter);
    }
}

TEST_CASE("Nothing on the air changes no filter and moves nothing", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    rig.on_air = false;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.bench.engine.calls.clear();
    rig.run(vrx, 3s);
    CHECK(rig.bench.engine.calls.empty());
    CHECK(rig.bench.said.empty());
}

TEST_CASE("Both run on one receiver, and one off leaves the other", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Nfm);
    rig.low = 100'497'200.0;
    rig.high = 100'503'200.0;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.run(vrx, 8s);
    CHECK(rig.bench.said.size() == 1);
    CHECK(std::abs(rig.bench.held.at(vrx).hz - 100'500'200) <= 40);

    const auto off = rig.bench.send("setAutoFilter", R"({"vrx":1,"on":false})");
    REQUIRE(off.has_value());
    CHECK(off->receiver->aft);
    CHECK_FALSE(off->receiver->auto_filter);
    CHECK(rig.bench.passbands.contains(vrx));
    CHECK(rig.aft_state(vrx) == "locked");
}

TEST_CASE("An engine that refuses the change is asked at the loop's pace and nothing is claimed",
          "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Nfm);
    rig.low = 100'497'000.0;
    rig.high = 100'503'000.0;
    rig.bench.engine.failing["set_vrx_params"] = "no";
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.bench.engine.calls.clear();
    rig.run(vrx, 3s);
    CHECK(rig.bench.said.empty());
    CHECK(rig.bench.engine.calls.size() == 1);

    const std::uint32_t am = rig.add(100'510'000, rpc::Demod::Am);
    rig.low = rig.high = 100'510'260.0;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":2,"on":true})"));
    rig.bench.engine.calls.clear();
    rig.run(am, 5s);
    CHECK_FALSE(rig.bench.engine.calls.empty());
    CHECK(rig.bench.engine.calls.size() <= 10);
    CHECK(rig.bench.held.at(am).hz == 100'510'000);
}

TEST_CASE("Both stay on through an engine restart and are told again", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    const std::uint32_t lost = rig.add(100'600'000, rpc::Demod::Am);
    rig.low = rig.high = 100'500'260.0;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    REQUIRE(rig.bench.send("setAft", R"({"vrx":2,"on":true})"));

    rig.part->stopped();
    rig.bench.connected = false;
    rig.bench.renumber(vrx);
    rig.bench.held.erase(lost);
    rig.bench.engine_ids.erase(lost);
    rig.bench.held.at(vrx).aft = rig.bench.held.at(vrx).auto_filter = false;
    rig.bench.passbands.clear();
    rig.bench.states.clear();
    rig.bench.connected = true;
    rig.part->started(rig.bench);

    CHECK(rig.bench.held.at(vrx).aft);
    CHECK(rig.bench.held.at(vrx).auto_filter);
    CHECK(rig.bench.passbands == std::set<std::uint32_t>{vrx});
    CHECK(rig.aft_state(vrx) == "noSignal");
    CHECK(rig.aft_state(lost) == "none");
    rig.run(vrx, 6s);
    CHECK(std::abs(rig.bench.held.at(vrx).hz - 100'500'260) <= 37);
}

TEST_CASE("Another client's turn starts with both off", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    rig.low = rig.high = 100'500'260.0;
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    rig.part->stopped();
    rig.part->reset();
    rig.bench.held.at(vrx).aft = false;
    rig.bench.states.clear();
    rig.bench.passbands.clear();
    rig.part->started(rig.bench);
    CHECK_FALSE(rig.bench.held.at(vrx).aft);
    CHECK(rig.bench.states.empty());
    CHECK(rig.bench.passbands.empty());
    rig.run(vrx, 3s);
    CHECK(rig.bench.held.at(vrx).hz == 100'500'000);
}

TEST_CASE("Both go with their receiver, and one that is gone is refused", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Am);
    REQUIRE(rig.bench.send("setAft", R"({"vrx":1,"on":true})"));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.bench.remove(vrx);
    CHECK(rig.aft_state(vrx) == "none");
    CHECK(rig.bench.passbands.empty());
    rig.now += 1s;
    rig.part->tick(rig.bench, {});
    CHECK(rig.aft_state(vrx) == "none");

    for (const std::string op : {"setAft", "setAutoFilter"}) {
        const auto refused = rig.bench.send(op, R"({"vrx":1,"on":true})");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == code::kGone);
    }
    CHECK(rig.bench.passbands.empty());
}

TEST_CASE("Edges past any channel do not overflow the fit", "[gateway][tuning]")
{
    Rig rig;
    const std::uint32_t vrx = rig.add(100'500'000, rpc::Demod::Nfm);
    rig.low = 100'497'000.0;
    rig.high = 100'503'000.0;
    REQUIRE(rig.bench.change(vrx, [](rpc::VrxParams& p) {
        p.passband_low = -kMaxHz;
        p.passband_high = kMaxHz;
    }));
    REQUIRE(rig.bench.send("setAutoFilter", R"({"vrx":1,"on":true})"));
    rig.run(vrx, 2s);
    REQUIRE(rig.bench.said.size() == 1);
    CHECK(object_arg(*as_args(rig.bench.said[0]), "from")->get_i64("lowHz") == -kMaxHz);
    CHECK(rig.bench.held.at(vrx).params.passband_high < 3'300);
}
