// dv_feed.h's rules: what Auto DV and auto voice open and hand back.

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "models/trunk_rules.h"
#include "tools/gateway/base/desktop_settings.h"
#include "tools/gateway/base/dv_feed.h"

namespace {

namespace rpc = revenant::rpc;
namespace base = revenant::gateway::base;

[[nodiscard]] rpc::Detection dv(std::int64_t hz, const std::string& protocol = "P25",
                                double snr = 20.0)
{
    rpc::Detection d;
    d.center_hz = hz;
    d.bandwidth_hz = 9'000;
    d.snr_2500_db = snr;
    d.state = rpc::TrackState::Live;
    d.label.kind = rpc::LabelKind::Protocol;
    d.label.name = protocol;
    d.label.may_drive = true;
    return d;
}

[[nodiscard]] rpc::Detection control(std::int64_t hz)
{
    rpc::Detection d = dv(hz, "P25 control");
    d.label.path = {{"NFM", 0.9, true}, {"4FSK", 0.9, true}, {"P25", 0.9, true},
                    {"control", 0.8, true}};
    d.label.confirmed_depth = 4;
    return d;
}

}  // namespace

TEST_CASE("auto DV plans a receiver for an uncovered DV detection only", "[gateway][dv]")
{
    const std::vector<rpc::Detection> seen{dv(851'000'000), dv(852'000'000, "DMR"),
                                           dv(853'000'000)};
    const std::vector<base::PlacedReceiver> placed{{7, 853'000'200.0}};
    const auto pass = base::plan_auto_dv(seen, placed, {}, {}, std::nullopt);
    REQUIRE(pass.open.size() == 2);
    CHECK(pass.retire.empty());
    for (const auto& spawn : pass.open) {
        // Not over the receiver already at 853 MHz, whoever opened it.
        CHECK(spawn.centre_hz != 853'000'000.0);
    }
}

TEST_CASE("auto DV never removes a receiver whose signal went quiet", "[gateway][dv]")
{
    const std::vector<base::PlacedReceiver> placed{{3, 851'000'000.0}};
    const auto pass = base::plan_auto_dv({}, placed, {3}, {}, std::nullopt);
    CHECK(pass.retire.empty());
    CHECK(pass.open.empty());
}

TEST_CASE("auto DV hands back only its own receiver on a control channel, not the one heard",
          "[gateway][dv]")
{
    const std::vector<rpc::Detection> seen{control(851'000'000), control(852'000'000),
                                           control(853'000'000)};
    const std::vector<base::PlacedReceiver> placed{
        {1, 851'000'000.0}, {2, 852'000'000.0}, {3, 853'000'000.0}};
    // 1 is auto DV's, 2 the operator's, 3 auto DV's and being listened to.
    const auto pass = base::plan_auto_dv(seen, placed, {1, 3}, {}, std::uint64_t{3});
    CHECK(pass.retire == std::vector<std::uint64_t>{1});
    CHECK(pass.open.empty());
}

TEST_CASE("auto DV leaves a dismissed frequency alone and stops at the rack limit",
          "[gateway][dv]")
{
    const std::vector<rpc::Detection> seen{dv(851'000'000), dv(852'000'000)};
    const std::vector<double> dismissed{851'000'000.0};
    const auto pass = base::plan_auto_dv(seen, {}, {}, dismissed, std::nullopt);
    REQUIRE(pass.open.size() == 1);
    CHECK(pass.open.front().centre_hz == 852'000'000.0);

    const std::vector<base::PlacedReceiver> full{{1, 100.0}, {2, 200.0}};
    CHECK(base::plan_auto_dv(seen, full, {}, {}, std::nullopt, 2).open.empty());
}

TEST_CASE("trunk rules read the desktop's text and compare order-blind", "[gateway][dv]")
{
    const auto parsed = revenant::ui::parse_trunk_rules("100, 200", "300\nnope", "500=5");
    CHECK(parsed.rules.allow == std::vector<std::uint32_t>{100, 200});
    CHECK(parsed.rules.deny == std::vector<std::uint32_t>{300});
    REQUIRE(parsed.rules.priorities.size() == 1);
    CHECK(parsed.skipped == 1);
    auto shuffled = parsed.rules;
    std::swap(shuffled.allow[0], shuffled.allow[1]);
    CHECK(base::same_trunk_rules(parsed.rules, shuffled));
    shuffled.deny.clear();
    CHECK_FALSE(base::same_trunk_rules(parsed.rules, shuffled));
}

TEST_CASE("the desktop's trunk settings are read from its trunk group", "[gateway][dv]")
{
    const auto s = base::read_desktop_settings(
        [](std::string_view group, std::string_view name) -> std::optional<std::string> {
            if (group != "trunk") {
                return std::nullopt;
            }
            if (name == "aliases") return std::string("100 = Fire\n");
            if (name == "maxFollowers") return std::string("4");
            return std::nullopt;
        });
    CHECK(s.trunk_aliases == "100 = Fire\n");
    CHECK(s.trunk_max_followers == 4);
    CHECK_FALSE(s.trunk_allow.has_value());
}
