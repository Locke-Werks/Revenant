// The tokens the strip under the frequency ruler draws: band-plan channels
// such as "20 m FT8" or "WX3", and nothing else.
//
// Qt-free so ui/tests can hold it. models/live_labels_model.cpp measures the
// text and hands the result to render/label_layout.h.
//
// THE PLAN ONLY, SINCE 2026-12-23. These used to be drawn over the trace with
// the names of live detections among them, and every detection was then
// labelled twice: here, and on the plate render/spectrum_item.cpp paints
// across the top of the spectrum. The plate and the block under it are the
// ones that stay, and a click on either tunes with the label's mode.
//
// ONLY CHANNEL ROWS. Allocations and sub-bands already have the band bar above
// the trace. A channel is a point an operator tunes to, which is what a token
// with a tick to the ruler is for.
//
// A CROWDED GROUP COLLAPSES TO ITS PARENT, EXCEPT IN AN AMATEUR BAND. At a
// wide span the seven NOAA weather channels sit within a few pixels of each
// other and are interchangeable, so they are drawn as one token carrying the
// group name, at the member nearest their middle, until zooming spreads them.
// Amateur rows are not interchangeable: "20 m channels" says nothing that
// "20 m FT8" and "20 m SSTV" do not say better. Until 2026-12-23 they did
// collapse, all into "Amateur calling", and FT8 on 10 m and 2 m could not be
// seen at any span wide enough to hold the band. They keep their own names
// and plan_token_priority decides which survive a crowd; the rest leave their
// tick on the ruler and are counted.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "models/band_plan.h"
#include "models/ruler.h"

namespace revenant::ui {

// Which kinds of token the operator wants, a bit each, stored as one integer.
// Bit 0 was "heard now", the live detections' names, and is retired rather
// than reused: stored values from before 2026-12-23 carry it.
enum LabelCategory : std::uint32_t {
    kLabelAmateur = 1u << 1,
    kLabelWeather = 1u << 2,
    kLabelAviation = 1u << 3,
    kLabelMarine = 1u << 4,
    kLabelPublicSafety = 1u << 5,
    kLabelPersonal = 1u << 6,
    kLabelBroadcast = 1u << 7,
    kLabelOther = 1u << 8,
};
inline constexpr std::uint32_t kLabelAll = ((1u << 9) - 1u) & ~1u;

// A stored category mask as this version reads it: the retired bit goes, and
// every choice about the plan's own categories is kept, all of them off
// included.
[[nodiscard]] constexpr std::uint32_t restore_label_categories(std::uint32_t stored)
{
    return stored & kLabelAll;
}

inline constexpr double kGroupSpreadPx = 40.0;

[[nodiscard]] constexpr std::uint32_t label_category(BandColour colour)
{
    switch (colour) {
        case BandColour::kAmateur: return kLabelAmateur;
        case BandColour::kWeather: return kLabelWeather;
        case BandColour::kAviation: return kLabelAviation;
        case BandColour::kMarine: return kLabelMarine;
        case BandColour::kLandMobile:
        case BandColour::kPublicSafety: return kLabelPublicSafety;
        case BandColour::kPersonal: return kLabelPersonal;
        case BandColour::kBroadcast: return kLabelBroadcast;
        case BandColour::kSatellite:
        case BandColour::kIsm:
        case BandColour::kGovernment:
        case BandColour::kOther: return kLabelOther;
    }
    return kLabelOther;
}

// Which tokens survive a crowd. Read off the row's name, because the name is
// what says which mode it is. FT8 first, as the busiest frequency on most
// bands; then the places people call and the image and APRS frequencies; then
// FT4 and WSPR; then everything else; and last the modes with few users and the second choices.
// A favourite outranks all of them.
[[nodiscard]] constexpr double plan_token_priority(const Band& band)
{
    const auto names = [&](std::string_view word) {
        return band.name.find(word) != std::string_view::npos;
    };
    double priority = 10.0;
    if (names(" alt") || names("JT65") || names("JT9") || names("Q65") || names("FST4W") ||
        names("Olivia") || names("Hell") || names("ALE") || names(" DX") || names("events")) {
        priority = 6.0;
    } else if (names("FT8")) {
        priority = 18.0;
    } else if (names(" call") || names("SSTV") || names("APRS")) {
        priority = 14.0;
    } else if (names("FT4") || names("WSPR")) {
        priority = 12.0;
    }
    return priority + (band.favourite ? 10.0 : 0.0);
}

// A collapsed group stands for all its members, so it ranks over a plain one.
inline constexpr double kGroupPriority = 15.0;

struct PlanToken {
    std::string text;
    std::int64_t hz = 0;

    // What a click sets, as core/engine/vrx.h spells it; "" leaves it to the
    // receiver's own rule.
    std::string mode;

    // The published plan the row was read from, for the tooltip.
    std::string source;

    double priority = 0.0;
};

struct PlanTokenView {
    double low_hz = 0.0;
    double high_hz = 0.0;
    double width_px = 0.0;
    std::uint32_t regions = kRegionUSCA;
    std::uint32_t categories = kLabelAll;
};

[[nodiscard]] inline std::vector<PlanToken> plan_tokens(const PlanTokenView& view)
{
    std::vector<PlanToken> out;
    if (!(view.high_hz > view.low_hz) || !(view.width_px > 0.0)) {
        return out;
    }
    const double hz_per_px = (view.high_hz - view.low_hz) / view.width_px;

    const auto token = [](const Band& band, std::string_view text, double priority) {
        return PlanToken{std::string(text), band.centre_hz, std::string(band.mode),
                         std::string(band.source), priority};
    };

    // Grouped by parent; a row with no parent stands alone.
    std::map<std::string_view, std::vector<const Band*>> groups;
    for (const Band* band : bands_overlapping(static_cast<std::int64_t>(view.low_hz),
                                              static_cast<std::int64_t>(view.high_hz),
                                              view.regions)) {
        const double hz = static_cast<double>(band->centre_hz);
        if (band->kind != BandKind::kChannel || hz < view.low_hz || hz > view.high_hz ||
            (label_category(band->colour) & view.categories) == 0) {
            continue;
        }
        if (band->parent.empty() || band->colour == BandColour::kAmateur) {
            out.push_back(token(*band, band->name, plan_token_priority(*band)));
        } else {
            groups[band->parent].push_back(band);
        }
    }

    for (auto& [parent, members] : groups) {
        std::sort(members.begin(), members.end(),
                  [](const Band* a, const Band* b) { return a->centre_hz < b->centre_hz; });
        const double spread_px =
            static_cast<double>(members.back()->centre_hz - members.front()->centre_hz) / hz_per_px;
        if (members.size() < 2 || spread_px >= kGroupSpreadPx * static_cast<double>(members.size())) {
            for (const Band* band : members) {
                out.push_back(token(*band, band->name, plan_token_priority(*band)));
            }
            continue;
        }
        const double middle = static_cast<double>(members.front()->centre_hz + members.back()->centre_hz) / 2.0;
        const Band* nearest = *std::min_element(members.begin(), members.end(),
                                                [&](const Band* a, const Band* b) {
                                                    return std::abs(static_cast<double>(a->centre_hz) - middle) <
                                                           std::abs(static_cast<double>(b->centre_hz) - middle);
                                                });
        out.push_back(token(*nearest, parent, kGroupPriority + (nearest->favourite ? 10.0 : 0.0)));
    }
    return out;
}

// The x of a token's frequency in a view, the same mapping the ruler uses.
[[nodiscard]] inline double plan_token_x(const PlanToken& token, const PlanTokenView& view)
{
    return ruler_x(static_cast<double>(token.hz), view.low_hz, view.high_hz, view.width_px);
}

}  // namespace revenant::ui
