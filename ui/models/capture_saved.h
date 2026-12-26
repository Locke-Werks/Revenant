// The rolling capture's settings as they are stored, and the choice they come to.
//
// Two programs read them, the settings window through QSettings and
// revenant-gateway through the registry, and both start an engine with the
// result. What an absent value means is here so that both start the same one.
//
// This header holds no Qt.

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "models/capture_choice.h"

namespace revenant::ui {

inline constexpr std::string_view kCaptureGroup = "capture";
inline constexpr std::string_view kCaptureEnabledLeaf = "enabled";
inline constexpr std::string_view kCaptureFolderLeaf = "folder";
inline constexpr std::string_view kCaptureRetainLeaf = "retain";
inline constexpr std::string_view kCaptureMaxAgeLeaf = "maxAge";

// Nothing is a key never written.
struct SavedCapture {
    std::optional<bool> enabled;
    std::optional<std::wstring> folder;
    std::optional<std::string> retain;
    std::optional<std::string> max_age;
};

[[nodiscard]] inline CaptureChoice capture_choice_from(SavedCapture saved,
                                                       std::wstring default_folder)
{
    CaptureChoice choice;
    choice.enabled = saved.enabled.value_or(kCaptureEnabledDefault);
    choice.folder = saved.folder && !saved.folder->empty() ? std::move(*saved.folder)
                                                           : std::move(default_folder);
    // An empty size is a real choice, no limit. Only a key never written takes
    // the default.
    choice.retain = saved.retain ? std::move(*saved.retain) : std::string(kCaptureRetainDefault);
    choice.max_age = saved.max_age.value_or(std::string());
    return choice;
}

}  // namespace revenant::ui
