// The recordings a client may see and open: the files in the desktop's
// recordings folder, and those on its recent list wherever they are.
//
// The desktop has no setting for the folder. It is where the newest recording
// on the recent list is (ui/models/recording_folder.h), and folders inside it
// are not looked into.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "models/recent_recordings.h"

namespace revenant::gateway {

inline constexpr std::size_t kMostRecordings = 500;
// Directory entries looked at, whatever they are.
inline constexpr std::size_t kMostEntries = 20'000;
inline constexpr std::chrono::seconds kListingTime{30};

struct RecordingItem {
    // Empty exactly when there is a refusal.
    std::string uri;
    std::string name;
    std::uint64_t bytes = 0;
    std::optional<std::int64_t> center_hz;
    std::optional<std::int64_t> rate;
    std::string format;
    std::optional<std::int64_t> duration_ns;
    std::vector<std::string> notes;
    std::string refusal;
};

struct RecordingList {
    std::string folder;  // empty when the desktop has none
    std::vector<RecordingItem> items;   // newest file first
    std::vector<RecordingItem> recent;  // last opened first
    bool truncated = false;
};

// The desktop's list from the text it stores.
[[nodiscard]] std::vector<ui::RecentRecording> recent_from(std::string_view json);

// Reads the disk, for as long as kListingTime. `filter` as the desktop searches
// its memories: every word somewhere in the name, whatever the case.
[[nodiscard]] RecordingList list_recordings(const std::vector<ui::RecentRecording>& recent,
                                            std::string_view filter);

// Whether list_recordings would give this very address now. Nothing in it is
// used as a path except one plain name in a folder that is allowed.
[[nodiscard]] bool lists_recording(const std::vector<ui::RecentRecording>& recent,
                                   std::string_view uri);

[[nodiscard]] std::string recordings_json(const RecordingList& list);

}  // namespace revenant::gateway
