#include "tools/gateway/parts/memories/wire.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <utility>

#include "tools/gateway/commands.h"
#include "tools/gateway/crypto.h"
#include "tools/gateway/events.h"

namespace revenant::gateway {

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr double kEdge = 100e6;

constexpr Argument kItem[] = {
    {"id", Kind::Decimal, kOptional, 1.0, 9007199254740992.0},
    {"name", Kind::Label, kOptional, 0.0, static_cast<double>(kMostMemoryName)},
    {"hz", Kind::Whole, true, 1.0, kHz},
    {"mode", Kind::Mode},
    {"lowHz", Kind::Whole, kOptional, -kEdge, kEdge},
    {"highHz", Kind::Whole, kOptional, -kEdge, kEdge},
    {"tags", Kind::List, kOptional, 0.0, static_cast<double>(kMostTags)},
    {"notes", Kind::Label, kOptional, 0.0, static_cast<double>(kMostMemoryNotes)},
    {"group", Kind::Label, kOptional, 0.0, static_cast<double>(kMostMemoryName)},
    {"notch", Kind::Any, kOptional},
    {"createdNs", Kind::Decimal, kOptional, 0.0, kMostUnixNs},
    {"usedNs", Kind::Decimal, kOptional, 0.0, kMostUnixNs},
    {"scanLists", Kind::List, kOptional, 0.0, 64.0},
};
constexpr Argument kNotchSetup[] = {
    {"autoNotch", Kind::Flag},
    {"notches", Kind::List, true, 0.0, static_cast<double>(ui::kPresetNotches)},
};
constexpr Argument kOneNotch[] = {
    {"offsetHz", Kind::Whole, true, -static_cast<double>(ui::kNotchOffsetMaxHz),
     static_cast<double>(ui::kNotchOffsetMaxHz)},
    {"widthHz", Kind::Whole, true, static_cast<double>(ui::kNotchWidthMinHz),
     static_cast<double>(ui::kNotchWidthMaxHz)},
    {"depthDb", Kind::Number, true, ui::kNotchDepthMinDb, ui::kNotchDepthMaxDb},
    {"on", Kind::Flag},
};
constexpr Argument kPlace[] = {
    {"name", Kind::Text, true, 0.0, static_cast<double>(kMostMemoryName)},
    {"position", Kind::Whole, true, 0.0, 1e6},
};

// Text that the file and the panel can hold. A note may have lines.
[[nodiscard]] bool plain(std::string_view text, bool lines = false)
{
    return ui::import_detail::valid_utf8(text) && std::ranges::none_of(text, [&](char c) {
        const bool control = static_cast<unsigned char>(c) < 0x20 || c == 0x7F;
        return control && !(lines && (c == '\n' || c == '\r' || c == '\t'));
    });
}

[[nodiscard]] Answer<ui::NotchSetup> read_notch(const Command& notch)
{
    if (auto wrong = check_all(notch, kNotchSetup)) {
        return std::unexpected(std::move(*wrong));
    }
    ui::NotchSetup out;
    out.auto_notch = *notch.get_bool("autoNotch");
    const auto entries = objects_arg(notch, "notches");
    if (!entries) {
        return std::unexpected(bad("a notch must be an object."));
    }
    for (std::size_t i = 0; i < entries->size(); ++i) {
        const Command& entry = (*entries)[i];
        if (auto wrong = check_all(entry, kOneNotch)) {
            return std::unexpected(std::move(*wrong));
        }
        out.notches[i] = {*entry.get_bool("on"), *entry.get_i64("offsetHz"),
                          *entry.get_double("depthDb"), *entry.get_i64("widthHz")};
    }
    return out;
}

// The start of a text that may be of any length, whole characters only.
[[nodiscard]] std::string shortened(std::string_view text)
{
    constexpr std::size_t kMost = 200;
    if (text.size() <= kMost) {
        return std::string(text);
    }
    std::size_t end = kMost;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
        --end;
    }
    return std::string(text.substr(0, end)) + "...";
}

void add_time(JsonObject& out, std::string_view key, std::int64_t seconds)
{
    // A year past 2262 does not fit in nanoseconds, and no memory is from then.
    if (seconds > 0 && seconds <= INT64_MAX / kSecond) {
        out.add_raw(key, decimal(seconds * kSecond));
    }
}

[[nodiscard]] std::string notch_json(const ui::NotchSetup& setup)
{
    std::vector<std::string> notches;
    for (const ui::NotchPreset& n : setup.notches) {
        if (n == ui::NotchPreset{}) {
            continue;
        }
        notches.push_back(JsonObject()
                              .add_i64("offsetHz", n.hz)
                              .add_i64("widthHz", n.width_hz)
                              .add_double("depthDb", n.depth_db)
                              .add_bool("on", n.enabled)
                              .str());
    }
    return JsonObject()
        .add_bool("autoNotch", setup.auto_notch)
        .add_raw("notches", json_list(notches))
        .str();
}

[[nodiscard]] std::string places_json(const std::vector<ListPlace>& places)
{
    std::vector<std::string> out;
    for (const ListPlace& place : places) {
        out.push_back(JsonObject()
                          .add_string("name", place.name)
                          .add_u64("position", place.position)
                          .str());
    }
    return json_list(out);
}

[[nodiscard]] std::string scan_list_json(const ui::ScanList& list)
{
    JsonObject out;
    out.add_string("name", list.name);
    if (list.kind == ui::ScanList::Kind::Memories) {
        std::vector<std::string> ids;
        for (const std::uint64_t id : list.members) {
            ids.push_back(decimal_unsigned(id));
        }
        return out.add_string("kind", "memories").add_raw("ids", json_list(ids)).str();
    }
    out.add_string("kind", "range")
        .add_i64("lowHz", list.low_hz)
        .add_i64("highHz", list.high_hz)
        .add_i64("stepHz", list.step_hz);
    if (!list.mode.empty()) {
        out.add_string("mode", list.mode);
    }
    return out.str();
}

[[nodiscard]] std::string problems_json(const std::vector<ui::SkippedLine>& skipped)
{
    std::vector<std::string> out;
    for (const ui::SkippedLine& line : skipped) {
        if (out.size() == kMostPreviewed) {
            break;
        }
        JsonObject one;
        if (line.line > 0) {
            one.add_u64("line", line.line);
        }
        out.push_back(one.add_string("what", shortened(line.what))
                          .add_string("reason", shortened(line.reason))
                          .str());
    }
    return json_list(out);
}

}  // namespace

void MemoryItem::apply_to(ui::Memory& stored) const
{
    // A filter belongs to the mode it was set for.
    if (has_edges || stored.mode != memory.mode) {
        stored.passband_low = memory.passband_low;
        stored.passband_high = memory.passband_high;
    }
    stored.freq_hz = memory.freq_hz;
    stored.mode = memory.mode;
    if (has_name) {
        stored.name = memory.name;
    }
    if (has_tags) {
        stored.tags = memory.tags;
    }
    if (has_notes) {
        stored.notes = memory.notes;
    }
    if (has_group) {
        stored.group = memory.group;
    }
    if (has_notch) {
        stored.notch_setup = memory.notch_setup;
    }
    stored.used = used.value_or(stored.used);
}

Answer<MemoryItem> read_memory_item(const Command& item)
{
    if (auto wrong = check_all(item, kItem)) {
        return std::unexpected(std::move(*wrong));
    }
    MemoryItem out;
    out.id = static_cast<std::uint64_t>(decimal_arg(item, "id").value_or(0));
    out.memory.freq_hz = *item.get_i64("hz");
    out.memory.mode = *item.get_string("mode");
    out.has_edges = given(item, "lowHz");
    if (out.has_edges != given(item, "highHz")) {
        return std::unexpected(bad("lowHz and highHz go together."));
    }
    const std::int64_t low = item.get_i64("lowHz").value_or(0);
    const std::int64_t high = item.get_i64("highHz").value_or(0);
    if (low >= high && (low != 0 || high != 0)) {
        return std::unexpected(bad("lowHz must be below highHz, or both 0 for the mode's own."));
    }
    out.memory.passband_low = static_cast<std::int32_t>(low);
    out.memory.passband_high = static_cast<std::int32_t>(high);

    const auto text = [&](std::string_view key, bool& has, std::string& into, bool lines) {
        has = given(item, key);
        into = item.get_string(key).value_or("");
        return plain(into, lines);
    };
    if (!text("name", out.has_name, out.memory.name, false) ||
        !text("group", out.has_group, out.memory.group, false) ||
        !text("notes", out.has_notes, out.memory.notes, true)) {
        return std::unexpected(bad("name, group and notes must be plain text."));
    }
    out.memory.name = ui::memory_detail::trimmed(out.memory.name);
    out.memory.group = ui::memory_detail::trimmed(out.memory.group);

    out.has_tags = given(item, "tags");
    if (out.has_tags) {
        const auto tags = texts_arg(item, "tags");
        if (!tags || std::ranges::any_of(*tags, [](const std::string& tag) {
                return tag.size() > kMostTagBytes || !plain(tag);
            })) {
            return std::unexpected(
                bad(std::format("tags must be plain texts of at most {} bytes.", kMostTagBytes)));
        }
        out.memory.tags = ui::normalise_tags(*tags);
    }

    // Here null says something: no notches of its own.
    out.has_notch = value_of(item, "notch").has_value();
    if (given(item, "notch")) {
        const auto notch = object_arg(item, "notch");
        if (!notch) {
            return std::unexpected(bad("notch must be an object or null."));
        }
        const auto setup = read_notch(*notch);
        if (!setup) {
            return std::unexpected(setup.error());
        }
        out.memory.notch_setup = *setup;
    }

    if (const auto ns = decimal_arg(item, "createdNs")) {
        out.created = *ns / kSecond;
    }
    if (const auto ns = decimal_arg(item, "usedNs")) {
        out.used = *ns / kSecond;
    }
    if (given(item, "scanLists")) {
        const auto places = objects_arg(item, "scanLists");
        if (!places) {
            return std::unexpected(bad("scanLists must be a list of objects."));
        }
        out.removed = true;
        for (const Command& place : *places) {
            if (auto wrong = check_all(place, kPlace)) {
                return std::unexpected(std::move(*wrong));
            }
            out.lists.push_back({*place.get_string("name"),
                                 static_cast<std::size_t>(*place.get_i64("position"))});
        }
    }
    return out;
}

bool MemoryItem::changes(const ui::Memory& held) const
{
    if (!removed) {
        return !created || *created == held.created;
    }
    // This one is whole, so without a time it never had one. Two made within a
    // second, as by an import, have the same: their names and frequencies tell
    // them apart, because neither an import nor a save adds a pair twice.
    return created.value_or(0) == held.created && memory.freq_hz == held.freq_hz &&
           ui::fold_case(memory.name) == ui::fold_case(ui::memory_detail::trimmed(held.name));
}

std::optional<std::vector<std::uint64_t>> memory_ids(const Command& command)
{
    const auto texts = texts_arg(command, "ids");
    if (!texts) {
        return std::nullopt;
    }
    std::vector<std::uint64_t> out;
    for (const std::string& text : *texts) {
        std::uint64_t id = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
        if (error != std::errc() || end != text.data() + text.size() || id == 0) {
            return std::nullopt;
        }
        out.push_back(id);
    }
    return out;
}

std::string beyond_bounds(const ui::Memory& memory)
{
    if (memory.freq_hz <= 0 || memory.freq_hz > kMaxHz) {
        return "the frequency is out of range";
    }
    if (!mode_from(memory.mode)) {
        return "the mode " + shortened(memory.mode) + " is not one the engine has";
    }
    if (memory.passband_low > memory.passband_high) {
        return "the filter ends below where it starts";
    }
    if (memory.name.size() > kMostMemoryName || memory.group.size() > kMostMemoryName ||
        memory.notes.size() > kMostMemoryNotes || memory.tags.size() > kMostTags ||
        std::ranges::any_of(memory.tags,
                            [](const std::string& tag) { return tag.size() > kMostTagBytes; })) {
        return "a text in it is too long";
    }
    if (!plain(memory.name) || !plain(memory.group) || !plain(memory.notes, true) ||
        !std::ranges::all_of(memory.tags, [](const std::string& tag) { return plain(tag); })) {
        return "a text in it is not plain text";
    }
    return {};
}

std::string memory_json(const ui::Memory& memory, const std::vector<ListPlace>* lists)
{
    JsonObject out;
    if (memory.id != 0) {
        out.add_raw("id", decimal_unsigned(memory.id));
    }
    out.add_string("name", memory.name)
        .add_i64("hz", memory.freq_hz)
        .add_string("mode", memory.mode)
        .add_i64("lowHz", memory.passband_low)
        .add_i64("highHz", memory.passband_high)
        .add_raw("tags", strings(memory.tags))
        .add_string("notes", memory.notes)
        .add_string("group", memory.group);
    if (memory.notch_setup) {
        out.add_raw("notch", notch_json(*memory.notch_setup));
    }
    add_time(out, "createdNs", memory.created);
    add_time(out, "usedNs", memory.used);
    if (lists != nullptr) {
        out.add_raw("scanLists", places_json(*lists));
    }
    return out.str();
}

std::string memory_list_json(const MemoryList& list)
{
    std::vector<std::string> items;
    for (const ui::Memory& memory : list.book.memories) {
        items.push_back(memory_json(memory));
    }
    std::vector<std::string> scans;
    for (const ui::ScanList& scan : list.book.scan_lists) {
        scans.push_back(scan_list_json(scan));
    }
    std::vector<std::string> presets;
    for (const ui::BandPreset& preset : list.book.band_presets) {
        JsonObject one;
        one.add_string("key", preset.key)
            .add_i64("lowHz", preset.passband_low)
            .add_i64("highHz", preset.passband_high)
            .add_raw("notch", notch_json(preset.setup));
        add_time(one, "updatedNs", preset.updated);
        presets.push_back(one.str());
    }
    JsonObject out;
    out.add_string("revision", list.revision)
        .add_raw("items", json_list(items))
        .add_raw("scanLists", json_list(scans))
        .add_raw("presets", json_list(presets))
        .add_string("path", list.path)
        .add_bool("writable", list.writable);
    if (!list.fault.empty()) {
        out.add_string("fault", list.fault);
    }
    if (list.unreadable > 0) {
        out.add_u64("unreadable", list.unreadable);
    }
    if (list.overwritten) {
        JsonObject over;
        add_time(over, "atNs", *list.overwritten);
        if (!list.copy.empty()) {
            over.add_string("copy", list.copy);
        }
        out.add_raw("overwritten", over.str());
    }
    return out.str();
}

std::string memory_saved_json(std::string_view revision, const ui::Memory& memory)
{
    return JsonObject().add_string("revision", revision).add_raw("item", memory_json(memory)).str();
}

std::string memories_deleted_json(std::string_view revision,
                                  const std::vector<RemovedMemory>& removed)
{
    std::vector<std::string> items;
    for (const RemovedMemory& one : removed) {
        items.push_back(memory_json(one.memory, &one.lists));
    }
    return JsonObject().add_string("revision", revision).add_raw("items", json_list(items)).str();
}

std::string memories_imported_json(std::string_view revision, const ImportedMemories& imported)
{
    std::vector<std::string> preview;
    std::size_t bytes = 0;
    for (const ui::Memory& memory : imported.added) {
        std::string one = memory_json(memory);
        bytes += one.size();
        if (preview.size() == kMostPreviewed || bytes > kMostMemoryReply / 3) {
            break;
        }
        preview.push_back(std::move(one));
    }
    return JsonObject()
        .add_string("revision", revision)
        .add_string("format", imported.format)
        .add_u64("added", imported.added.size())
        .add_u64("skipped", imported.skipped.size())
        .add_raw("problems", problems_json(imported.skipped))
        .add_raw("preview", json_list(preview))
        .str();
}

std::string memories_exported_json(std::string_view name, std::string_view data,
                                   const std::vector<ui::SkippedLine>& skipped)
{
    const ByteView bytes(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    return JsonObject()
        .add_string("name", name)
        .add_string("data", base64(bytes))
        .add_u64("skipped", skipped.size())
        .add_raw("problems", problems_json(skipped))
        .str();
}

std::string memories_event(std::string_view revision)
{
    return event("memories", JsonObject().add_string("revision", revision));
}

}  // namespace revenant::gateway
