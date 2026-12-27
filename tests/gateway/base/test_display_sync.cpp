// tools/gateway/base/display_sync.h: the phone following the desktop's display
// settings. Each case names the wrong implementation it rejects.

#include <chrono>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/base/display_sync.h"

namespace {

using revenant::ui::DisplaySettings;
using revenant::gateway::base::DisplaySettingsSource;
using revenant::gateway::base::DisplayValueReader;
namespace ui = revenant::ui;
namespace colour_map = revenant::ui::colour_map;

[[nodiscard]] DisplayValueReader reader_of(std::map<std::string, std::string> values)
{
    return [values = std::move(values)](std::string_view name) -> std::optional<std::string> {
        const auto at = values.find(std::string(name));
        if (at == values.end()) {
            return std::nullopt;
        }
        return at->second;
    };
}

// What the registry on the owner's machine held on 2026-11-03, as Qt wrote it.
[[nodiscard]] std::map<std::string, std::string> owners_key()
{
    return {
        {"waterfallContrast", "1.44"},
        {"spectrumRangeFit", "0.96"},
        {"spectrumSmoothing", "0.27"},
        {"spectrumFloorSmoothing", "true"},
        {"waterfallPivot", "0.949999988079071"},
        {"floorPinned", "false"},
        {"floorDb", "0"},
        {"ceilingPinned", "false"},
        {"ceilingDb", "-42.29999923706055"},
        {"waterfallAutoPivot", "true"},
        {"waterfallTheme", "dusk"},
        {"oledBlack", "true"},
        {"timeMarkerSeconds", "10"},
    };
}

}  // namespace

// Rejects a parser that expects REG_DWORD booleans or locale-dependent
// decimals: Qt writes both as text.
TEST_CASE("the desktop's registry text reads back as its settings", "[gateway][display]")
{
    const DisplaySettings s = revenant::gateway::base::read_display_settings(reader_of(owners_key()));
    CHECK(s.waterfall_contrast == 1.44);
    CHECK(s.spectrum_range_fit == 0.96);
    CHECK(s.spectrum_smoothing == 0.27);
    CHECK(s.spectrum_floor_smoothing);
    CHECK(s.waterfall_pivot == ui::clamp_waterfall_pivot(0.949999988079071));
    CHECK(s.waterfall_auto_pivot);
    CHECK(s.waterfall_theme == colour_map::theme_by_id("dusk"));
    CHECK(s.oled_black);
    CHECK_FALSE(s.pins.floor_pinned);
    CHECK_FALSE(s.pins.ceiling_pinned);
    CHECK(s.pins.ceiling_db == -42.3F);
}

// Rejects a missing key read as zeros: a fresh install has no display key
// at all, and the phone must look like a fresh desktop.
TEST_CASE("a missing key is the desktop's defaults", "[gateway][display]")
{
    const DisplaySettings s = revenant::gateway::base::read_display_settings(
        [](std::string_view) { return std::optional<std::string>{}; });
    CHECK(s == DisplaySettings{});
    CHECK(s.spectrum_smoothing == ui::kDefaultSmoothDecaySeconds);
    CHECK(s.waterfall_pivot == ui::kDefaultCurvePivot);
    CHECK(s.spectrum_floor_smoothing);
    CHECK(s.show_audio_strip);
    CHECK(s.waterfall_theme == colour_map::kDefaultTheme);
}

TEST_CASE("the audio strip is off where the desktop turned it off", "[gateway][display]")
{
    CHECK_FALSE(revenant::gateway::base::read_display_settings(reader_of({{"showAudioStrip", "false"}}))
                    .show_audio_strip);
}

// Rejects trusting a hand-edited value: garbage is the default, and a number
// out of range takes the desktop's clamp rather than extrapolating.
TEST_CASE("malformed values are defaults and numbers are clamped", "[gateway][display]")
{
    const DisplaySettings s = revenant::gateway::base::read_display_settings(reader_of({
        {"waterfallContrast", "9"},
        {"spectrumRangeFit", "lots"},
        {"spectrumSmoothing", "1.5x"},
        {"waterfallPivot", "2"},
        {"waterfallTheme", "plaid"},
        {"oledBlack", "perhaps"},
        {"floorPinned", "true"},
        {"floorDb", "-101.5"},
    }));
    CHECK(s.waterfall_contrast == ui::kMaxWaterfallContrast);
    CHECK(s.spectrum_range_fit == 0.0);
    CHECK(s.spectrum_smoothing == ui::kDefaultSmoothDecaySeconds);
    CHECK(s.waterfall_pivot == ui::kMaxCurvePivot);
    CHECK(s.waterfall_theme == colour_map::kDefaultTheme);
    CHECK_FALSE(s.oled_black);
    CHECK(s.pins.floor_pinned);
    CHECK(s.pins.floor_db == -101.5F);
}

// Rejects reading the registry per frame, or never again after the first.
TEST_CASE("the settings are re-read once an interval", "[gateway][display]")
{
    int reads = 0;
    std::string contrast = "0.5";
    const DisplayValueReader counting = [&](std::string_view name) -> std::optional<std::string> {
        if (name == "waterfallContrast") {
            ++reads;
            return contrast;
        }
        return std::nullopt;
    };
    auto now = DisplaySettingsSource::Clock::now();
    DisplaySettingsSource source(counting, [&] { return now; }, std::chrono::seconds(2));
    CHECK(source.current().waterfall_contrast == 0.5);
    contrast = "1.5";
    now += std::chrono::milliseconds(1900);
    CHECK(source.current().waterfall_contrast == 0.5);
    CHECK(reads == 1);
    now += std::chrono::milliseconds(200);
    CHECK(source.current().waterfall_contrast == 1.5);
    CHECK(reads == 2);
}

// Rejects a palette sampled off by one entry, or one that forgets the bottom
// has to be the background to the bit.
TEST_CASE("the palette is the desktop's table", "[gateway][display]")
{
    const std::size_t dusk = colour_map::theme_by_id("dusk");
    const auto& table = colour_map::table(dusk, true);
    const auto fill = revenant::gateway::base::spectrum_palette(dusk, true);
    for (std::size_t i = 0; i < 256; ++i) {
        const auto& want = table[static_cast<std::size_t>(std::lround(i / 255.0 * 1023.0))];
        CHECK(fill[i].r == want.r);
        CHECK(fill[i].g == want.g);
        CHECK(fill[i].b == want.b);
    }
    CHECK(fill[0].r == 0);
    CHECK(fill[0].g == 0);
    CHECK(fill[0].b == 0);
}
