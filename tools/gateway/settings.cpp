#include "tools/gateway/settings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "render/colour_map.h"
#include "render/spectrum_scale.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway {

namespace {

constexpr std::string_view kFloorPinned = "floorPinned";
constexpr std::string_view kFloorDb = "floorDb";
constexpr std::string_view kCeilingPinned = "ceilingPinned";
constexpr std::string_view kCeilingDb = "ceilingDb";
constexpr std::array kPins{kFloorPinned, kFloorDb, kCeilingPinned, kCeilingDb};

// Wider than any level there is, and narrow enough for a float to keep tenths.
constexpr double kLeastPinDb = -300.0;
constexpr double kMostPinDb = 300.0;

[[nodiscard]] std::string flag(bool on) { return on ? "true" : "false"; }

[[nodiscard]] bool is_pin(std::string_view name)
{
    return std::ranges::find(kPins, name) != kPins.end();
}

[[nodiscard]] bool is_flag(std::string_view name)
{
    return name == "oledBlack" || name == "waterfallAutoPivot" ||
           name == "spectrumFloorSmoothing" || name == "showAudioStrip" || name == kHighRateAudio ||
           name == kFloorPinned || name == kCeilingPinned;
}

[[nodiscard]] double within(std::string_view name, double value)
{
    if (name == "waterfallContrast") {
        return ui::clamp_waterfall_contrast(value);
    }
    if (name == "waterfallPivot") {
        return ui::clamp_waterfall_pivot(value);
    }
    if (name == "spectrumRangeFit") {
        return ui::clamp_range_fit(value);
    }
    if (name == "spectrumSmoothing") {
        return ui::clamp_smoothing(value);
    }
    return std::clamp(value, 0.0, kVoiceGainMostDb);
}

[[nodiscard]] double number_of(const std::vector<SettingItem>& items, std::string_view name)
{
    const auto wrapped = as_args(R"({"value":)" + find_setting(items, name)->value + "}");
    return wrapped ? wrapped->get_double("value").value_or(0.0) : 0.0;
}

[[nodiscard]] SettingChange pins_change(const std::vector<SettingItem>& now, std::string_view name,
                                        bool on, double db)
{
    ui::ScalePins pins;
    pins.floor_pinned = find_setting(now, kFloorPinned)->value == "true";
    pins.floor_db = static_cast<float>(number_of(now, kFloorDb));
    pins.ceiling_pinned = find_setting(now, kCeilingPinned)->value == "true";
    pins.ceiling_db = static_cast<float>(number_of(now, kCeilingDb));

    const float level = ui::pin_level(static_cast<float>(std::clamp(db, kLeastPinDb, kMostPinDb)));
    if (name == kFloorDb) {
        pins.floor_db = level;
    } else if (name == kCeilingDb) {
        pins.ceiling_db = level;
    } else {
        (name == kFloorPinned ? pins.floor_pinned : pins.ceiling_pinned) = on;
    }
    // The end that was named gives way to the other, as on the desktop.
    if (pins.floor_pinned && pins.ceiling_pinned) {
        pins = name == kFloorPinned || name == kFloorDb
                   ? ui::set_floor_pin(pins, pins.floor_db)
                   : ui::set_ceiling_pin(pins, pins.ceiling_db);
    }
    const auto tenths = [](float value) {
        return json_number(std::round(static_cast<double>(value) * 10.0) / 10.0);
    };
    return {{std::string(kFloorPinned), flag(pins.floor_pinned)},
            {std::string(kFloorDb), tenths(pins.floor_db)},
            {std::string(kCeilingPinned), flag(pins.ceiling_pinned)},
            {std::string(kCeilingDb), tenths(pins.ceiling_db)}};
}

}  // namespace

std::vector<SettingItem> settings_in_force(const ui::DisplaySettings& d, double voice_gain_db,
                                           bool high_rate_audio, const KeptSettings& own)
{
    std::vector<SettingItem> items = {
        {.name = "waterfallTheme",
         .value = json_string(ui::colour_map::kThemes[d.waterfall_theme].id)},
        {.name = "waterfallContrast", .value = json_number(d.waterfall_contrast)},
        {.name = "spectrumRangeFit", .value = json_number(d.spectrum_range_fit)},
        {.name = "spectrumSmoothing", .value = json_number(d.spectrum_smoothing)},
        {.name = std::string(kVoiceGain), .value = json_number(voice_gain_db)},
        {.name = "oledBlack", .value = flag(d.oled_black)},
        {.name = "waterfallPivot", .value = json_number(d.waterfall_pivot)},
        {.name = "waterfallAutoPivot", .value = flag(d.waterfall_auto_pivot)},
        {.name = std::string(kFloorPinned), .value = flag(d.pins.floor_pinned)},
        {.name = std::string(kFloorDb), .value = json_number(d.pins.floor_db)},
        {.name = std::string(kCeilingPinned), .value = flag(d.pins.ceiling_pinned)},
        {.name = std::string(kCeilingDb), .value = json_number(d.pins.ceiling_db)},
        {.name = "spectrumFloorSmoothing", .value = flag(d.spectrum_floor_smoothing)},
        {.name = "showAudioStrip", .value = flag(d.show_audio_strip)},
        {.name = std::string(kHighRateAudio), .value = flag(high_rate_audio)},
    };
    for (SettingItem& item : items) {
        if (const auto it = own.find(item.name); it != own.end()) {
            item.value = it->second;
            item.from_client = true;
        }
    }
    return items;
}

const SettingItem* find_setting(const std::vector<SettingItem>& items, std::string_view name)
{
    const auto it = std::ranges::find(items, name, &SettingItem::name);
    return it == items.end() ? nullptr : &*it;
}

Answer<SettingChange> setting_change(const webgate::Command& command,
                                     const std::vector<SettingItem>& now)
{
    const std::string name = *command.get_string("name");
    if (find_setting(now, name) == nullptr) {
        return refuse(code::kRefused, "There is no setting with that name.");
    }
    if (!given(command, "value")) {
        SettingChange out{{name, std::nullopt}};
        if (is_pin(name)) {
            for (const std::string_view pin : kPins) {
                out[std::string(pin)] = std::nullopt;
            }
        }
        return out;
    }
    if (name == "waterfallTheme") {
        const auto id = command.get_string("value");
        if (!id || std::ranges::none_of(ui::colour_map::kThemes,
                                        [&](const auto& t) { return *id == t.id; })) {
            return refuse(code::kBadArgs, "value must be the id of a theme.");
        }
        return SettingChange{{name, json_string(*id)}};
    }
    if (is_flag(name)) {
        const auto on = command.get_bool("value");
        if (!on) {
            return refuse(code::kBadArgs, "value must be true or false.");
        }
        return is_pin(name) ? pins_change(now, name, *on, 0.0) : SettingChange{{name, flag(*on)}};
    }
    const auto number = command.get_double("value");
    if (!number || !std::isfinite(*number)) {
        return refuse(code::kBadArgs, "value must be a number.");
    }
    return is_pin(name) ? pins_change(now, name, false, *number)
                        : SettingChange{{name, json_number(within(name, *number))}};
}

bool desktop_high_rate_audio(const webgate::DesktopValueReader& read)
{
    const auto text = read ? read("engine", kHighRateAudio) : std::nullopt;
    return text && (*text == "true" || *text == "1");
}

}  // namespace revenant::gateway
