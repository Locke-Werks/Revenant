#include "tools/gateway/base/display_sync.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace revenant::gateway::base {

namespace colour_map = ui::colour_map;

namespace {

[[nodiscard]] std::optional<double> parse_double(std::string_view text)
{
    double value = 0.0;
    const char* end = text.data() + text.size();
    const auto [at, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || at != end || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<bool> parse_bool(std::string_view text)
{
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "true" || lower == "1") {
        return true;
    }
    if (lower == "false" || lower == "0") {
        return false;
    }
    return std::nullopt;
}

[[nodiscard]] double read_double(const DisplayValueReader& read, std::string_view name,
                                 double fallback)
{
    const auto text = read(name);
    const auto value = text ? parse_double(*text) : std::nullopt;
    return value.value_or(fallback);
}

[[nodiscard]] bool read_bool(const DisplayValueReader& read, std::string_view name, bool fallback)
{
    const auto text = read(name);
    const auto value = text ? parse_bool(*text) : std::nullopt;
    return value.value_or(fallback);
}

}  // namespace

ui::DisplaySettings read_display_settings(const DisplayValueReader& read)
{
    ui::DisplaySettings s;
    if (!read) {
        return s;
    }
    s.pins.floor_pinned = read_bool(read, "floorPinned", s.pins.floor_pinned);
    s.pins.floor_db = static_cast<float>(read_double(read, "floorDb", s.pins.floor_db));
    s.pins.ceiling_pinned = read_bool(read, "ceilingPinned", s.pins.ceiling_pinned);
    s.pins.ceiling_db = static_cast<float>(read_double(read, "ceilingDb", s.pins.ceiling_db));
    s.waterfall_contrast =
        ui::clamp_waterfall_contrast(read_double(read, "waterfallContrast", s.waterfall_contrast));
    s.waterfall_pivot =
        ui::clamp_waterfall_pivot(read_double(read, "waterfallPivot", s.waterfall_pivot));
    s.waterfall_auto_pivot = read_bool(read, "waterfallAutoPivot", s.waterfall_auto_pivot);
    if (const auto theme = read("waterfallTheme")) {
        s.waterfall_theme = colour_map::theme_by_id(*theme);
    }
    s.oled_black = read_bool(read, "oledBlack", s.oled_black);
    s.spectrum_range_fit =
        ui::clamp_range_fit(read_double(read, "spectrumRangeFit", s.spectrum_range_fit));
    s.spectrum_smoothing =
        ui::clamp_smoothing(read_double(read, "spectrumSmoothing", s.spectrum_smoothing));
    s.spectrum_floor_smoothing =
        read_bool(read, "spectrumFloorSmoothing", s.spectrum_floor_smoothing);
    s.show_audio_strip = read_bool(read, "showAudioStrip", s.show_audio_strip);
    return s;
}

DisplayValueReader registry_display_reader()
{
    return registry_key_reader("display");
}

DisplayValueReader registry_key_reader(std::string_view subkey)
{
#ifdef _WIN32
    return [key = L"Software\\Locke Werks\\Revenant\\" + std::wstring(subkey.begin(), subkey.end())](
               std::string_view name) -> std::optional<std::string> {
        const std::wstring value(name.begin(), name.end());
        constexpr DWORD kTypes = RRF_RT_REG_SZ | RRF_RT_REG_DWORD | RRF_RT_REG_QWORD;
        DWORD type = 0;
        DWORD bytes = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), value.c_str(), kTypes, &type, nullptr,
                         &bytes) != ERROR_SUCCESS) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> data(bytes + sizeof(wchar_t), 0);
        if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), value.c_str(), kTypes, &type,
                         data.data(), &bytes) != ERROR_SUCCESS) {
            return std::nullopt;
        }
        if (type == REG_DWORD && bytes >= sizeof(DWORD)) {
            DWORD number = 0;
            std::memcpy(&number, data.data(), sizeof number);
            return std::to_string(number);
        }
        if (type == REG_QWORD && bytes >= sizeof(std::uint64_t)) {
            std::uint64_t number = 0;
            std::memcpy(&number, data.data(), sizeof number);
            return std::to_string(number);
        }
        if (type != REG_SZ) {
            return std::nullopt;
        }
        const auto* wide = reinterpret_cast<const wchar_t*>(data.data());
        const int length = static_cast<int>(wcsnlen(wide, data.size() / sizeof(wchar_t)));
        const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, length, nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(std::max(needed, 0)), '\0');
        if (needed > 0) {
            WideCharToMultiByte(CP_UTF8, 0, wide, length, out.data(), needed, nullptr, nullptr);
        }
        return out;
    };
#else
    static_cast<void>(subkey);
    return [](std::string_view) { return std::optional<std::string>{}; };
#endif
}

DisplaySettingsSource::DisplaySettingsSource(DisplayValueReader reader,
                                             std::function<Clock::time_point()> clock,
                                             std::chrono::milliseconds interval)
    : reader_(std::move(reader)), clock_(std::move(clock)), interval_(interval)
{
}

ui::DisplaySettings DisplaySettingsSource::current()
{
    const auto now = clock_ ? clock_() : Clock::now();
    const std::lock_guard lock(mutex_);
    if (!read_at_ || now - *read_at_ >= interval_) {
        settings_ = read_display_settings(reader_);
        read_at_ = now;
    }
    return settings_;
}

Palette spectrum_palette(std::size_t theme, bool black)
{
    Palette out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const float t = static_cast<float>(i) / 255.0F;
        out[i] = colour_map::table(theme, black)[static_cast<std::size_t>(
            std::lround(t * static_cast<float>(colour_map::kTableSize - 1)))];
    }
    return out;
}

}  // namespace revenant::gateway::base
