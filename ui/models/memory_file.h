// The memory file on disk, for every program that reads or writes it: the
// desktop's frequency manager and the gateway. models/memories.h has the
// format; this is who may write it, and when.
//
// ONE WRITER AT A TIME. A writer holds memories.json.lock, which no other
// process can open meanwhile and which Windows closes and deletes when its
// holder dies. Under it the writer reads the file again and refuses when it is
// not the revision its change was made on, so nobody overwrites what they have
// not seen. A new file is written beside the old one, flushed, and renamed
// over it, so a reader sees one or the other and never half of one. Readers
// take no lock.
//
// THE REVISION IS A HASH OF THE CONTENT and is not in the file. An older
// desktop rewrites the file knowing nothing of any of this: a counter it did
// not know would be dropped or, worse, carried over unchanged. A hash differs
// after any writer, a text editor included, and a file put back as it was is
// the same revision, which is right, since a change made on it still fits.
//
// NOTHING IN THE FILE IS LOST. A write changes the document that is there
// rather than replacing it: members this version does not know stay where they
// are, and so do entries that memories.h passes over.
//
// OLDER DESKTOPS KNOW NONE OF THIS. Up to v0.11.0 a desktop reads the file once,
// at its start, and rewrites it whole from what it read then. It builds the
// document anew, so a member it does not know is gone afterwards. Every file
// written here has `"shared": true` beside `version`, and a file without it was last
// written by such a desktop. A person with a text editor leaves it in place. A
// hash of the content would tell the editor from us as well, but nobody may
// undo what a person wrote, so there is nothing to do with that answer.
//
// COPIES. memories.before-gateway.json is the file as it was when the gateway
// first wrote to it, made ONCE PER FILE and never replaced: a gateway starts
// with the machine, and a copy made at every start would soon be a copy of what
// it is there to undo. Delete it and the next write makes another.
// memories.before-import.json is the file before the last import. A copy has
// the bytes of the file and the mark above, without which a copy that is put
// back would be taken for an older desktop's work. No copy, no write.
//
// No Qt, on the rule models/memories.h states.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "models/memories.h"

namespace revenant::ui {

// The revision of a file that is not there.
inline constexpr std::string_view kNoMemoryFile = "0";

// Past this it is no memory list. A thousand memories are about 300 KB.
inline constexpr std::size_t kMostMemoryFileBytes = 64 * 1024 * 1024;

// %APPDATA%\Locke Werks\Revenant\memories.json, where the desktop keeps it.
// Empty when Windows does not say where that is.
[[nodiscard]] std::filesystem::path default_memory_path();

// 16 hexadecimal digits.
[[nodiscard]] std::string memory_revision(std::string_view content);

// What changes whenever the file does, without reading it.
struct MemoryFileStamp {
    bool exists = false;
    std::uint64_t written = 0;
    std::uint64_t bytes = 0;
    friend bool operator==(const MemoryFileStamp&, const MemoryFileStamp&) = default;
};
[[nodiscard]] MemoryFileStamp memory_file_stamp(const std::filesystem::path& path);

struct MemoryFileText {
    bool exists = false;
    std::string text;
    std::string revision{kNoMemoryFile};
};
// A file that is not there is no error.
[[nodiscard]] Expected<MemoryFileText> read_memory_text(const std::filesystem::path& path,
                                                        std::size_t most = kMostMemoryFileBytes);

struct MemoryFile {
    bool exists = false;
    MemoryBook book;
    std::vector<SkippedLine> skipped;
    std::string revision{kNoMemoryFile};
    // Written by a program that cannot see the desktop's old bookmark list,
    // before any desktop made the file. The desktop brings the list across when
    // there is no file, and must still do it when there is one with this.
    bool bookmarks_pending = false;
    // Last written by a desktop up to v0.11.0, from what it read at its start.
    bool older_writer = false;
};
[[nodiscard]] Expected<MemoryFile> parse_memory_file(const MemoryFileText& content);
[[nodiscard]] Expected<MemoryFile> read_memory_file(const std::filesystem::path& path,
                                                    std::size_t most = kMostMemoryFileBytes);

// memories.before-gateway.json and memories.before-import.json, for
// memories.json.
[[nodiscard]] std::filesystem::path before_gateway_path(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path before_import_path(const std::filesystem::path& path);
// The list as it was before an older desktop wrote over it, kept by the gateway.
[[nodiscard]] std::filesystem::path before_older_path(const std::filesystem::path& path);

// Whether Windows has the file marked read-only, which no writer here overrides.
[[nodiscard]] bool memory_file_read_only(const std::filesystem::path& path);

struct MemoryWriteError {
    // The file is not the revision expected. Any other failure is the disk's or
    // the file's, and asking again changes nothing.
    bool conflict = false;
    std::string message;
};

// Where a write can be cut short. Each is announced before it is done.
enum class MemoryWriteStep : std::uint8_t {
    HalfNew,     // the new file has half of its content
    HalfCopy,    // the same of a copy, when the new file is complete
    PlaceCopy,   // the copy is complete and not yet under its name
    PlaceNew,    // everything is ready but the last rename
    Tidy,        // the new file is in place, what the copy replaced is not gone
};
// Another answer than 0 is the Windows error the step fails with. For tests.
using MemoryWriteHook = std::function<unsigned long(MemoryWriteStep)>;

struct MemoryWriteOptions {
    // How long to wait for another writer, and for a reader that is in the way
    // of the rename.
    std::chrono::milliseconds wait{1000};
    // Left as it is in the file when absent.
    std::optional<bool> bookmarks_pending;
    // See COPIES above. The gateway's copy waits until a desktop has written:
    // before that there is nothing of a person's in the file.
    bool by_gateway = false;
    bool importing = false;
    MemoryWriteHook step;
};

// Makes `book` the content of the file, if the file is still `expected`, and
// answers the new revision. Makes the folder when it is not there. A book the
// file already holds is not written again. A write that fails leaves the file
// and the copies as they were, and one that is killed leaves nothing the next
// write does not put right.
[[nodiscard]] std::expected<std::string, MemoryWriteError> write_memory_file(
    const std::filesystem::path& path, const MemoryBook& book, std::string_view expected,
    const MemoryWriteOptions& options = {});

// The same way of writing for a small file only one program uses.
[[nodiscard]] Status replace_file(const std::filesystem::path& path, std::string_view text);

}  // namespace revenant::ui
