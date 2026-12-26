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
// No Qt, on the rule models/memories.h states.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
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
};
[[nodiscard]] Expected<MemoryFile> parse_memory_file(const MemoryFileText& content);
[[nodiscard]] Expected<MemoryFile> read_memory_file(const std::filesystem::path& path,
                                                    std::size_t most = kMostMemoryFileBytes);

struct MemoryWriteError {
    // The file is not the revision expected. Any other failure is the disk's or
    // the file's, and asking again changes nothing.
    bool conflict = false;
    std::string message;
};

struct MemoryWriteOptions {
    // How long to wait for another writer, and for a reader that is in the way
    // of the rename.
    std::chrono::milliseconds wait{1000};
    // Left as it is in the file when absent.
    std::optional<bool> bookmarks_pending;
};

// Makes `book` the content of the file, if the file is still `expected`, and
// answers the new revision. Makes the folder when it is not there. A book the
// file already holds is not written again.
[[nodiscard]] std::expected<std::string, MemoryWriteError> write_memory_file(
    const std::filesystem::path& path, const MemoryBook& book, std::string_view expected,
    const MemoryWriteOptions& options = {});

}  // namespace revenant::ui
