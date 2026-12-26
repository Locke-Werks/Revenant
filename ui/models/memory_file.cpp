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
// code page.
[[nodiscard]] std::string windows_says(DWORD code) { return std::format("Windows error {}", code); }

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

[[nodiscard]] DWORD write_whole(const std::filesystem::path& path, std::string_view text)
{
    const Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        return GetLastError();
    }
    while (!text.empty()) {
        const auto part = static_cast<DWORD>(std::min<std::size_t>(text.size(), 1U << 20));
        DWORD done = 0;
        if (!WriteFile(file.get(), text.data(), part, &done, nullptr)) {
            return GetLastError();
        }
        text.remove_prefix(done);
    }
    // The rename must not reach the disk before what it names does.
    return FlushFileBuffers(file.get()) ? ERROR_SUCCESS : GetLastError();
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

// The file's new text: `book` put into the document that is there.
[[nodiscard]] Expected<std::string> text_with(const MemoryFileText& current, const MemoryBook& book,
                                              std::optional<bool> bookmarks_pending)
{
    auto fresh = json::parse(memory_book_to_json(book));
    if (!fresh) {
        return std::unexpected(fresh.error());
    }
    json::Value root = std::move(*fresh);
    if (current.exists) {
        // The checks that keep a newer version's file, or another program's,
        // from being written over.
        const auto held = memory_book_from_json(current.text);
        if (!held) {
            return std::unexpected(held.error());
        }
        const auto old_root = json::parse(current.text);
        if (!old_root) {
            return std::unexpected(old_root.error());
        }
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
    return json::write(root);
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
    // Only a file that has the word is read a second time for it.
    if (content.text.find(kPendingKey) != std::string::npos) {
        if (const auto root = json::parse(content.text)) {
            const json::Value* pending = root->find(kPendingKey);
            out.bookmarks_pending = pending != nullptr && pending->is_bool() && pending->boolean;
        }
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

    // One name is enough: only the holder of the lock writes it, and what a
    // writer that died left there is written over.
    const std::filesystem::path fresh = beside(file, L".new");
    if (const DWORD code = write_whole(fresh, *text); code != ERROR_SUCCESS) {
        std::filesystem::remove(fresh, ec);
        return failed(std::format("the new file could not be written ({})", windows_says(code)));
    }
    const DWORD moved = insist(until, [&]() -> DWORD {
        return MoveFileExW(fresh.c_str(), file.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
                   ? ERROR_SUCCESS
                   : GetLastError();
    });
    if (moved != ERROR_SUCCESS) {
        std::filesystem::remove(fresh, ec);
        return failed(
            std::format("the new file could not take the old one's place ({})", windows_says(moved)));
    }
    return memory_revision(*text);
}

}  // namespace revenant::ui
