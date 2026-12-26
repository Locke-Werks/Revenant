// Which folder the recordings are in, and a recent recording's boxes as a choice.
//
// The client has no setting for the folder: it is where the newest recording on
// the recent list is. The picker's dialog opens there, and revenant-gateway
// lists it, so the rule is one function.
//
// This header holds no Qt; ui/tests links it.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "models/frequency_entry.h"
#include "models/recent_recordings.h"
#include "models/recording_header.h"
#include "models/recording_plan.h"

namespace revenant::ui {

// The members of one entry of settings::kRecentRecordings.
inline constexpr const char* kRecentPathKey = "path";
inline constexpr const char* kRecentCenterKey = "center";
inline constexpr const char* kRecentRateKey = "rate";
inline constexpr const char* kRecentFormatKey = "format";

// The folder a file is in, without a slash at the end unless it is a drive's
// own, or empty for a bare name.
[[nodiscard]] inline std::string recording_folder_of(std::string_view path)
{
    std::string folder = recording_detail::directory_of(path);
    while (folder.size() > 1 && (folder.back() == '/' || folder.back() == '\\') &&
           folder[folder.size() - 2] != ':') {
        folder.pop_back();
    }
    return folder;
}

// The folder of the newest recording whose folder is still there, or nothing.
// The recording itself may be gone.
[[nodiscard]] inline std::optional<std::string> recording_folder(
    const std::vector<RecentRecording>& recent,
    const std::function<bool(const std::string&)>& folder_exists)
{
    for (const RecentRecording& entry : recent) {
        std::string folder = recording_folder_of(entry.path);
        if (!folder.empty() && folder_exists(folder)) {
            return folder;
        }
    }
    return std::nullopt;
}

// The three boxes as they were typed, without spaces around them. The centre
// takes the tuning box's rule, where a bare number under a million is
// megahertz; the rate takes the rate box's, where a bare number is always
// hertz. See frequency_entry.h's BareNumber.
[[nodiscard]] inline RecordingChoice recording_choice_from(std::string_view center,
                                                           std::string_view rate,
                                                           std::string_view format)
{
    const auto hertz = [](std::string_view text, BareNumber bare) -> std::optional<std::int64_t> {
        const auto parsed = parse_frequency(text, bare);
        return parsed ? std::optional(parsed->hertz) : std::nullopt;
    };
    RecordingChoice choice;
    choice.center_typed = !center.empty();
    choice.center_hz = hertz(center, BareNumber::Megahertz);
    choice.rate_typed = !rate.empty();
    choice.rate = hertz(rate, BareNumber::Hertz);
    choice.format = recording_format_from_name(format);
    return choice;
}

}  // namespace revenant::ui
