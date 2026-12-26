// What clients changed, kept for the day an older desktop writes over it.
//
// A desktop up to v0.11.0 reads the memories once, at its start, and rewrites
// the file whole from what it read then. Left running beside the gateway it
// takes away, with its next change, all that clients did since. It leaves a file
// that can be told from everybody else's (MemoryFile::older_writer), and on such
// a file the changes are laid again.
//
// Every other file is taken as it is: what is not in it any more was deleted by
// somebody who had seen it, and is forgotten here.
//
// The old desktop never sees the result and goes on writing from its own list.
// So each change holds the memory as that desktop has it, as far as is known:
// what differs from that in its next file is what its user did, and wins, field
// by field. A memory it does not have is one it never saw, unless it had it
// before: then its user deleted it, and that holds if no client changed it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "models/memories.h"
#include "tools/gateway/parts/memories/wire.h"

namespace revenant::gateway {

// Two full imports, or a month. The oldest go first.
inline constexpr std::size_t kMostChanges = 2 * kMostImported;
inline constexpr std::size_t kMostChangesBytes = 4 * 1024 * 1024;
inline constexpr std::int64_t kChangesKept = 30 * 24 * 3600;

struct ClientChange {
    std::int64_t at = 0;  // unix seconds, the last time a client had a hand in it
    // As the older desktop has it. For one it does not have, as it was added.
    ui::Memory theirs;
    bool added = false;
    // As it is now, absent when a client deleted it, and where in scan lists.
    std::optional<ui::Memory> now;
    std::vector<ListPlace> lists;
};
using ClientChanges = std::vector<ClientChange>;

// What a client made of `before`.
void note_changes(ClientChanges& changes, const ui::MemoryBook& before,
                  const ui::MemoryBook& after, std::int64_t now);
// After a write by somebody who had seen the changes.
void follow_changes(ClientChanges& changes, const ui::MemoryBook& book);
// After a write by an older desktop. Whether `book` is another one now.
[[nodiscard]] bool lay_changes(ClientChanges& changes, ui::MemoryBook& book);

[[nodiscard]] std::string changes_to_json(const ClientChanges& changes, std::int64_t now);
[[nodiscard]] ClientChanges changes_from_json(std::string_view text);

// The changes on disk, memories.gateway-changes.json beside the memories, so
// that they outlast the gateway. Everything but `mutex` is for its holder.
class ChangesFile {
public:
    explicit ChangesFile(const std::filesystem::path& memories);

    std::mutex mutex;

    [[nodiscard]] ClientChanges changes();
    // Kept in memory even where the disk will not take them.
    void keep(ClientChanges changes, std::int64_t now);

private:
    std::filesystem::path path_;
    bool read_ = false;
    std::string on_disk_;
    ClientChanges changes_;
};

}  // namespace revenant::gateway
