#include "models/memory_file.h"

#include <algorithm>
#include <format>
#include <functional>
#include <initializer_list>
#include <map>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>

namespace revenant::ui {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view kPendingKey = "bookmarks_pending";
constexpr std::string_view kSharedKey = "shared";

class Handle {
public:
    explicit Handle(HANDLE handle) : handle_(handle) {}
    ~Handle()
    {
        if (*this) {
            CloseHandle(handle_);
        }
    }
    Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE)) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle& operator=(Handle&&) = delete;

    explicit operator bool() const { return handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

// The number and not Windows' sentence, which is in the system's language and
// code page. What a person can do something about is said in words.
[[nodiscard]] std::string windows_says(DWORD code)
{
    switch (code) {
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return "the disk is full";
    case ERROR_WRITE_PROTECT:
        return "the disk is write-protected";
    case ERROR_ACCESS_DENIED:
        return "access is denied";
    default:
        return std::format("Windows error {}", code);
    }
}

[[nodiscard]] bool in_use(DWORD code)
{
    return code == ERROR_SHARING_VIOLATION || code == ERROR_ACCESS_DENIED ||
           code == ERROR_DELETE_PENDING || code == ERROR_LOCK_VIOLATION;
}

// The file itself where the path is a link to it, so that a rename replaces the
// file in the folder the operator keeps it in and not the link.
[[nodiscard]] std::filesystem::path followed(const std::filesystem::path& path)
{
    std::error_code ec;
    if (!std::filesystem::is_symlink(path, ec) || ec) {
        return path;
    }
    std::filesystem::path real = std::filesystem::weakly_canonical(path, ec);
    return ec ? path : real;
}

[[nodiscard]] std::filesystem::path beside(const std::filesystem::path& path, std::wstring_view end)
{
    std::filesystem::path out = path;
    out += end;
    return out;
}

// Runs `attempt` until it answers ERROR_SUCCESS, a code that waiting does not
// mend, or the time is up. Its last answer.
[[nodiscard]] DWORD insist(Clock::time_point until, const std::function<DWORD()>& attempt)
{
    while (true) {
        const DWORD code = attempt();
        if (code == ERROR_SUCCESS || !in_use(code) || Clock::now() >= until) {
            return code;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

[[nodiscard]] std::expected<Handle, DWORD> take_lock(const std::filesystem::path& file,
                                                     Clock::time_point until)
{
    const std::filesystem::path path = beside(file, L".lock");
    HANDLE lock = INVALID_HANDLE_VALUE;
    const DWORD code = insist(until, [&]() -> DWORD {
        lock = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        return lock == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    });
    if (code != ERROR_SUCCESS) {
        return std::unexpected(code);
    }
    return Handle(lock);
}

[[nodiscard]] DWORD announce(const MemoryWriteHook& hook, MemoryWriteStep step)
{
    return hook ? static_cast<DWORD>(hook(step)) : ERROR_SUCCESS;
}

[[nodiscard]] DWORD write_whole(const std::filesystem::path& path, std::string_view text,
                                const MemoryWriteHook& hook, MemoryWriteStep half)
{
    const Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        return GetLastError();
    }
    const auto put = [&](std::string_view some) -> DWORD {
        while (!some.empty()) {
            const auto part = static_cast<DWORD>(std::min<std::size_t>(some.size(), 1U << 20));
            DWORD done = 0;
            if (!WriteFile(file.get(), some.data(), part, &done, nullptr)) {
                return GetLastError();
            }
            some.remove_prefix(done);
        }
        return ERROR_SUCCESS;
    };
    if (const DWORD code = put(text.substr(0, text.size() / 2)); code != ERROR_SUCCESS) {
        return code;
    }
    if (const DWORD code = announce(hook, half); code != ERROR_SUCCESS) {
        return code;
    }
    if (const DWORD code = put(text.substr(text.size() / 2)); code != ERROR_SUCCESS) {
        return code;
    }
    // The rename must not reach the disk before what it names does.
    return FlushFileBuffers(file.get()) ? ERROR_SUCCESS : GetLastError();
}

[[nodiscard]] DWORD renamed(const std::filesystem::path& from, const std::filesystem::path& to,
                            Clock::time_point until)
{
    return insist(until, [&]() -> DWORD {
        return MoveFileExW(from.c_str(), to.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                   ? ERROR_SUCCESS
                   : GetLastError();
    });
}

[[nodiscard]] bool there(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

void discard(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

[[nodiscard]] std::filesystem::path sibling(const std::filesystem::path& path,
                                            std::wstring_view what)
{
    std::filesystem::path name = path.stem();
    name += what;
    name += path.extension();
    return path.parent_path() / name;
}

// ---- Copies -----------------------------------------------------------------

// One copy on its way. A copy that is already there steps aside under another
// name until the file itself has been replaced, and comes back if it is not.
struct Copy {
    std::filesystem::path path;
    [[nodiscard]] std::filesystem::path fresh() const { return beside(path, L".new"); }
    [[nodiscard]] std::filesystem::path aside() const { return beside(path, L".old"); }

    void take_back() const
    {
        if (there(aside())) {
            (void)renamed(aside(), path, Clock::now() + std::chrono::milliseconds(200));
        } else {
            discard(path);
        }
    }
};

// The content of a copy: the file's bytes with the mark put in at the front.
[[nodiscard]] std::string copy_of(const MemoryFile& file, const std::string& text)
{
    const std::size_t open = text.find('{');
    if (!file.older_writer || open == std::string::npos) {
        return text;
    }
    return text.substr(0, open + 1) + std::format("\"{}\": true,", kSharedKey) +
           text.substr(open + 1);
}

// Puts right what a writer that was killed has left. The lock is held.
void tidy(const std::filesystem::path& file, const MemoryFileText& current)
{
    discard(beside(file, L".new"));
    for (const Copy& copy : {Copy{before_gateway_path(file)}, Copy{before_import_path(file)}}) {
        discard(copy.fresh());
        if (!there(copy.aside())) {
            continue;
        }
        // Whether the write the new copy was made for has happened. It has not
        // if the file is still what the copy is of.
        const auto held = read_memory_text(copy.path);
        const auto parsed = parse_memory_file(current);
        if (held && !held->exists) {
            copy.take_back();
        } else if (held && parsed) {
            if (held->text == copy_of(*parsed, current.text)) {
                copy.take_back();
            } else {
                discard(copy.aside());
            }
        }
    }
}

// ---- The document ---------------------------------------------------------

// `old` with the members this version writes taken from `fresh`: one that is
// not in `fresh` goes, and one that is not `known` stays.
[[nodiscard]] json::Value overlaid(const json::Value& old, const json::Value& fresh,
                                   std::initializer_list<std::string_view> known)
{
    json::Value out = json::object();
    for (const json::Member& member : old.members) {
        if (std::ranges::find(known, std::string_view(member.key)) == known.end()) {
            out.members.push_back(member);
        } else if (const json::Value* value = fresh.find(member.key);
                   value != nullptr && out.find(member.key) == nullptr) {
            out.set(member.key, *value);
        }
    }
    for (const json::Member& member : fresh.members) {
        if (out.find(member.key) == nullptr) {
            out.members.push_back(member);
        }
    }
    return out;
}

[[nodiscard]] const std::vector<json::Value>& items_of(const json::Value& root,
                                                       std::string_view key)
{
    static const std::vector<json::Value> none;
    const json::Value* list = root.find(key);
    return list != nullptr && list->is_array() ? list->items : none;
}

[[nodiscard]] json::Value memories_onto(const json::Value& old_root, const MemoryBook& old_book,
                                        const MemoryBook& book)
{
    // Which entry each memory of old_book was read from. memory_book_from_json
    // takes the entries in order, those that got a new id last.
    std::vector<const json::Value*> sources;
    std::vector<const json::Value*> renumbered;
    std::vector<const json::Value*> unread;
    std::unordered_set<std::uint64_t> seen;
    for (const json::Value& item : items_of(old_root, "memories")) {
        const auto memory = memory_from_json(item);
        if (!memory) {
            unread.push_back(&item);
        } else if (memory->id == 0 || !seen.insert(memory->id).second) {
            renumbered.push_back(&item);
        } else {
            sources.push_back(&item);
        }
    }
    const std::size_t as_written = sources.size();
    sources.insert(sources.end(), renumbered.begin(), renumbered.end());

    std::unordered_map<std::uint64_t, std::size_t> place;
    for (std::size_t i = 0; i < old_book.memories.size() && i < sources.size(); ++i) {
        place.emplace(old_book.memories[i].id, i);
    }

    json::Value out = json::array();
    for (const Memory& memory : book.memories) {
        json::Value fresh = memory_to_json(memory);
        const auto it = place.find(memory.id);
        if (it == place.end()) {
            out.items.push_back(std::move(fresh));
            continue;
        }
        const json::Value& source = *sources[it->second];
        // An entry nobody changed stays to the letter, a member with a value
        // that this version could not read included.
        if (it->second < as_written &&
            json::write(memory_to_json(old_book.memories[it->second]), 0) ==
                json::write(fresh, 0)) {
            out.items.push_back(source);
            continue;
        }
        out.items.push_back(overlaid(source, fresh,
                                     {"id", "name", "hz", "mode", "low", "high", "notch", "tags",
                                      "notes", "group", "created", "used"}));
    }
    for (const json::Value* item : unread) {
        out.items.push_back(*item);
    }
    return out;
}

[[nodiscard]] json::Value scan_lists_onto(const json::Value& old_root, const MemoryBook& book)
{
    // Scan lists have no id. Two of one name are told apart by their order.
    using Key = std::pair<std::string, ScanList::Kind>;
    std::map<Key, std::vector<const json::Value*>> sources;
    std::vector<const json::Value*> unread;
    for (const json::Value& item : items_of(old_root, "scan_lists")) {
        if (const auto list = scan_list_from_json(item)) {
            sources[{list->name, list->kind}].push_back(&item);
        } else {
            unread.push_back(&item);
        }
    }
    json::Value out = json::array();
    std::map<Key, std::size_t> used;
    for (const ScanList& list : book.scan_lists) {
        const Key key{list.name, list.kind};
        const std::size_t nth = used[key]++;
        json::Value fresh = scan_list_to_json(list);
        const auto it = sources.find(key);
        out.items.push_back(it == sources.end() || nth >= it->second.size()
                                ? std::move(fresh)
                                : overlaid(*it->second[nth], fresh,
                                           {"name", "kind", "members", "low", "high", "step",
                                            "mode"}));
    }
    for (const json::Value* item : unread) {
        out.items.push_back(*item);
    }
    return out;
}

[[nodiscard]] json::Value presets_onto(const json::Value& old_root, const json::Value& fresh_root)
{
    std::unordered_map<std::string, const json::Value*> sources;
    std::vector<const json::Value*> unread;
    for (const json::Value& item : items_of(old_root, "band_presets")) {
        const auto preset = band_preset_from_json(item);
        if (!preset || !sources.emplace(preset->key, &item).second) {
            unread.push_back(&item);
        }
    }
    json::Value out = json::array();
    for (const json::Value& fresh : items_of(fresh_root, "band_presets")) {
        const auto it = sources.find(memory_detail::string_member(fresh, "key"));
        out.items.push_back(it == sources.end()
                                ? fresh
                                : overlaid(*it->second, fresh,
                                           {"key", "low", "high", "notch", "updated"}));
    }
    for (const json::Value* item : unread) {
        out.items.push_back(*item);
    }
    return out;
}

// The file's new text: `book` put into the document that is there. The old text
// when that says the same, however it is laid out and whoever wrote it.
[[nodiscard]] Expected<std::string> text_with(const MemoryFileText& current, const MemoryBook& book,
                                              std::optional<bool> bookmarks_pending)
{
    auto fresh = json::parse(memory_book_to_json(book));
    if (!fresh) {
        return std::unexpected(fresh.error());
    }
    json::Value root = std::move(*fresh);
    const auto mark = [](json::Value& document) {
        if (document.find(kSharedKey) == nullptr) {
            document.set(std::string(kSharedKey), json::boolean(true));
        }
    };
    std::string held_text;
    if (current.exists) {
        // The checks that keep a newer version's file, or another program's,
        // from being written over.
        const auto held = memory_book_from_json(current.text);
        if (!held) {
            return std::unexpected(held.error());
        }
        auto old_root = json::parse(current.text);
        if (!old_root) {
            return std::unexpected(old_root.error());
        }
        mark(*old_root);
        held_text = json::write(*old_root, 0);
        json::Value next = json::object();
        for (const json::Member& member : root.members) {
            if (member.key == "memories") {
                next.set(member.key, memories_onto(*old_root, held->book, book));
            } else if (member.key == "scan_lists") {
                next.set(member.key, scan_lists_onto(*old_root, book));
            } else if (member.key != "band_presets") {
                next.members.push_back(member);
            }
        }
        if (json::Value presets = presets_onto(*old_root, root); !presets.items.empty()) {
            next.set("band_presets", std::move(presets));
        }
        root = overlaid(*old_root, next,
                        {"format", "version", "memories", "scan_lists", "band_presets"});
    }
    if (bookmarks_pending) {
        std::erase_if(root.members, [](const json::Member& m) { return m.key == kPendingKey; });
        if (*bookmarks_pending) {
            root.set(std::string(kPendingKey), json::boolean(true));
        }
    }
    mark(root);
    return current.exists && json::write(root, 0) == held_text ? current.text : json::write(root);
}

}  // namespace

std::filesystem::path default_memory_path()
{
    PWSTR roaming = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_DEFAULT, nullptr,
                                       &roaming))) {
        // The organisation and application names of ui/main.cpp.
        out = std::filesystem::path(roaming) / L"Locke Werks" / L"Revenant" / kMemoryFileName;
    }
    CoTaskMemFree(roaming);
    return out;
}

std::filesystem::path before_gateway_path(const std::filesystem::path& path)
{
    return sibling(path, L".before-gateway");
}

std::filesystem::path before_import_path(const std::filesystem::path& path)
{
    return sibling(path, L".before-import");
}

std::filesystem::path before_older_path(const std::filesystem::path& path)
{
    return sibling(path, L".before-older-desktop");
}

bool memory_file_read_only(const std::filesystem::path& path)
{
    const DWORD attributes = path.empty() ? INVALID_FILE_ATTRIBUTES
                                          : GetFileAttributesW(followed(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) != 0;
}

std::string memory_revision(std::string_view content)
{
    // FNV-1a. Nobody gains by making two files collide: whoever can write one
    // can write anything.
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char c : content) {
        hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
    }
    return std::format("{:016x}", hash);
}

MemoryFileStamp memory_file_stamp(const std::filesystem::path& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (path.empty() ||
        !GetFileAttributesExW(followed(path).c_str(), GetFileExInfoStandard, &data)) {
        return {};
    }
    const auto joined = [](DWORD high, DWORD low) {
        return (static_cast<std::uint64_t>(high) << 32) | low;
    };
    return {.exists = true,
            .written = joined(data.ftLastWriteTime.dwHighDateTime,
                              data.ftLastWriteTime.dwLowDateTime),
            .bytes = joined(data.nFileSizeHigh, data.nFileSizeLow)};
}

Expected<MemoryFileText> read_memory_text(const std::filesystem::path& path, std::size_t most)
{
    // Sharing everything, so that a writer can rename a new file over this one.
    HANDLE opened = INVALID_HANDLE_VALUE;
    const DWORD code = insist(Clock::now() + std::chrono::milliseconds(200), [&]() -> DWORD {
        opened = CreateFileW(path.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        return opened == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    });
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        return MemoryFileText{};
    }
    if (code != ERROR_SUCCESS) {
        return fail(std::format("the file could not be opened ({})", windows_says(code)));
    }
    const Handle file(opened);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size)) {
        return fail(std::format("the file could not be read ({})", windows_says(GetLastError())));
    }
    if (static_cast<std::uint64_t>(size.QuadPart) > most) {
        return fail(std::format("the file is larger than {} MiB", most / (1024 * 1024)));
    }
    MemoryFileText out;
    out.exists = true;
    out.text.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t at = 0;
    while (at < out.text.size()) {
        const auto part =
            static_cast<DWORD>(std::min<std::size_t>(out.text.size() - at, 1U << 20));
        DWORD done = 0;
        if (!ReadFile(file.get(), out.text.data() + at, part, &done, nullptr)) {
            return fail(
                std::format("the file could not be read ({})", windows_says(GetLastError())));
        }
        if (done == 0) {
            break;
        }
        at += done;
    }
    out.text.resize(at);
    out.revision = memory_revision(out.text);
    return out;
}

Expected<MemoryFile> parse_memory_file(const MemoryFileText& content)
{
    MemoryFile out;
    if (!content.exists) {
        return out;
    }
    auto loaded = memory_book_from_json(content.text);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    out.exists = true;
    out.book = std::move(loaded->book);
    out.skipped = std::move(loaded->skipped);
    out.revision = content.revision;
    if (const auto root = json::parse(content.text)) {
        const json::Value* pending = root->find(kPendingKey);
        out.bookmarks_pending = pending != nullptr && pending->is_bool() && pending->boolean;
        out.older_writer = root->find(kSharedKey) == nullptr;
    }
    return out;
}

Expected<MemoryFile> read_memory_file(const std::filesystem::path& path, std::size_t most)
{
    const auto content = read_memory_text(path, most);
    if (!content) {
        return std::unexpected(content.error());
    }
    return parse_memory_file(*content);
}

std::expected<std::string, MemoryWriteError> write_memory_file(const std::filesystem::path& path,
                                                               const MemoryBook& book,
                                                               std::string_view expected,
                                                               const MemoryWriteOptions& options)
{
    const auto failed = [](std::string message) {
        return std::unexpected(MemoryWriteError{.conflict = false, .message = std::move(message)});
    };
    const Clock::time_point until = Clock::now() + options.wait;
    const std::filesystem::path file = followed(path);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) {
        return failed(std::format("the folder could not be made ({})",
                                  windows_says(static_cast<DWORD>(ec.value()))));
    }

    if (memory_file_read_only(file)) {
        return failed("the file is read-only");
    }
    const auto lock = take_lock(file, until);
    if (!lock) {
        return failed(std::format("another program is writing the file, or its folder allows no "
                                  "writing ({})",
                                  windows_says(lock.error())));
    }
    const auto current = read_memory_text(file);
    if (!current) {
        return failed(current.error().message);
    }
    tidy(file, *current);
    if (current->revision != expected) {
        return std::unexpected(
            MemoryWriteError{.conflict = true, .message = "the file has changed since it was read"});
    }
    const auto text = text_with(*current, book, options.bookmarks_pending);
    if (!text) {
        return failed(text.error().message);
    }
    if (current->exists && *text == current->text) {
        return current->revision;
    }

    // One name is enough: only the holder of the lock writes it.
    const std::filesystem::path fresh = beside(file, L".new");
    if (const DWORD code = write_whole(fresh, *text, options.step, MemoryWriteStep::HalfNew);
        code != ERROR_SUCCESS) {
        discard(fresh);
        return failed(std::format("the new file could not be written ({})", windows_says(code)));
    }

    // The copies come after everything about the write that is likely to fail.
    std::vector<Copy> copies;
    std::string copied;
    if (current->exists && (options.by_gateway || options.importing)) {
        const auto held = parse_memory_file(*current);
        if (!held) {
            discard(fresh);
            return failed(held.error().message);
        }
        copied = copy_of(*held, current->text);
        if (options.by_gateway && !held->bookmarks_pending && !there(before_gateway_path(file))) {
            copies.push_back({before_gateway_path(file)});
        }
        if (options.importing) {
            copies.push_back({before_import_path(file)});
        }
    }
    std::size_t placed = 0;
    const auto take_back = [&] {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            discard(copies[i].fresh());
            if (i < placed) {
                copies[i].take_back();
            }
        }
        discard(fresh);
    };
    for (const Copy& copy : copies) {
        DWORD code = write_whole(copy.fresh(), copied, options.step, MemoryWriteStep::HalfCopy);
        if (code == ERROR_SUCCESS) {
            code = announce(options.step, MemoryWriteStep::PlaceCopy);
        }
        if (code == ERROR_SUCCESS && there(copy.path)) {
            code = renamed(copy.path, copy.aside(), until);
        }
        if (code == ERROR_SUCCESS) {
            code = renamed(copy.fresh(), copy.path, until);
            if (code != ERROR_SUCCESS && there(copy.aside())) {
                copy.take_back();
            }
        }
        if (code != ERROR_SUCCESS) {
            take_back();
            const std::u8string name = copy.path.filename().u8string();
            return failed(std::format("the copy {} could not be made ({})",
                                      std::string(name.begin(), name.end()), windows_says(code)));
        }
        ++placed;
    }

    DWORD moved = announce(options.step, MemoryWriteStep::PlaceNew);
    if (moved == ERROR_SUCCESS) {
        moved = renamed(fresh, file, until);
    }
    if (moved != ERROR_SUCCESS) {
        take_back();
        return failed(
            std::format("the new file could not take the old one's place ({})", windows_says(moved)));
    }
    (void)announce(options.step, MemoryWriteStep::Tidy);
    for (const Copy& copy : copies) {
        discard(copy.aside());
    }
    return memory_revision(*text);
}

Status replace_file(const std::filesystem::path& path, std::string_view text)
{
    const std::filesystem::path fresh = beside(path, L".new");
    DWORD code = write_whole(fresh, text, {}, MemoryWriteStep::HalfNew);
    if (code == ERROR_SUCCESS) {
        code = renamed(fresh, path, Clock::now() + std::chrono::milliseconds(200));
    }
    if (code != ERROR_SUCCESS) {
        discard(fresh);
        return fail(windows_says(code));
    }
    return {};
}

}  // namespace revenant::ui
