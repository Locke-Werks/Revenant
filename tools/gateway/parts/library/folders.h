// Paths a client had a hand in, and whether they stay inside a folder the
// desktop has allowed.
//
// A path is compared before the disk is touched: only opening one on another
// computer's share would already send that computer this user's credentials.
// Paths are UTF-8 with forward slashes, as the desktop's recordings code has
// them.

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "models/recording_header.h"

namespace revenant::gateway {

// Nothing for text that is not UTF-8, and for a name that has no UTF-8.
[[nodiscard]] std::optional<std::filesystem::path> path_from(std::string_view text);
[[nodiscard]] std::optional<std::string> text_from(const std::filesystem::path& path);

// Whether this is one name in a folder and nothing more: no separator, stream,
// wildcard, device, `..`, or ending Windows drops.
[[nodiscard]] bool plain_name(std::string_view name);

[[nodiscard]] std::string joined(std::string_view folder, std::string_view name);

// A folder that is there, under its one real name: short names, links and
// mapped drives resolved.
[[nodiscard]] std::optional<std::string> real_folder(const std::string& folder);

// A file that is there and no link, as its real folder and its name.
struct PlacedFile {
    std::string folder;
    std::string name;
};
[[nodiscard]] std::optional<PlacedFile> real_file(const std::string& path);

// The disk, with nothing on it but the files that are in `folder` itself, which
// is a real_folder(). What a sidecar names elsewhere is not there.
[[nodiscard]] ui::RecordingFiles files_in(std::string folder);

// `path` when it is `root` or below it, by its text and then on the disk, as
// far as it exists. Spelled as `root` is.
[[nodiscard]] std::optional<std::string> path_below(const std::string& root,
                                                    std::string_view path);

// Percent escapes undone, or nothing when one is no escape.
[[nodiscard]] std::optional<std::string> unescaped(std::string_view text);

}  // namespace revenant::gateway
