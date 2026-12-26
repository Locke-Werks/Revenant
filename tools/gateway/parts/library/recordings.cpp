#include "tools/gateway/parts/library/recordings.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <system_error>
#include <tuple>
#include <utility>

#include "models/memories.h"
#include "models/recording_folder.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"
#include "tools/gateway/parts/library/folders.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMostNotes = 8;

constexpr std::string_view kMetaEnd = ".sigmf-meta";
constexpr std::string_view kDataEnd = ".sigmf-data";

// A recent recording that is there, and what was typed to open it.
struct Known {
    PlacedFile file;
    const ui::RecentRecording* typed = nullptr;
};

[[nodiscard]] std::vector<Known> still_there(const std::vector<ui::RecentRecording>& recent)
{
    std::vector<Known> out;
    for (const ui::RecentRecording& entry : recent) {
        if (auto file = real_file(entry.path)) {
            out.push_back({std::move(*file), &entry});
        }
    }
    return out;
}

[[nodiscard]] std::optional<std::string> listed_folder(
    const std::vector<ui::RecentRecording>& recent)
{
    const auto folder = ui::recording_folder(
        recent, [](const std::string& path) { return real_folder(path).has_value(); });
    return folder ? real_folder(*folder) : std::nullopt;
}

[[nodiscard]] const ui::RecentRecording* typed_for(const std::vector<Known>& known,
                                                   const std::string& path)
{
    const auto it = std::ranges::find_if(known, [&](const Known& k) {
        return ui::same_recording_path(joined(k.file.folder, k.file.name), path);
    });
    return it == known.end() ? nullptr : it->typed;
}

[[nodiscard]] ui::RecordingChoice choice_of(const ui::RecentRecording* typed)
{
    return typed != nullptr ? ui::recording_choice_from(typed->center_text, typed->rate_text,
                                                        typed->format_text)
                            : ui::RecordingChoice{};
}

// What neither the file states nor the desktop's user has typed, by the names
// openSource takes it under.
[[nodiscard]] std::vector<std::string> missing(const ui::RecordingHeader& header,
                                               const ui::RecordingChoice& choice)
{
    std::vector<std::string> out;
    if (!header.has_center && choice.center_hz.value_or(0) <= 0) {
        out.emplace_back("centerHz");
    }
    if (!header.has_rate && choice.rate.value_or(0) <= 0) {
        out.emplace_back("sampleRate");
    }
    if (header.format == ui::RecordingFormat::Unknown &&
        choice.format == ui::RecordingFormat::Unknown) {
        out.emplace_back("format");
    }
    return out;
}

[[nodiscard]] RecordingItem describe(const PlacedFile& file, const ui::RecentRecording* typed)
{
    const std::string path = joined(file.folder, file.name);
    const ui::RecordingFiles files = files_in(file.folder);
    const ui::RecordingHeader header = ui::read_recording_header(path, files);
    const ui::RecordingChoice choice = choice_of(typed);
    const ui::RecordingPlan plan = ui::plan_recording_open(header, choice);
    RecordingItem out;
    out.name = file.name;
    out.bytes = files.size(header.data_path).value_or(0);
    if (header.has_center || plan.center_hz > 0) {
        out.center_hz = header.has_center ? header.center_hz : plan.center_hz;
    }
    const std::int64_t rate = header.has_rate ? header.rate : plan.rate;
    if (rate > 0) {
        out.rate = rate;
        const double ns =
            static_cast<double>(plan.length_samples) / static_cast<double>(rate) * 1e9;
        if (plan.length_samples > 0 &&
            ns < static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
            out.duration_ns = static_cast<std::int64_t>(ns);
        }
    }
    out.format = ui::recording_format_name(
        plan.format != ui::RecordingFormat::Unknown ? plan.format : header.format);
    out.notes = header.notes;
    if (plan.ready) {
        out.uri = plan.uri;
    } else {
        out.refusal = header.readable() ? plan.blocker : header.refusal;
        if (header.readable()) {
            out.needs = missing(header, choice);
        }
        if (!out.needs.empty()) {
            out.file = ui::file_uri_for_path(path);
        }
    }
    return out;
}

// What the client says goes before what was typed on the desktop, as if it had
// been typed there last.
[[nodiscard]] Answer<std::string> completed(const PlacedFile& file,
                                            const ui::RecentRecording* typed,
                                            const StatedValues& stated)
{
    const ui::RecordingHeader header =
        ui::read_recording_header(joined(file.folder, file.name), files_in(file.folder));
    ui::RecordingChoice choice = choice_of(typed);
    if (stated.center_hz) {
        choice.center_hz = stated.center_hz;
        choice.center_typed = true;
    }
    if (stated.rate) {
        choice.rate = stated.rate;
        choice.rate_typed = true;
    }
    if (!stated.format.empty()) {
        choice.format = ui::recording_format_from_name(stated.format);
        // The desktop offers no choice of format for these, so its plan does
        // not look at one.
        if (header.readable() && header.kind != ui::RecordingKind::Raw &&
            choice.format != header.format) {
            return refuse(code::kRefused,
                          std::format("The recording states {} samples and cannot be read as {}.",
                                      ui::recording_format_name(header.format), stated.format));
        }
    }
    ui::RecordingPlan plan = ui::plan_recording_open(header, choice);
    if (!plan.ready) {
        return refuse(code::kRefused, plain_text(plan.blocker, kMostPlainSentence));
    }
    return std::move(plan.uri);
}

[[nodiscard]] bool name_matches(std::string_view name, std::string_view filter)
{
    const std::string in = ui::fold_case(name);
    const std::string words = ui::fold_case(filter);
    for (std::size_t at = 0; at < words.size();) {
        const std::size_t end = std::min(words.find_first_of(" \t", at), words.size());
        if (!in.contains(words.substr(at, end - at))) {
            return false;
        }
        at = end + 1;
    }
    return true;
}

// By the types the desktop's file dialog offers.
[[nodiscard]] bool named_as_recording(std::string_view name)
{
    if (name.contains(".open.sigmf-")) {
        return false;  // the capture is still writing it
    }
    const std::string extension = ui::recording_extension(name);
    constexpr std::string_view kContainers[] = {"wav", "rf64", "bw64", "sigmf-meta", "sigmf-data"};
    return std::ranges::find(kContainers, extension) != std::end(kContainers) ||
           ui::recording_format_from_name(extension) != ui::RecordingFormat::Unknown;
}

struct Found {
    fs::file_time_type at;
    std::string name;
};

[[nodiscard]] std::vector<Found> files_of(const std::string& folder, std::string_view filter,
                                          bool& truncated)
{
    std::vector<Found> out;
    const auto path = path_from(folder);
    if (!path) {
        return out;
    }
    std::error_code error;
    std::size_t seen = 0;
    for (fs::directory_iterator it(*path, error), end; !error && it != end; it.increment(error)) {
        if (++seen > kMostEntries) {
            truncated = true;
            break;
        }
        const auto name = text_from(it->path().filename());
        std::error_code unread;
        if (!name || !plain_name(*name) || !named_as_recording(*name) ||
            !name_matches(*name, filter) ||
            it->symlink_status(unread).type() != fs::file_type::regular) {
            continue;
        }
        // One of the pair is enough.
        if (name->ends_with(kDataEnd)) {
            const std::string meta =
                name->substr(0, name->size() - kDataEnd.size()) + std::string(kMetaEnd);
            const auto beside = path_from(joined(folder, meta));
            if (beside && fs::is_regular_file(*beside, unread)) {
                continue;
            }
        }
        const auto at = it->last_write_time(unread);
        out.push_back({unread ? fs::file_time_type::min() : at, *name});
    }
    std::ranges::sort(out, [](const Found& a, const Found& b) {
        return std::tie(b.at, a.name) < std::tie(a.at, b.name);
    });
    if (out.size() > kMostRecordings) {
        out.resize(kMostRecordings);
        truncated = true;
    }
    return out;
}

[[nodiscard]] std::string item_json(const RecordingItem& item)
{
    JsonObject out;
    if (!item.uri.empty()) {
        out.add_string("uri", item.uri);
    }
    out.add_string("name", item.name).add_raw("bytes", decimal_unsigned(item.bytes));
    if (item.center_hz) {
        out.add_i64("centerHz", *item.center_hz);
    }
    if (item.rate) {
        out.add_i64("sampleRate", *item.rate);
    }
    if (!item.format.empty()) {
        out.add_string("format", item.format);
    }
    if (item.duration_ns) {
        out.add_raw("durationNs", decimal(*item.duration_ns));
    }
    std::vector<std::string> notes;
    for (std::size_t i = 0; i < std::min(item.notes.size(), kMostNotes); ++i) {
        notes.push_back(plain_text(item.notes[i], kMostPlainSentence));
    }
    out.add_raw("notes", strings(notes));
    if (!item.refusal.empty()) {
        out.add_string("refusal", plain_text(item.refusal, kMostPlainSentence));
    }
    if (!item.needs.empty()) {
        out.add_raw("needs", strings(item.needs)).add_string("file", item.file);
    }
    return out.str();
}

[[nodiscard]] std::string items_json(const std::vector<RecordingItem>& items)
{
    std::vector<std::string> out;
    for (const RecordingItem& item : items) {
        out.push_back(item_json(item));
    }
    return json_list(out);
}

}  // namespace

std::vector<ui::RecentRecording> recent_from(std::string_view json)
{
    std::vector<ui::RecentRecording> out;
    const auto wrapped = as_args(R"({"items":)" + std::string(json) + "}");
    const auto entries = wrapped ? objects_arg(*wrapped, "items") : std::nullopt;
    if (!entries) {
        return out;
    }
    for (const Command& entry : *entries) {
        const auto text = [&](const char* key) {
            return entry.get_string(key).value_or(std::string());
        };
        ui::RecentRecording row{text(ui::kRecentPathKey), text(ui::kRecentCenterKey),
                                text(ui::kRecentRateKey), text(ui::kRecentFormatKey)};
        if (!row.path.empty() && out.size() < ui::kRecentRecordingsKept) {
            out.push_back(std::move(row));
        }
    }
    return out;
}

RecordingList list_recordings(const std::vector<ui::RecentRecording>& recent,
                              std::string_view filter)
{
    const auto until = std::chrono::steady_clock::now() + kListingTime;
    const std::vector<Known> known = still_there(recent);
    RecordingList out;
    for (const Known& one : known) {
        if (name_matches(one.file.name, filter)) {
            out.recent.push_back(describe(one.file, one.typed));
        }
    }
    const auto folder = listed_folder(recent);
    if (!folder) {
        return out;
    }
    out.folder = *folder;
    for (const Found& found : files_of(*folder, filter, out.truncated)) {
        if (std::chrono::steady_clock::now() > until) {
            out.truncated = true;
            break;
        }
        const PlacedFile file{*folder, found.name};
        out.items.push_back(describe(file, typed_for(known, joined(*folder, found.name))));
    }
    return out;
}

namespace {

// Whether `is_it` takes a recording that may be seen and has the name in `uri`.
// It is given the file and what was typed for it, and holds the whole address
// against its own.
template <class IsIt>
[[nodiscard]] bool find_recording(const std::vector<ui::RecentRecording>& recent,
                                  std::string_view uri, IsIt&& is_it)
{
    const std::string_view path = uri.substr(0, uri.find('?'));
    const auto name = unescaped(path.substr(path.rfind('/') + 1));
    if (!name || !plain_name(*name)) {
        return false;
    }
    // Only those that could be it: each look at a drive that is not there may
    // take seconds. A short name says nothing about the real one.
    std::vector<ui::RecentRecording> likely;
    std::ranges::copy_if(recent, std::back_inserter(likely), [&](const ui::RecentRecording& r) {
        return r.path.contains('~') ||
               ui::same_recording_path(ui::recording_detail::base_name(r.path), *name);
    });
    const std::vector<Known> known = still_there(likely);
    if (std::ranges::any_of(known,
                            [&](const Known& one) { return is_it(one.file, one.typed); })) {
        return true;
    }
    const auto folder = listed_folder(recent);
    if (!folder) {
        return false;
    }
    const std::string asked = joined(*folder, *name);
    const auto file = real_file(asked);
    if (!file || !ui::same_recording_path(file->folder, *folder) || !named_as_recording(file->name)) {
        return false;
    }
    return is_it(*file, typed_for(known, asked));
}

}  // namespace

bool lists_recording(const std::vector<ui::RecentRecording>& recent, std::string_view uri)
{
    return find_recording(recent, uri,
                          [&](const PlacedFile& file, const ui::RecentRecording* typed) {
                              return describe(file, typed).uri == uri;
                          });
}

std::optional<Answer<std::string>> completed_address(
    const std::vector<ui::RecentRecording>& recent, std::string_view file,
    const StatedValues& stated)
{
    std::optional<Answer<std::string>> out;
    static_cast<void>(find_recording(
        recent, file, [&](const PlacedFile& found, const ui::RecentRecording* typed) {
            if (ui::file_uri_for_path(joined(found.folder, found.name)) != file) {
                return false;
            }
            out = completed(found, typed, stated);
            return true;
        }));
    return out;
}

std::string recordings_json(const RecordingList& list)
{
    JsonObject out;
    if (!list.folder.empty()) {
        std::string shown = list.folder;
        std::ranges::replace(shown, '/', '\\');
        out.add_string("folder", shown);
    }
    return out.add_raw("items", items_json(list.items))
        .add_raw("recent", items_json(list.recent))
        .add_bool("truncated", list.truncated)
        .str();
}

}  // namespace revenant::gateway
