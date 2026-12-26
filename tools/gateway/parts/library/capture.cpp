#include "tools/gateway/parts/library/capture.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <iterator>
#include <utility>

#include "core/capture/limits.h"
#include "models/capture_saved.h"
#include "models/memories.h"
#include "models/recent_recordings.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"
#include "tools/gateway/parts/library/folders.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

[[nodiscard]] std::string first_of(const std::vector<std::string>& texts)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < std::min(texts.size(), kMostProblems); ++i) {
        out.push_back(plain_text(texts[i], kMostPlainSentence));
    }
    return strings(out);
}

// The last `most` of a list as JSON.
template <class T, class Json>
[[nodiscard]] std::string last_of(const std::vector<T>& items, std::size_t most, Json&& json)
{
    std::vector<std::string> out;
    for (std::size_t i = items.size() - std::min(items.size(), most); i < items.size(); ++i) {
        out.push_back(json(items[i]));
    }
    return json_list(out);
}

[[nodiscard]] std::string hit_json(const rpc::CaptureHit& hit)
{
    std::vector<std::string> terms;
    for (const auto& [key, value] : hit.decoded) {
        if (terms.size() == kMostHitTerms) {
            break;
        }
        terms.push_back(JsonObject()
                            .add_string("key", plain_text(key, kMostPlainName))
                            .add_string("value", plain_text(value, kMostPlainName))
                            .str());
    }
    return JsonObject()
        .add_raw("startNs", decimal(hit.start_ns))
        .add_raw("endNs", decimal(hit.end_ns))
        .add_i64("lowHz", hit.freq_lower_hz)
        .add_i64("highHz", hit.freq_upper_hz)
        .add_raw("confidence", level(hit.confidence))
        .add_raw("snrDb", level(hit.snr_db))
        .add_string("family", plain_text(hit.family, kMostPlainName))
        .add_string("decoder", plain_text(hit.decoder, kMostPlainName))
        .add_raw("decoded", json_list(terms))
        .add_string("replayUri", hit.replay_uri)
        .str();
}

// Takes a whole number off the front.
[[nodiscard]] std::optional<std::int64_t> number_after(std::string_view& text,
                                                       std::string_view before)
{
    if (!text.starts_with(before)) {
        return std::nullopt;
    }
    text.remove_prefix(before.size());
    std::int64_t out = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    if (error != std::errc()) {
        return std::nullopt;
    }
    text.remove_prefix(static_cast<std::size_t>(end - text.data()));
    return out;
}

}  // namespace

std::string catalog_json(const rpc::CaptureCatalog& catalog)
{
    const auto segment = [](const rpc::CaptureSegment& s) {
        return JsonObject()
            .add_raw("startNs", decimal(s.start_ns))
            .add_raw("durationNs", decimal(s.duration_ns))
            .add_i64("centerHz", s.center_hz)
            .add_i64("sampleRate", s.sample_rate)
            .add_raw("bytes", decimal_unsigned(s.bytes))
            .add_u64("annotations", s.annotations)
            .str();
    };
    const auto gap = [](const rpc::CaptureGap& g) {
        return JsonObject()
            .add_raw("fromNs", decimal(g.from_ns))
            .add_raw("toNs", decimal(g.to_ns))
            .str();
    };
    return JsonObject()
        .add_raw("segments", last_of(catalog.segments, kMostSegments, segment))
        .add_raw("gaps", last_of(catalog.gaps, kMostSegments, gap))
        .add_bool("truncated", catalog.segments.size() > kMostSegments ||
                                   catalog.gaps.size() > kMostSegments)
        .add_raw("capturedNs", decimal(catalog.captured_ns))
        .add_raw("bytes", decimal_unsigned(catalog.bytes))
        .add_raw("rootBytes", decimal_unsigned(catalog.root_bytes))
        .add_u64("inProgress", catalog.in_progress)
        .add_raw("problems", first_of(catalog.problems))
        .str();
}

std::string search_json(const rpc::CaptureSearchResult& result, std::uint32_t limit)
{
    std::vector<const rpc::CaptureHit*> hits;
    for (const rpc::CaptureHit& hit : result.hits) {
        hits.push_back(&hit);
    }
    std::ranges::stable_sort(hits, std::ranges::greater{}, &rpc::CaptureHit::start_ns);
    hits.resize(std::min<std::size_t>(hits.size(), limit));
    std::vector<std::string> out;
    for (const rpc::CaptureHit* hit : hits) {
        out.push_back(hit_json(*hit));
    }
    return JsonObject()
        .add_raw("hits", json_list(out))
        .add_u64("matched", result.matched)
        .add_raw("skipped", first_of(result.skipped))
        .str();
}

std::string occupancy_json(const std::vector<rpc::CaptureBucket>& buckets)
{
    const auto one = [](const rpc::CaptureBucket& b) {
        return JsonObject()
            .add_raw("startNs", decimal(b.start_ns))
            .add_raw("endNs", decimal(b.end_ns))
            .add_double("occupied", b.occupied)
            .add_double("captured", b.captured)
            .add_u64("hits", b.hits)
            .str();
    };
    return JsonObject()
        .add_raw("buckets", last_of(buckets, static_cast<std::size_t>(kMostBuckets), one))
        .str();
}

// ---- Settings

std::string folder_text(const launch::CaptureChoice& choice)
{
    return text_from(std::filesystem::path(choice.folder)).value_or(std::string());
}

launch::CaptureChoice saved_capture(const webgate::DesktopValueReader& read,
                                    const std::string& default_folder)
{
    const auto text = [&](std::string_view name) {
        auto value = read ? read(ui::kCaptureGroup, name) : std::nullopt;
        return value ? std::optional(ui::memory_detail::trimmed(*value)) : std::nullopt;
    };
    const auto wide = [](const std::string& path) {
        auto made = path_from(path);
        return made ? made->make_preferred().wstring() : std::wstring();
    };
    ui::SavedCapture saved;
    if (const auto on = text(ui::kCaptureEnabledLeaf)) {
        saved.enabled = *on == "true" || *on == "1";
    }
    if (const auto folder = text(ui::kCaptureFolderLeaf)) {
        saved.folder = wide(*folder);
    }
    saved.retain = text(ui::kCaptureRetainLeaf);
    saved.max_age = text(ui::kCaptureMaxAgeLeaf);
    return ui::capture_choice_from(std::move(saved), wide(default_folder));
}

std::string capture_settings_json(const launch::CaptureChoice& choice, bool needs_restart)
{
    const launch::CaptureProblems found = launch::capture_problems(choice);
    JsonObject problems;
    JsonObject out;
    std::string folder = folder_text(choice);
    std::ranges::replace(folder, '/', '\\');
    out.add_bool("on", choice.enabled).add_string("folder", folder);
    if (!found.folder.empty()) {
        problems.add_string("folder", found.folder);
    }
    if (!found.retain.empty()) {
        problems.add_string("retainBytes", found.retain);
    } else {
        const std::uint64_t bytes =
            choice.retain.empty()
                ? 0
                : capture::parse_capture_size(choice.retain, "the size kept").value_or(0);
        out.add_raw("retainBytes", decimal_unsigned(bytes));
    }
    if (!found.max_age.empty()) {
        problems.add_string("maxAgeSeconds", found.max_age);
    } else {
        out.add_double("maxAgeSeconds",
                       choice.max_age.empty()
                           ? 0.0
                           : capture::parse_capture_duration(choice.max_age, "the age kept")
                                 .value_or(0.0));
    }
    return out.add_raw("problems", problems.str()).add_bool("needsRestart", needs_restart).str();
}

std::string retain_text(std::int64_t bytes)
{
    if (bytes <= 0) {
        return {};
    }
    constexpr std::pair<std::int64_t, char> kUnits[] = {{1LL << 40, 'T'}, {1LL << 30, 'G'},
                                                        {1LL << 20, 'M'}, {1LL << 10, 'K'}};
    for (const auto& [size, unit] : kUnits) {
        if (bytes % size == 0) {
            return std::format("{}{}", bytes / size, unit);
        }
    }
    return std::to_string(bytes);
}

std::string age_text(std::int64_t seconds)
{
    if (seconds <= 0) {
        return {};
    }
    constexpr std::pair<std::int64_t, char> kUnits[] = {{86'400, 'd'}, {3600, 'h'}, {60, 'm'}};
    for (const auto& [size, unit] : kUnits) {
        if (seconds % size == 0) {
            return std::format("{}{}", seconds / size, unit);
        }
    }
    return std::format("{}s", seconds);
}

bool captures_differ(const launch::CaptureChoice& a, const launch::CaptureChoice& b)
{
    // One with a problem gives the engine no flags at all.
    const auto on = [](const launch::CaptureChoice& c) {
        return c.enabled && !launch::capture_problems(c).any();
    };
    if (on(a) != on(b)) {
        return true;
    }
    return on(a) && (!ui::same_recording_path(folder_text(a), folder_text(b)) ||
                     a.retain != b.retain || a.max_age != b.max_age);
}

// ---- Replay

std::optional<std::string> replay_root(std::string_view uri)
{
    const std::size_t mark = uri.find('?');
    if (!uri.starts_with("capture://") || mark == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view query = uri.substr(mark);
    const auto from = number_after(query, "?from=");
    const auto to = from ? number_after(query, "&to=") : std::nullopt;
    if (!to || query != "&pace=1" || *from < 0 || *to <= *from ||
        static_cast<double>(*to) > kMostUnixNs) {
        return std::nullopt;
    }
    return std::string(uri.substr(0, mark));
}

bool names_folder(std::string_view root, const std::string& folder)
{
    constexpr std::string_view kScheme = "capture:";
    if (folder.empty() || !root.starts_with(kScheme)) {
        return false;
    }
    auto path = unescaped(root.substr(kScheme.size()));
    if (!path) {
        return false;
    }
    // "///C:/x" is a drive's, "//server/share" a share's.
    if (path->starts_with("///")) {
        path->erase(0, 3);
    }
    std::string wanted = folder;
    while (wanted.size() > 1 && (wanted.ends_with('/') || wanted.ends_with('\\'))) {
        wanted.pop_back();
    }
    return ui::same_recording_path(*path, wanted);
}

}  // namespace revenant::gateway
