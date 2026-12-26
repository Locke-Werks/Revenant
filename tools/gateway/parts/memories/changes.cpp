#include "tools/gateway/parts/memories/changes.h"

#include <algorithm>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "models/memory_file.h"
#include "models/memory_merge.h"

namespace revenant::gateway {

namespace {

using ui::merge_detail::edited;
using ui::merge_detail::index_of;
using ui::merge_detail::same_in;

constexpr std::string_view kFormat = "revenant-gateway-changes";

[[nodiscard]] bool same(const ui::Memory& a, const ui::Memory& b)
{
    return !edited(a, b) && a.used == b.used;
}

using Places = std::unordered_map<std::uint64_t, std::vector<ListPlace>>;

[[nodiscard]] Places places_in(const ui::MemoryBook& book)
{
    Places out;
    for (const ui::ScanList& list : book.scan_lists) {
        for (std::size_t i = 0; i < list.members.size(); ++i) {
            out[list.members[i]].push_back({list.name, i});
        }
    }
    return out;
}

void place(ClientChanges& changes, const ui::MemoryBook& book)
{
    Places places = places_in(book);
    for (ClientChange& change : changes) {
        if (change.now) {
            change.lists = places[change.now->id];
        }
    }
}

void put_in_lists(ui::MemoryBook& book, const ClientChange& change)
{
    for (const ListPlace& at : change.lists) {
        const auto list = std::ranges::find_if(book.scan_lists, [&](const ui::ScanList& one) {
            return one.kind == ui::ScanList::Kind::Memories && one.name == at.name;
        });
        if (list != book.scan_lists.end()) {
            const std::size_t where = std::min(at.position, list->members.size());
            list->members.insert(list->members.begin() + static_cast<std::ptrdiff_t>(where),
                                 change.now->id);
        }
    }
}

[[nodiscard]] std::string key_of(const ui::Memory& memory)
{
    return std::to_string(memory.freq_hz) + " " +
           ui::fold_case(ui::memory_detail::trimmed(memory.name));
}

}  // namespace

void note_changes(ClientChanges& changes, const ui::MemoryBook& before,
                  const ui::MemoryBook& after, std::int64_t now)
{
    std::unordered_map<std::uint64_t, std::size_t> known;
    for (std::size_t i = 0; i < changes.size(); ++i) {
        if (changes[i].now) {
            known.emplace(changes[i].now->id, i);
        }
    }
    const auto in_before = index_of(before);
    const auto in_after = index_of(after);
    for (const ui::Memory& memory : after.memories) {
        const ui::Memory* was = same_in(in_before, memory);
        if (was != nullptr && same(*was, memory)) {
            continue;
        }
        const auto it = known.find(memory.id);
        if (was != nullptr && it != known.end()) {
            changes[it->second].now = memory;
            changes[it->second].at = now;
        } else {
            changes.push_back({.at = now,
                               .theirs = was != nullptr ? *was : memory,
                               .added = was == nullptr,
                               .now = memory});
        }
    }
    for (const ui::Memory& memory : before.memories) {
        if (same_in(in_after, memory) != nullptr) {
            continue;
        }
        if (const auto it = known.find(memory.id); it != known.end()) {
            ClientChange& change = changes[it->second];
            if (std::exchange(change.added, false)) {
                // An older desktop started since has it as it was last.
                change.theirs = memory;
            }
            change.now.reset();
            change.lists.clear();
            change.at = now;
        } else {
            changes.push_back({.at = now, .theirs = memory});
        }
    }
    // Changed and changed back.
    std::erase_if(changes, [](const ClientChange& change) {
        return change.now && !change.added && same(change.theirs, *change.now);
    });
    place(changes, after);
}

void follow_changes(ClientChanges& changes, const ui::MemoryBook& book)
{
    const auto index = index_of(book);
    std::erase_if(changes, [&](ClientChange& change) {
        const ui::Memory* held = same_in(index, change.now ? *change.now : change.theirs);
        if (!change.now) {
            // Somebody put it back.
            return held != nullptr;
        }
        if (held == nullptr) {
            return true;
        }
        change.now = *held;
        return false;
    });
    place(changes, book);
}

bool lay_changes(ClientChanges& changes, ui::MemoryBook& book)
{
    bool changed = false;
    std::unordered_map<std::uint64_t, std::size_t> place_of;
    for (std::size_t i = 0; i < book.memories.size(); ++i) {
        place_of.emplace(book.memories[i].id, i);
    }
    const auto find = [&](const ui::Memory& memory) -> ui::Memory* {
        const auto it = place_of.find(memory.id);
        return it != place_of.end() && book.memories[it->second].created == memory.created
                   ? &book.memories[it->second]
                   : nullptr;
    };

    // What stays in the file and what goes, before anything is added: a client
    // that deleted a memory and put it back has both, and they are alike.
    std::unordered_set<std::uint64_t> gone;
    std::unordered_set<const ClientChange*> settled;
    std::vector<ClientChange*> missing;
    for (ClientChange& change : changes) {
        ui::Memory* held = find(change.theirs);
        if (held == nullptr && change.now) {
            held = find(*change.now);
        }
        if (held == nullptr) {
            if (change.now && (change.added || edited(change.theirs, *change.now))) {
                missing.push_back(&change);
            } else {
                settled.insert(&change);
            }
            continue;
        }
        if (!change.now) {
            if (edited(change.theirs, *held)) {
                settled.insert(&change);
            } else {
                gone.insert(held->id);
            }
            continue;
        }
        const ui::Memory theirs = *held;
        ui::Memory both = ui::merge_detail::merged(change.theirs, theirs, *change.now);
        both.id = theirs.id;
        if (same(theirs, *change.now)) {
            settled.insert(&change);
            continue;
        }
        if (!same(theirs, both)) {
            *held = both;
            changed = true;
        }
        change.theirs = theirs;
        change.added = false;
        change.now = std::move(both);
    }
    if (!gone.empty()) {
        changed = true;
        std::erase_if(book.memories,
                      [&](const ui::Memory& memory) { return gone.contains(memory.id); });
        for (ui::ScanList& list : book.scan_lists) {
            std::erase_if(list.members, [&](std::uint64_t id) { return gone.contains(id); });
        }
    }

    std::unordered_set<std::string> stations;
    std::unordered_set<std::uint64_t> taken;
    for (const ui::Memory& memory : book.memories) {
        stations.insert(key_of(memory));
        taken.insert(memory.id);
    }
    for (ClientChange* change : missing) {
        if (!stations.insert(key_of(*change->now)).second) {
            // Its user has saved the same station meanwhile.
            settled.insert(change);
            continue;
        }
        if (!taken.insert(change->now->id).second) {
            change->now->id = book.next_id;
            taken.insert(change->now->id);
        }
        book.next_id = std::max(book.next_id, change->now->id + 1);
        book.memories.push_back(*change->now);
        put_in_lists(book, *change);
        changed = true;
    }

    ClientChanges left;
    for (ClientChange& change : changes) {
        if (!settled.contains(&change)) {
            left.push_back(std::move(change));
        }
    }
    changes = std::move(left);
    place(changes, book);
    return changed;
}

std::string changes_to_json(const ClientChanges& changes, std::int64_t now)
{
    using namespace ui;
    // Newest first, until it is enough.
    std::vector<const ClientChange*> order;
    for (auto change = changes.rbegin(); change != changes.rend(); ++change) {
        if (change->at > now - kChangesKept) {
            order.push_back(&*change);
        }
    }
    std::ranges::stable_sort(order, std::ranges::greater{}, &ClientChange::at);
    std::vector<json::Value> items;
    std::size_t bytes = 0;
    for (const ClientChange* change : order) {
        json::Value item = json::object();
        item.set("at", json::integer(change->at));
        // Left out where it is the same, as after an import.
        if (!change->now || change->theirs.id != change->now->id ||
            !same(change->theirs, *change->now)) {
            item.set("theirs", memory_to_json(change->theirs));
        }
        item.set("added", json::boolean(change->added));
        if (change->now) {
            item.set("now", memory_to_json(*change->now));
        }
        json::Value lists = json::array();
        for (const ListPlace& at : change->lists) {
            json::Value one = json::object();
            one.set("name", json::string(at.name));
            one.set("position", json::integer(static_cast<std::int64_t>(at.position)));
            lists.items.push_back(std::move(one));
        }
        item.set("lists", std::move(lists));
        bytes += json::write(item, 0).size() + 1;
        if (items.size() == kMostChanges || bytes > kMostChangesBytes) {
            break;
        }
        items.push_back(std::move(item));
    }
    if (items.empty()) {
        return {};
    }
    json::Value root = json::object();
    root.set("format", json::string(std::string(kFormat)));
    root.set("version", json::integer(1));
    json::Value list = json::array();
    // Oldest first again, the order they are laid in.
    list.items.assign(std::make_move_iterator(items.rbegin()),
                      std::make_move_iterator(items.rend()));
    root.set("changes", std::move(list));
    return json::write(root, 0);
}

ClientChanges changes_from_json(std::string_view text)
{
    using namespace ui;
    ClientChanges out;
    const auto root = json::parse(text);
    if (!root || memory_detail::string_member(*root, "format") != kFormat ||
        json::as_integer(root->find("version")) != 1) {
        return out;
    }
    const json::Value* list = root->find("changes");
    if (list == nullptr || !list->is_array()) {
        return out;
    }
    for (const json::Value& item : list->items) {
        const json::Value* theirs = item.find("theirs");
        theirs = theirs != nullptr ? theirs : item.find("now");
        auto memory = theirs != nullptr ? memory_from_json(*theirs)
                                        : std::expected<Memory, std::string>(std::unexpect, "");
        if (!memory || memory->id == 0) {
            continue;
        }
        ClientChange change;
        change.at = json::as_integer(item.find("at")).value_or(0);
        change.theirs = std::move(*memory);
        const json::Value* added = item.find("added");
        change.added = added != nullptr && added->boolean;
        if (const json::Value* now = item.find("now")) {
            auto held = memory_from_json(*now);
            if (!held || held->id == 0) {
                continue;
            }
            change.now = std::move(*held);
        }
        if (const json::Value* places = item.find("lists")) {
            for (const json::Value& one : places->items) {
                const std::int64_t at = json::as_integer(one.find("position")).value_or(0);
                change.lists.push_back({memory_detail::string_member(one, "name"),
                                        static_cast<std::size_t>(std::max<std::int64_t>(at, 0))});
            }
        }
        out.push_back(std::move(change));
    }
    return out;
}

ChangesFile::ChangesFile(const std::filesystem::path& memories)
{
    std::filesystem::path name = memories.stem();
    name += L".gateway-changes";
    name += memories.extension();
    path_ = memories.parent_path() / name;
}

ClientChanges ChangesFile::changes()
{
    if (!read_) {
        read_ = true;
        if (auto file = ui::read_memory_text(path_, 2 * kMostChangesBytes)) {
            on_disk_ = std::move(file->text);
            changes_ = changes_from_json(on_disk_);
        }
    }
    return changes_;
}

void ChangesFile::keep(ClientChanges changes, std::int64_t now)
{
    const std::string text = changes_to_json(changes, now);
    // As they would be read again, so that the bounds hold in memory too.
    changes_ = changes_from_json(text);
    read_ = true;
    if (text == on_disk_) {
        return;
    }
    if (text.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        if (!ec) {
            on_disk_.clear();
        }
    } else if (ui::replace_file(path_, text)) {
        on_disk_ = text;
    }
}

}  // namespace revenant::gateway
