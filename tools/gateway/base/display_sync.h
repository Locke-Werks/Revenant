// The desktop's display settings, read for the phone's spectrum and waterfall.
//
// The owner's decision of 2026-11-03: the phone has no display settings of its
// own. Its scale, contrast and colours are the desktop client's, read from
// where that client stores them, HKCU\Software\Locke Werks\Revenant\display.
// pictures.cpp applies them with the desktop's own rules from ui/render.
//
// Only a desktop on this machine is followed: the settings are this account's
// registry, and a desktop running on another PC writes its own.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "render/display_settings.h"

namespace revenant::gateway::base {

// One value of the desktop's display key, by its name under that key
// ("waterfallContrast"), as the text QSettings stored; nullopt when absent.
// Qt stores doubles and bools as REG_SZ text ("1.44", "true") and integers as
// REG_DWORD, which a reader returns in decimal.
using DisplayValueReader = std::function<std::optional<std::string>(std::string_view name)>;

// The settings from a reader. A value missing or not parseable takes the
// desktop's default, and every value goes through the desktop's clamps.
[[nodiscard]] ui::DisplaySettings read_display_settings(const DisplayValueReader& read);

// Reads HKCU\Software\Locke Werks\Revenant\display. Answers nothing off
// Windows.
[[nodiscard]] DisplayValueReader registry_display_reader();

// The same read for another key under HKCU\Software\Locke Werks\Revenant,
// by its name ("audio").
[[nodiscard]] DisplayValueReader registry_key_reader(std::string_view subkey);

// The settings, re-read at most once an interval however often they are
// asked for. Any thread.
class DisplaySettingsSource {
public:
    using Clock = std::chrono::steady_clock;

    explicit DisplaySettingsSource(DisplayValueReader reader,
                                   std::function<Clock::time_point()> clock = {},
                                   std::chrono::milliseconds interval = std::chrono::seconds(2));

    [[nodiscard]] ui::DisplaySettings current();

private:
    DisplayValueReader reader_;
    std::function<Clock::time_point()> clock_;
    std::chrono::milliseconds interval_;
    std::mutex mutex_;
    std::optional<Clock::time_point> read_at_;
    ui::DisplaySettings settings_;
};

using Palette = std::array<ui::colour_map::Srgb8, 256>;

// The desktop trace's fill gradient, colour_at at b / 255.
[[nodiscard]] Palette spectrum_palette(std::size_t theme, bool black);

}  // namespace revenant::gateway::base
