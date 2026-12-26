// Memories as the protocol has them, both ways. docs/gateway-protocol.md.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "models/memories.h"
#include "models/memory_import.h"
#include "tools/gateway/arguments.h"

namespace revenant::gateway {

// A reply may not fill the queue of a client, which holds 4 MiB of JSON.
inline constexpr std::size_t kMostMemoryReply = 3 * 1024 * 1024;
// importMemories: `data` in base64, which with its envelope fits in a frame of
// 2 MiB even from a writer that escapes every slash. 1.5 MB decoded, some ten
// thousand lines of a CHIRP file.
inline constexpr std::size_t kMostImportText = 2'000'000;
inline constexpr std::size_t kMostImported = 10'000;
inline constexpr std::size_t kMostPreviewed = 200;

// Texts and lists in one memory, in bytes and items.
inline constexpr std::size_t kMostMemoryName = 500;
inline constexpr std::size_t kMostMemoryNotes = 8192;
inline constexpr std::size_t kMostTagBytes = 200;
inline constexpr std::size_t kMostTags = 64;

// Where a memory stood in a scan list.
struct ListPlace {
    std::string name;
    std::size_t position = 0;
};

// saveMemory's `item`. What the client left out keeps its value in the memory it
// replaces, so a client that does not know a field cannot take it away.
struct MemoryItem {
    std::uint64_t id = 0;
    ui::Memory memory;
    bool has_name = false;
    bool has_edges = false;
    bool has_tags = false;
    bool has_notes = false;
    bool has_group = false;
    bool has_notch = false;
    std::optional<std::int64_t> created;
    std::optional<std::int64_t> used;
    // It has scanLists, as only an item of deleteMemory's reply does.
    bool removed = false;
    std::vector<ListPlace> lists;

    // Whether this is `held`, which has its id, changed or sent again, rather
    // than a memory from before that id was given out again.
    [[nodiscard]] bool changes(const ui::Memory& held) const;
    void apply_to(ui::Memory& stored) const;
};
[[nodiscard]] Answer<MemoryItem> read_memory_item(const Command& item);
// Decimal strings. Nothing when one of them is no id.
[[nodiscard]] std::optional<std::vector<std::uint64_t>> memory_ids(const Command& command);

// Why a memory from a client's file is not taken, or empty: the bounds of an
// item, which such a file has not been held to.
[[nodiscard]] std::string beyond_bounds(const ui::Memory& memory);

// `lists` for a removed one, which has them even when they are none.
[[nodiscard]] std::string memory_json(const ui::Memory& memory,
                                      const std::vector<ListPlace>* lists = nullptr);

struct MemoryList {
    std::string revision;
    ui::MemoryBook book;
    std::string path;
    bool writable = false;
    std::string fault;
    // Entries in the file that do not read.
    std::size_t unreadable = 0;
    // When an older desktop last wrote over the list, in unix seconds, and the
    // name of the file that has the list from before, empty if it was not kept.
    std::optional<std::int64_t> overwritten;
    std::string copy;
};
[[nodiscard]] std::string memory_list_json(const MemoryList& list);
[[nodiscard]] std::string memory_saved_json(std::string_view revision, const ui::Memory& memory);

struct RemovedMemory {
    ui::Memory memory;
    std::vector<ListPlace> lists;
};
[[nodiscard]] std::string memories_deleted_json(std::string_view revision,
                                                const std::vector<RemovedMemory>& removed);

struct ImportedMemories {
    std::string_view format;
    std::vector<ui::Memory> added;
    std::vector<ui::SkippedLine> skipped;
};
[[nodiscard]] std::string memories_imported_json(std::string_view revision,
                                                 const ImportedMemories& imported);
[[nodiscard]] std::string memories_exported_json(std::string_view name, std::string_view data,
                                                 const std::vector<ui::SkippedLine>& skipped);
[[nodiscard]] std::string memories_event(std::string_view revision);

}  // namespace revenant::gateway
