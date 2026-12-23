// plan_tokens: which band-plan channels the strip under the ruler shows.
//
// EVERY TEST HERE NAMES THE WRONG IMPLEMENTATION IT REJECTS, in its own
// comment, for the reason test_audio_ring.cpp gives.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "models/live_labels.h"
#include "render/label_layout.h"

using namespace revenant::ui;

namespace {

[[nodiscard]] bool has(const std::vector<PlanToken>& tokens, std::string_view text)
{
    return std::any_of(tokens.begin(), tokens.end(),
                       [&](const PlanToken& t) { return t.text == text; });
}

[[nodiscard]] PlanTokenView view_of(double low_hz, double high_hz, double width_px,
                                    std::uint32_t regions = kRegionUSCA)
{
    PlanTokenView view;
    view.low_hz = low_hz;
    view.high_hz = high_hz;
    view.width_px = width_px;
    view.regions = regions;
    return view;
}

// What the strip draws, with plates measured as its monospace font draws
// them: about 7 px a character and 4 px of padding each side.
[[nodiscard]] std::vector<PlanToken> drawn(const PlanTokenView& view)
{
    const std::vector<PlanToken> tokens = plan_tokens(view);
    std::vector<LabelCandidate> candidates;
    for (const PlanToken& t : tokens) {
        candidates.push_back(LabelCandidate{plan_token_x(t, view),
                                            7.0 * static_cast<double>(t.text.size()) + 8.0,
                                            t.priority});
    }
    const LabelLayout layout = layout_labels(candidates, view.width_px);
    std::vector<PlanToken> out;
    for (const LabelPlacement& place : layout.placed) {
        out.push_back(tokens[place.index]);
    }
    return out;
}

[[nodiscard]] const Band* channel(std::string_view name, std::uint32_t region)
{
    for (const Band& band : kBands) {
        if (band.kind == BandKind::kChannel && band.name == name && (band.regions & region) != 0) {
            return &band;
        }
    }
    return nullptr;
}

}  // namespace

// Rejects an allocation or a sub-band in the strip, which the band bar already
// draws, and a row that is not in the plan at all.
TEST_CASE("the strip holds plan channels and nothing else", "[live_labels]")
{
    const auto tokens = plan_tokens(view_of(14'000'000.0, 14'350'000.0, 1400.0));
    REQUIRE_FALSE(tokens.empty());
    for (const PlanToken& t : tokens) {
        CAPTURE(t.text);
        CHECK(std::any_of(kBands.begin(), kBands.end(), [&](const Band& b) {
            return b.kind == BandKind::kChannel && b.name == t.text && b.centre_hz == t.hz &&
                   b.mode == t.mode && b.source == t.source;
        }));
    }
    CHECK_FALSE(has(tokens, "20 m"));
    CHECK_FALSE(has(tokens, "20 m phone Extra"));
}

// Rejects seven overlapping WX tokens at a wide span.
TEST_CASE("a crowded group collapses to its parent at a wide span", "[live_labels]")
{
    const auto wide = plan_tokens(view_of(160'000'000.0, 165'000'000.0, 1000.0));
    CHECK(has(wide, "NOAA weather"));
    CHECK_FALSE(has(wide, "WX1"));

    const auto zoomed = plan_tokens(view_of(162'300'000.0, 162'700'000.0, 1000.0));
    CHECK_FALSE(has(zoomed, "NOAA weather"));
    CHECK(has(zoomed, "WX1"));
}

// Rejects folding every amateur mode in view into one "Amateur calling" label,
// which hid the 10 m and 2 m FT8 rows at any wide span, and rejects a crowd
// that keeps JT9 and drops FT8 or SSTV.
TEST_CASE("amateur modes keep their own names at a wide span", "[live_labels]")
{
    const auto ten = drawn(view_of(27'600'000.0, 30'000'000.0, 1400.0));
    CHECK(has(ten, "10 m FT8"));
    CHECK(has(ten, "10 m SSTV"));
    CHECK(has(ten, "10 m WSPR"));
    CHECK(has(ten, "10 m FM call"));
    CHECK_FALSE(has(ten, "Amateur calling"));
    CHECK_FALSE(has(ten, "10 m channels"));

    const auto two = drawn(view_of(143'800'000.0, 146'200'000.0, 1000.0));
    CHECK(has(two, "2 m FT8"));
    CHECK(has(two, "APRS"));
    CHECK_FALSE(has(two, "2 m channels"));

    const auto twenty = drawn(view_of(13'000'000.0, 15'400'000.0, 1400.0));
    CHECK(has(twenty, "20 m FT8"));
    CHECK(has(twenty, "20 m SSTV"));
}

// Rejects a token the layout can never show: one that shares its frequency
// with more rows than the strip has, so that zooming in never reaches it.
TEST_CASE("every amateur channel can be found by zooming in", "[live_labels]")
{
    for (const std::uint32_t region : {std::uint32_t{kRegionUS}, std::uint32_t{kRegionCA}, kRegionUSCA}) {
        for (const Band& band : kBands) {
            if (band.kind != BandKind::kChannel || band.colour != BandColour::kAmateur ||
                (band.regions & region) == 0) {
                continue;
            }
            CAPTURE(band.name, band.centre_hz, region);
            const double hz = static_cast<double>(band.centre_hz);
            const auto shown = drawn(view_of(hz - 2'500.0, hz + 2'500.0, 1000.0, region));
            CHECK(std::any_of(shown.begin(), shown.end(), [&](const PlanToken& t) {
                return t.text == band.name && t.hz == band.centre_hz;
            }));
        }
    }
}

// Rejects a category switch that does nothing.
TEST_CASE("categories filter the plan's tokens", "[live_labels]")
{
    PlanTokenView view = view_of(162'300'000.0, 162'700'000.0, 1000.0);
    REQUIRE(has(plan_tokens(view), "WX1"));
    view.categories = kLabelAll & ~kLabelWeather;
    CHECK_FALSE(has(plan_tokens(view), "WX1"));
}

// Rejects reading "heard now", the retired bit 0, as a category, and rejects
// losing the operator's other choices along with it.
TEST_CASE("a stored category mask from before the strip is migrated", "[live_labels]")
{
    CHECK(restore_label_categories(0x1FFu) == kLabelAll);
    CHECK(restore_label_categories(1u) == 0u);
    CHECK(restore_label_categories(1u | kLabelAmateur | kLabelMarine) == (kLabelAmateur | kLabelMarine));
    CHECK(restore_label_categories(kLabelWeather) == kLabelWeather);
    CHECK(restore_label_categories(0xFFFF'FFFFu) == kLabelAll);
}

// Rejects a mode going missing from a band that has a published frequency for
// it. The hertz are the published ones, so a digit dropped in the table fails.
TEST_CASE("published amateur frequencies are in the plan", "[live_labels]")
{
    struct Expected {
        std::string_view name;
        std::int64_t hz;
        std::string_view mode;
    };
    const std::vector<Expected> expected{
        {"2200 m WSPR/FST4/JT9", 136'000, "usb"},
        {"630 m WSPR/FST4/JT9", 474'200, "usb"},
        {"160 m FT8", 1'840'000, "usb"},
        {"80 m FT8", 3'573'000, "usb"},
        {"60 m FT8", 5'357'000, "usb"},
        {"40 m FT8", 7'074'000, "usb"},
        {"30 m FT8", 10'136'000, "usb"},
        {"20 m FT8", 14'074'000, "usb"},
        {"17 m FT8", 18'100'000, "usb"},
        {"15 m FT8", 21'074'000, "usb"},
        {"12 m FT8", 24'915'000, "usb"},
        {"10 m FT8", 28'074'000, "usb"},
        {"6 m FT8", 50'313'000, "usb"},
        {"2 m FT8", 144'174'000, "usb"},
        {"1.25 m FT8/MSK144", 222'080'000, "usb"},
        {"70 cm FT8", 432'174'000, "usb"},
        {"33 cm FT8", 903'174'000, "usb"},
        {"23 cm FT8", 1'296'174'000, "usb"},
        {"40 m FT4", 7'047'500, "usb"},
        {"20 m FT4", 14'080'000, "usb"},
        {"20 m WSPR", 14'095'600, "usb"},
        {"20 m JS8", 14'078'000, "usb"},
        {"20 m PSK31", 14'070'000, "usb"},
        {"20 m Olivia", 14'071'500, "usb"},
        {"20 m VarAC", 14'105'000, "usb"},
        {"20 m FreeDV", 14'236'000, "usb"},
        {"80 m RTTY", 3'590'000, "lsb"},
        {"15 m RTTY", 21'090'000, "lsb"},
        {"80 m SSTV", 3'845'000, "lsb"},
        {"40 m SSTV", 7'171'000, "lsb"},
        {"20 m SSTV", 14'230'000, "usb"},
        {"15 m SSTV", 21'340'000, "usb"},
        {"10 m SSTV", 28'680'000, "usb"},
        {"30 m APRS", 10'147'600, "usb"},
        {"6 m MSK144", 50'260'000, "usb"},
        {"6 m Q65", 50'275'000, "usb"},
        {"APRS", 144'390'000, "nfm"},
        {"ISS SSTV", 437'550'000, "nfm"},
        {"2 m packet", 145'010'000, "nfm"},
        {"70 cm DMR call", 441'000'000, "dmr"},
    };
    for (const Expected& e : expected) {
        CAPTURE(e.name);
        const Band* band = channel(e.name, kRegionUS);
        REQUIRE(band != nullptr);
        CHECK(band->centre_hz == e.hz);
        CHECK(band->mode == e.mode);
        CHECK_FALSE(band->source.empty());
        // What a click on the spectrum there gets, not only a click on the token.
        CHECK(band_mode_at(e.hz, kRegionUS) == e.mode);
    }
    REQUIRE(channel("12 m SSTV", kRegionCA) != nullptr);
    CHECK(channel("12 m SSTV", kRegionUS) == nullptr);
}
