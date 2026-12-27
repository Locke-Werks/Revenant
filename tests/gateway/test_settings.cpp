// What setSetting takes for each name, and whose value is in force.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <string_view>

#include "tools/gateway/settings.h"

using namespace revenant;
using namespace revenant::gateway;

namespace {

// A desktop, and one client's own values beside it.
struct Shelf {
    ui::DisplaySettings desktop;
    KeptSettings own;

    [[nodiscard]] std::vector<SettingItem> now() const
    {
        return settings_in_force(desktop, 6.0, false, own);
    }
    [[nodiscard]] std::string value(std::string_view name) const
    {
        const auto items = now();
        const SettingItem* item = find_setting(items, name);
        REQUIRE(item != nullptr);
        return item->value;
    }
    [[nodiscard]] bool from_client(std::string_view name) const
    {
        return find_setting(now(), name)->from_client;
    }
    // Sets it as the hub does, or says the code it was refused with.
    std::string set(const std::string& name, const std::string& json)
    {
        const auto command = as_args(R"({"name":")" + name + R"(","value":)" + json + "}");
        REQUIRE(command.has_value());
        const auto change = setting_change(*command, now());
        if (!change) {
            return std::string(change.error().code);
        }
        for (const auto& [key, to] : *change) {
            if (to) {
                own[key] = *to;
            } else {
                own.erase(key);
            }
        }
        return "ok";
    }
};

}  // namespace

TEST_CASE("Every setting starts as the desktop's and can be the client's", "[gateway][settings]")
{
    const std::map<std::string, std::string> others = {
        {"waterfallTheme", R"("glacier")"}, {"waterfallContrast", "1.25"},
        {"spectrumRangeFit", "0.5"},        {"spectrumSmoothing", "0.75"},
        {"voiceGainDb", "12"},              {"oledBlack", "true"},
        {"waterfallPivot", "0.5"},        {"waterfallAutoPivot", "true"},
        {"floorPinned", "true"},            {"floorDb", "-112.5"},
        {"ceilingPinned", "true"},          {"ceilingDb", "-20.5"},
        {"spectrumFloorSmoothing", "false"}, {"showAudioStrip", "false"},
        {"highRateAudio", "true"},
    };
    const auto items = Shelf().now();
    CHECK(items.size() == others.size());
    for (const SettingItem& item : items) {
        INFO(item.name);
        REQUIRE(others.contains(item.name));
        Shelf shelf;
        CHECK_FALSE(shelf.from_client(item.name));
        CHECK(shelf.value(item.name) != others.at(item.name));
        CHECK(shelf.set(item.name, others.at(item.name)) == "ok");
        CHECK(shelf.value(item.name) == others.at(item.name));
        CHECK(shelf.from_client(item.name));
        CHECK(shelf.set(item.name, "null") == "ok");
        CHECK(shelf.value(item.name) == item.value);
        CHECK(shelf.own.empty());
    }
}

TEST_CASE("A value of the wrong kind or name is refused", "[gateway][settings]")
{
    Shelf shelf;
    CHECK(shelf.set("waterfallTheme", R"("nosuch")") == code::kBadArgs);
    CHECK(shelf.set("waterfallTheme", "1") == code::kBadArgs);
    CHECK(shelf.set("oledBlack", "1") == code::kBadArgs);
    CHECK(shelf.set("highRateAudio", R"("true")") == code::kBadArgs);
    CHECK(shelf.set("floorPinned", "-100") == code::kBadArgs);
    CHECK(shelf.set("floorDb", "true") == code::kBadArgs);
    CHECK(shelf.set("waterfallPivot", R"("0.5")") == code::kBadArgs);
    CHECK(shelf.set("lastSource", "true") == code::kRefused);
    CHECK(shelf.set("lastSource", "null") == code::kRefused);
    CHECK(shelf.own.empty());
}

TEST_CASE("Numbers are held to what the desktop allows", "[gateway][settings]")
{
    Shelf shelf;
    CHECK(shelf.set("waterfallPivot", "9") == "ok");
    CHECK(shelf.value("waterfallPivot").starts_with("0.9"));
    CHECK(shelf.set("spectrumRangeFit", "-3") == "ok");
    CHECK(shelf.value("spectrumRangeFit") == "0");
    CHECK(shelf.set("floorDb", "-1e30") == "ok");
    CHECK(shelf.value("floorDb") == "-300");
}

TEST_CASE("The ends of the scale go together and stay apart", "[gateway][settings]")
{
    Shelf shelf;
    shelf.desktop.pins = {.floor_pinned = true,
                          .floor_db = -120.0F,
                          .ceiling_pinned = true,
                          .ceiling_db = -30.0F};

    // One end moved is all four the client's, so a change at the desktop does not
    // move the other end under it.
    CHECK(shelf.set("ceilingDb", "-40.04") == "ok");
    CHECK(shelf.own.size() == 4);
    shelf.desktop.pins.floor_db = -10.0F;
    CHECK(shelf.value("floorDb") == "-120");
    CHECK(shelf.value("ceilingDb") == "-40");

    // The end that is moved gives way.
    CHECK(shelf.set("floorDb", "-20") == "ok");
    CHECK(shelf.value("floorDb") == "-41");
    CHECK(shelf.value("ceilingDb") == "-40");
    CHECK(shelf.set("ceilingDb", "-200") == "ok");
    CHECK(shelf.value("ceilingDb") == "-40");

    // A level that is not pinned bounds nothing.
    CHECK(shelf.set("ceilingPinned", "false") == "ok");
    CHECK(shelf.set("floorDb", "-20") == "ok");
    CHECK(shelf.value("floorDb") == "-20");
    CHECK(shelf.set("ceilingPinned", "true") == "ok");
    CHECK(shelf.value("ceilingDb") == "-19");

    CHECK(shelf.set("ceilingPinned", "null") == "ok");
    CHECK(shelf.own.empty());
    CHECK(shelf.value("floorDb") == "-10");
}

TEST_CASE("The desktop's 96 kHz switch is read as it is stored", "[gateway][settings]")
{
    std::optional<std::string> stored;
    const auto read = [&](std::string_view group, std::string_view name) {
        return group == "engine" && name == "highRateAudio" ? stored : std::nullopt;
    };
    CHECK_FALSE(desktop_high_rate_audio(read));
    stored = "true";
    CHECK(desktop_high_rate_audio(read));
    stored = "false";
    CHECK_FALSE(desktop_high_rate_audio(read));
    CHECK_FALSE(desktop_high_rate_audio({}));
}
