// Two changes to one memory file, put together: what the desktop has changed
// since it last read the file, and what another writer has made of it since.
//
// By item. A memory is the same one when its id and its creation time are: a
// desktop up to v0.11.0 counts on from the highest id in the file, so after a
// delete its next memory may get the number of the one that went. Within a
// memory each field is whoever changed it, and the desktop's own where both did.
//
// WHERE THE TWO DISAGREE THE ONE THAT KEEPS MORE WINS. A memory that one side
// deleted and the other edited stays. A recall alone is no edit.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "models/memories.h"

namespace revenant::ui {

struct MergedBook {
    MemoryBook book;
    // Memories of `mine` whose id was taken meanwhile, old id to new.
    std::unordered_map<std::uint64_t, std::uint64_t> renumbered;
};

namespace merge_detail {

using Index = std::unordered_map<std::uint64_t, const Memory*>;

[[nodiscard]] inline Index index_of(const MemoryBook& book)
{
    Index out;
    for (const Memory& memory : book.memories) {
        out.emplace(memory.id, &memory);
    }
    return out;
}

// The same memory in another version of the book.
[[nodiscard]] inline const Memory* same_in(const Index& index, const Memory& memory)
{
    const auto it = index.find(memory.id);
    return it != index.end() && it->second->created == memory.created ? it->second : nullptr;
}

[[nodiscard]] inline bool edited(const Memory& from, const Memory& to)
{
    const auto fields = [](const Memory& m) {
        return std::tie(m.name, m.freq_hz, m.mode, m.passband_low, m.passband_high, m.notch_setup,
                        m.tags, m.notes, m.group);
    };
    return fields(from) != fields(to);
}

[[nodiscard]] inline Memory merged(const Memory& base, const Memory& mine, const Memory& theirs)
{
    Memory out = theirs;
    const auto take = [&](auto field) {
        if (!(mine.*field == base.*field)) {
            out.*field = mine.*field;
        }
    };
    take(&Memory::name);
    take(&Memory::freq_hz);
    take(&Memory::notch_setup);
    take(&Memory::tags);
    take(&Memory::notes);
    take(&Memory::group);
    // The edges belong to the mode.
    const auto filter = [](const Memory& m) {
        return std::tie(m.mode, m.passband_low, m.passband_high);
    };
    if (filter(mine) != filter(base)) {
        out.mode = mine.mode;
        out.passband_low = mine.passband_low;
        out.passband_high = mine.passband_high;
    }
    out.used = std::max(mine.used, theirs.used);
    return out;
}

// A scan list has no id: its name, its kind, and which one of those it is.
using ListKey = std::tuple<std::string, ScanList::Kind, std::size_t>;

[[nodiscard]] inline std::vector<ListKey> list_keys(const MemoryBook& book)
{
    std::map<std::pair<std::string, ScanList::Kind>, std::size_t> count;
    std::vector<ListKey> out;
    for (const ScanList& list : book.scan_lists) {
        out.emplace_back(list.name, list.kind, count[{list.name, list.kind}]++);
    }
    return out;
}

[[nodiscard]] inline std::map<ListKey, const ScanList*> list_index(const MemoryBook& book)
{
    std::map<ListKey, const ScanList*> out;
    const std::vector<ListKey> keys = list_keys(book);
    for (std::size_t i = 0; i < keys.size(); ++i) {
        out.emplace(keys[i], &book.scan_lists[i]);
    }
    return out;
}

[[nodiscard]] inline bool same_range(const ScanList& a, const ScanList& b)
{
    return std::tie(a.low_hz, a.high_hz, a.step_hz, a.mode) ==
           std::tie(b.low_hz, b.high_hz, b.step_hz, b.mode);
}

// Members only ever leave a list with their memory, so one that is still there
// belongs where either side has it.
[[nodiscard]] inline std::vector<std::uint64_t> merged_members(
    const ScanList& base, const ScanList& mine, const ScanList& theirs,
    const std::unordered_set<std::uint64_t>& alive)
{
    using Set = std::unordered_set<std::uint64_t>;
    const Set before(base.members.begin(), base.members.end());
    const Set own(mine.members.begin(), mine.members.end());
    const Set other(theirs.members.begin(), theirs.members.end());
    std::vector<std::uint64_t> out;
    for (const std::uint64_t id : theirs.members) {
        if (!before.contains(id) || own.contains(id) || alive.contains(id)) {
            out.push_back(id);
        }
    }
    for (const std::uint64_t id : mine.members) {
        if (!other.contains(id) && (!before.contains(id) || alive.contains(id))) {
            out.push_back(id);
        }
    }
    return out;
}

}  // namespace merge_detail

// `base` is the file as both sides had it.
[[nodiscard]] inline MergedBook merge_books(const MemoryBook& base, const MemoryBook& mine,
                                            const MemoryBook& theirs)
{
    using namespace merge_detail;
    const Index in_base = index_of(base);
    const Index in_mine = index_of(mine);
    const Index in_theirs = index_of(theirs);

    MergedBook out;
    std::unordered_set<std::uint64_t> alive;
    for (const Memory& other : theirs.memories) {
        const Memory* before = same_in(in_base, other);
        const Memory* own = same_in(in_mine, other);
        if (before != nullptr && own == nullptr && !edited(*before, other)) {
            continue;
        }
        out.book.memories.push_back(before != nullptr && own != nullptr
                                        ? merged(*before, *own, other)
                                        : other);
        alive.insert(other.id);
    }
    out.book.next_id = std::max({base.next_id, mine.next_id, theirs.next_id});
    for (const Memory& own : mine.memories) {
        if (same_in(in_theirs, own) != nullptr) {
            continue;
        }
        if (const Memory* before = same_in(in_base, own); before != nullptr && !edited(*before, own)) {
            continue;
        }
        Memory kept = own;
        if (alive.contains(own.id)) {
            kept.id = out.book.next_id++;
            out.renumbered.emplace(own.id, kept.id);
        }
        alive.insert(kept.id);
        out.book.memories.push_back(std::move(kept));
    }

    MemoryBook own_lists;
    own_lists.scan_lists = mine.scan_lists;
    for (ScanList& list : own_lists.scan_lists) {
        for (std::uint64_t& id : list.members) {
            if (const auto it = out.renumbered.find(id); it != out.renumbered.end()) {
                id = it->second;
            }
        }
    }
    const auto lists_before = list_index(base);
    const auto lists_mine = list_index(own_lists);
    const std::vector<ListKey> their_keys = list_keys(theirs);
    for (std::size_t i = 0; i < their_keys.size(); ++i) {
        ScanList list = theirs.scan_lists[i];
        const auto before = lists_before.find(their_keys[i]);
        const auto own = lists_mine.find(their_keys[i]);
        if (before != lists_before.end() && own == lists_mine.end()) {
            continue;
        }
        if (before != lists_before.end()) {
            if (list.kind == ScanList::Kind::Memories) {
                list.members = merged_members(*before->second, *own->second, list, alive);
            } else if (!same_range(*before->second, *own->second)) {
                list = *own->second;
            }
        }
        out.book.scan_lists.push_back(std::move(list));
        // Both made one of this name.
        if (before == lists_before.end() && own != lists_mine.end() &&
            !(same_range(*own->second, theirs.scan_lists[i]) &&
              own->second->members == theirs.scan_lists[i].members)) {
            out.book.scan_lists.push_back(*own->second);
        }
    }
    const auto lists_theirs = list_index(theirs);
    const std::vector<ListKey> own_keys = list_keys(own_lists);
    for (std::size_t i = 0; i < own_keys.size(); ++i) {
        if (!lists_theirs.contains(own_keys[i]) && !lists_before.contains(own_keys[i])) {
            out.book.scan_lists.push_back(own_lists.scan_lists[i]);
        }
    }

    const auto same_preset = [](const BandPreset* a, const BandPreset* b) {
        return a != nullptr && b != nullptr && a->passband_low == b->passband_low &&
               a->passband_high == b->passband_high && a->setup == b->setup;
    };
    out.book.band_presets = theirs.band_presets;
    for (const BandPreset& own : mine.band_presets) {
        if (same_preset(find_band_preset(base, own.key), &own)) {
            continue;
        }
        const auto held = std::ranges::find(out.book.band_presets, own.key, &BandPreset::key);
        if (held == out.book.band_presets.end()) {
            out.book.band_presets.push_back(own);
        } else {
            *held = own;
        }
    }
    return out;
}

// An undo names scan lists by their place, which another writer may have moved.
// One that is gone is left out.
inline void follow_scan_lists(DeletedMemory& gone, const MemoryBook& before, const MemoryBook& after)
{
    const std::vector<merge_detail::ListKey> from = merge_detail::list_keys(before);
    const std::vector<merge_detail::ListKey> to = merge_detail::list_keys(after);
    std::erase_if(gone.memberships, [&](DeletedMemory::Membership& member) {
        if (member.list >= from.size()) {
            return true;
        }
        const auto it = std::ranges::find(to, from[member.list]);
        member.list = static_cast<std::size_t>(it - to.begin());
        return it == to.end();
    });
}

}  // namespace revenant::ui
