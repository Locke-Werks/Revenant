#include <algorithm>
#include <chrono>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/rds/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kRegion = "rds:region";

struct Rig {
    std::unique_ptr<Part> part = make_rds();
    test::FakeBench bench{*part};
    Part::Clock::time_point now = Part::Clock::time_point(1h);

    std::uint32_t station(std::int64_t hz, std::string_view name = "EXAMPLE ")
    {
        const std::uint32_t vrx = bench.add(hz, rpc::Demod::Wfm);
        put(vrx, name);
        return vrx;
    }
    void put(std::uint32_t vrx, std::string_view name)
    {
        rpc::RdsStation s;
        s.ps.assign(name.begin(), name.end());
        s.ps_received = 0xF;
        bench.engine.stations[bench.engine_ids.at(vrx)] = s;
    }
    void ticks(int count)
    {
        for (int i = 0; i < count; ++i) {
            part->tick(bench, now);
            now += 100ms;
        }
    }
    [[nodiscard]] std::size_t region_calls() const
    {
        return static_cast<std::size_t>(std::ranges::count_if(
            bench.engine.calls, [](const auto& c) { return c.starts_with("set_rds_region"); }));
    }
    [[nodiscard]] bool wrote(std::uint32_t vrx, rpc::RdsRegion region) const
    {
        return bench.engine.called(std::format("set_rds_region {} {}", bench.engine_ids.at(vrx),
                                               static_cast<int>(region)));
    }
};

[[nodiscard]] bool has(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST_CASE("The published rds examples are accepted or refused as they say", "[gateway][rds]")
{
    fixtures::Cases cases;
    fixtures::add_rds(cases);
    fixtures::check_cases(cases, rds_operations());
}

TEST_CASE("A station is read once a second and told when it changes", "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.station(99'500'000);
    rig.bench.add(99'000'000, rpc::Demod::Nfm);

    rig.ticks(1);
    CHECK(rig.wrote(vrx, rpc::RdsRegion::Rbds));  // before the first reading
    CHECK(rig.bench.told.empty());
    rig.ticks(1);
    REQUIRE(rig.bench.told.size() == 1);
    CHECK(rig.bench.told[0].key == "rds:1");
    CHECK(has(rig.bench.told[0].whole, R"("ps":"EXAMPLE")"));

    rig.put(vrx, "ANOTHER ");
    rig.ticks(9);
    CHECK(rig.bench.told.size() == 1);
    rig.ticks(2);
    REQUIRE(rig.bench.told.size() == 2);
    CHECK(has(rig.bench.told[1].whole, R"("ps":"ANOTHER")"));
    rig.ticks(40);
    CHECK(rig.bench.told.size() == 2);
    CHECK(rig.region_calls() == 1);
}

TEST_CASE("One tick asks the engine about one receiver", "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    for (int i = 0; i < 4; ++i) {
        rig.station(99'000'000 + i * 200'000);
    }
    std::size_t before = 0;
    for (int i = 0; i < 8; ++i) {
        rig.ticks(1);
        const std::size_t done = rig.region_calls() + rig.bench.told.size();
        CHECK(done == before + 1);
        before = done;
    }
    CHECK(rig.bench.states.size() == 4);
}

TEST_CASE("The region is kept for the client and written once", "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.station(99'500'000);
    rig.ticks(2);

    const auto done = rig.bench.send("setRdsRegion", R"({"vrx":1,"region":"rds"})");
    REQUIRE(done.has_value());
    CHECK(done->json == rds_region_reply(1, rpc::RdsRegion::Rds));
    CHECK(rig.wrote(vrx, rpc::RdsRegion::Rds));
    CHECK(rig.bench.stored.contains(std::string(kRegion)));
    CHECK(rig.region_calls() == 2);

    // Again would clear what the engine has read.
    REQUIRE(rig.bench.send("setRdsRegion", R"({"vrx":1,"region":"rds"})").has_value());
    CHECK(rig.region_calls() == 2);

    SECTION("a new receiver starts with it")
    {
        const auto second = rig.station(98'000'000);
        rig.ticks(3);
        CHECK(rig.wrote(second, rpc::RdsRegion::Rds));
    }
    SECTION("a renumbered receiver gets it again")
    {
        rig.bench.renumber(vrx);
        rig.put(vrx, "RENUMBER");
        rig.ticks(3);
        CHECK(rig.wrote(vrx, rpc::RdsRegion::Rds));
        CHECK(has(rig.bench.states.at("rds:1"), "RENUMBER"));
    }
    SECTION("so does one on a restarted engine, even under the same number")
    {
        rig.bench.engine.calls.clear();
        rig.part->stopped();
        rig.part->started(rig.bench);
        rig.ticks(2);
        CHECK(rig.wrote(vrx, rpc::RdsRegion::Rds));
    }
    SECTION("reset forgets the receivers, not what is kept")
    {
        rig.part->stopped();
        rig.part->reset();
        rig.bench.engine.calls.clear();
        rig.part->started(rig.bench);
        rig.ticks(1);
        CHECK(rig.wrote(vrx, rpc::RdsRegion::Rds));

        rig.part->stopped();
        rig.part->reset();
        rig.bench.stored[std::string(kRegion)] = "[1";  // another client's, or damaged
        rig.part->started(rig.bench);
        rig.ticks(1);
        CHECK(rig.wrote(vrx, rpc::RdsRegion::Rbds));
    }
}

TEST_CASE("setRdsRegion is refused where there is no RDS", "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto refused = [&](std::string_view args) {
        const auto done = rig.bench.send("setRdsRegion", args);
        REQUIRE_FALSE(done.has_value());
        return done.error().code;
    };
    CHECK(refused(R"({"vrx":9,"region":"rds"})") == code::kGone);
    rig.bench.add(99'000'000, rpc::Demod::Nfm);
    CHECK(refused(R"({"vrx":1,"region":"rds"})") == code::kRefused);
    CHECK(refused(R"({"vrx":1,"region":"RDS"})") == code::kBadArgs);

    rig.station(99'500'000);
    rig.bench.engine.failing["set_rds_region"] = "no room";
    CHECK(refused(R"({"vrx":2,"region":"rds"})") == code::kRefused);
    CHECK(rig.bench.stored.empty());
}

TEST_CASE("A receiver the engine will not read says why, and is asked again later",
          "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.station(99'500'000);
    rig.bench.engine.failing["rds_station"] = "too\nnarrow";
    rig.ticks(2);
    REQUIRE(rig.bench.told.size() == 1);
    CHECK(has(rig.bench.told[0].whole,
              R"("refusal":"The engine refused that. The gateway's log says why.")"));
    CHECK(has(rig.bench.told[0].whole, R"("state":"stopped")"));

    rig.bench.engine.failing.clear();
    rig.ticks(90);
    CHECK(rig.bench.told.size() == 1);
    rig.ticks(12);
    CHECK_FALSE(has(rig.bench.states.at("rds:1"), "refusal"));

    rig.bench.engine.stations[rig.bench.engine_ids.at(vrx)].fault = "wrong rate";
    rig.ticks(12);
    CHECK(has(rig.bench.states.at("rds:1"),
              R"("refusal":"RDS cannot be read from this receiver. The gateway's log says why.")"));
}

TEST_CASE("A station is no more when its receiver goes or changes its mode", "[gateway][rds]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto first = rig.station(99'500'000);
    const auto second = rig.station(98'500'000);
    rig.ticks(4);
    REQUIRE(rig.bench.states.size() == 2);

    rig.bench.remove(first);
    CHECK_FALSE(rig.bench.states.contains("rds:1"));

    REQUIRE(rig.bench.change(second, [](rpc::VrxParams& p) { p.demod = rpc::Demod::Am; }));
    rig.part->receivers_changed(rig.bench);
    CHECK(rig.bench.states.empty());
    rig.ticks(30);
    CHECK(rig.bench.states.empty());

    rig.bench.connected = false;
    rig.ticks(1);
}

TEST_CASE("What was received is bounded and always text", "[gateway][rds]")
{
    rpc::RdsStation s;
    s.pi_valid = true;
    s.call_sign = std::string("K\x01\xFF\xC2\x85") + std::string(500, 'A');
    s.pty_valid = true;
    s.pty_long_name = std::string(500, 'B');
    for (int i = 0; i < 256; ++i) {
        s.ps.push_back(static_cast<std::uint8_t>(i));
        s.ptyn.push_back(static_cast<std::uint8_t>(i));
        s.rt.push_back(static_cast<std::uint8_t>(255 - i));
    }
    s.ps_received = 0xFF;
    s.ptyn_received = 0xFF;
    s.rt_received = 0xFFFFFFFF;
    s.rt_length = 0xFFFFFFFF;
    s.rt_version_b = true;
    s.fault = std::string(5'000, '\n');
    s.clock = {.year = 2026, .month = 13, .day = 1, .valid = true};
    s.af.assign(5'000, 99'500'000);
    s.af.front() = -1;
    s.oda.resize(5'000);
    rpc::RdsEonEntry other;
    other.af = s.af;
    s.eon.assign(500, other);
    s.tmc.messages.assign(5'000, {.receptions = 2});
    s.tmc.groups = ~std::uint64_t{0};
    s.ews.groups = ~std::uint64_t{0};
    s.health.quality = std::numeric_limits<double>::quiet_NaN();

    const std::string json = rds_event(1, s);
    CHECK(json.size() < 80'000);
    REQUIRE(as_args(json).has_value());
    CHECK(std::ranges::none_of(json, [](char c) { return static_cast<unsigned char>(c) < 0x20; }));
    CHECK_FALSE(has(json, "\\u00"));
    CHECK_FALSE(has(json, "\xFF"));
    CHECK_FALSE(has(json, "clock"));
    CHECK_FALSE(has(json, "-1"));
}

TEST_CASE("A name half received does not read as a whole one", "[gateway][rds]")
{
    rpc::RdsStation s;
    const std::string json = rds_event(1, s);
    for (const std::string_view key : {"pi", "callSign", "ps", "rt", "pty", "tp", "ta", "music"}) {
        INFO(key);
        CHECK(has(json, std::format("\"{}\":null", key)));
    }
    s.ps = {'K', 'K', 0, 0, 0, 0, 0, 0};
    s.ps_received = 1;
    CHECK(has(rds_event(1, s), "\"ps\":\"KK\u00B7\u00B7\u00B7\u00B7\u00B7\u00B7\""));
    CHECK(has(rds_event(1, s), R"("ps":{"received":1,"total":4})"));
}
