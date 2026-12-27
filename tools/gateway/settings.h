// The settings a client can have its own value of, and what each may hold.
//
// Everything starts as the desktop's. A client's value is kept beside its key
// and never written to the desktop.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "render/display_settings.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/events.h"
#include "tools/webgate/desktop_settings.h"

namespace revenant::gateway {

inline constexpr std::string_view kVoiceGain = "voiceGainDb";
// Takes effect when an engine is started.
inline constexpr std::string_view kHighRateAudio = "highRateAudio";
inline constexpr std::uint32_t kHighAudioRate = 96'000;

// Values by setting name, each JSON as text. Nothing is following the desktop.
using KeptSettings = std::map<std::string, std::string>;
using SettingChange = std::map<std::string, std::optional<std::string>>;

// Every setting with the value in force: the client's own where it has one.
[[nodiscard]] std::vector<SettingItem> settings_in_force(const ui::DisplaySettings& display,
                                                         double voice_gain_db,
                                                         bool high_rate_audio,
                                                         const KeptSettings& own);

[[nodiscard]] const SettingItem* find_setting(const std::vector<SettingItem>& items,
                                              std::string_view name);

// What setSetting changes in what is kept. The two ends of the scale go together,
// because where one may be depends on the other: naming any of the four makes all
// four the client's, and null gives all four back.
[[nodiscard]] Answer<SettingChange> setting_change(const webgate::Command& command,
                                                   const std::vector<SettingItem>& now);

// The desktop's switch for 96 kHz audio, off when it has set none.
[[nodiscard]] bool desktop_high_rate_audio(const webgate::DesktopValueReader& read);

}  // namespace revenant::gateway
