// The engine's rolling capture: what it holds as JSON, its settings, and the
// addresses that replay it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/launch/engine_command.h"
#include "core/rpc/types.h"
#include "tools/gateway/parts/library/part.h"

namespace revenant::gateway {

inline constexpr std::uint32_t kMostHits = 500;
inline constexpr std::size_t kMostSegments = 2000;
inline constexpr std::int64_t kMostBuckets = 2000;
// Of what was decoded, in one hit. With 500 hits a reply stays under 4 MiB.
inline constexpr std::size_t kMostHitTerms = 16;
// Sentences about files that would not read.
inline constexpr std::size_t kMostProblems = 50;

// The newest kMostSegments and as many gaps, oldest first.
[[nodiscard]] std::string catalog_json(const rpc::CaptureCatalog& catalog);
// The newest `limit`, newest first.
[[nodiscard]] std::string search_json(const rpc::CaptureSearchResult& result, std::uint32_t limit);
[[nodiscard]] std::string occupancy_json(const std::vector<rpc::CaptureBucket>& buckets);

// ---- Settings

// One segment, the engine's default size. Less would keep nothing.
inline constexpr std::int64_t kLeastRetain = 256LL << 20;
inline constexpr std::int64_t kMostRetain = 1LL << 50;
inline constexpr std::int64_t kLeastAge = 60;
inline constexpr std::int64_t kMostAge = 10LL * 365 * 86'400;

[[nodiscard]] std::string capture_settings_json(const launch::CaptureChoice& choice,
                                                bool needs_restart);
// What is saved, by the desktop's rules, without its audio rate.
[[nodiscard]] launch::CaptureChoice saved_capture(const webgate::DesktopValueReader& read,
                                                  const std::string& default_folder);
// The limits as the desktop's fields and the engine's flags spell them. 0 is no
// limit, an empty text.
[[nodiscard]] std::string retain_text(std::int64_t bytes);
[[nodiscard]] std::string age_text(std::int64_t seconds);
// Whether an engine started with one would capture otherwise with the other.
[[nodiscard]] bool captures_differ(const launch::CaptureChoice& a, const launch::CaptureChoice& b);

[[nodiscard]] std::string folder_text(const launch::CaptureChoice& choice);

// ---- Replay

// The part of a replay address that names the capture, or nothing when the rest
// is not what the engine writes: from, to and pace=1, and nothing else.
[[nodiscard]] std::optional<std::string> replay_root(std::string_view uri);
// Whether that part names this folder.
[[nodiscard]] bool names_folder(std::string_view root, const std::string& folder);

}  // namespace revenant::gateway
