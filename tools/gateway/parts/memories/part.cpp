#include "tools/gateway/parts/memories/part.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "models/memory_import.h"
#include "tools/gateway/crypto.h"
#include "tools/gateway/parts/memories/wire.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

// The largest list that fits in a reply is about 6 MiB of file.
constexpr std::size_t kMostFile = 16 * 1024 * 1024;
constexpr auto kLookEvery = 1s;
constexpr auto kLookAgain = 5s;
// An id has to fit in a JSON number of any client that reads the file.
constexpr std::uint64_t kLastId = 9'007'199'254'740'992;

[[nodiscard]] std::int64_t now_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] std::string utf8(const std::filesystem::path& path)
{
    const std::u8string text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

// ---- The commands ---------------------------------------------------------------

constexpr Argument kRevision{"revision", Kind::Text, true, 0.0, 64.0};

constexpr Argument kSave[] = {{"item", Kind::Object}, kRevision};
constexpr Argument kDelete[] = {{"ids", Kind::List, true, 0.0, 1000.0}, kRevision};
constexpr Argument kImport[] = {
    {"name", Kind::Label, true, 0.0, 255.0},
    {"data", Kind::Text, true, 0.0, static_cast<double>(kMostImportText)},
    {"commit", Kind::Flag},
};
constexpr Argument kExport[] = {
    {"format", Kind::Text, true, 0.0, 16.0},
    {"ids", Kind::List, kOptional, 0.0, 20'000.0},
};

[[nodiscard]] std::optional<Refusal> check_save(const Command& command)
{
    const auto item = read_memory_item(*object_arg(command, "item"));
    return item ? std::nullopt : std::optional(item.error());
}

[[nodiscard]] std::optional<Refusal> check_ids(const Command& command)
{
    if (given(command, "ids")) {
        const auto ids = memory_ids(command);
        if (!ids || ids->empty()) {
            return bad("ids must be a list of memory ids, as text, and not empty.");
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_import(const Command& command)
{
    return from_base64(*command.get_string("data"))
               ? std::nullopt
               : std::optional(bad("data must be base64."));
}

[[nodiscard]] std::optional<Refusal> check_export(const Command& command)
{
    const std::string format = *command.get_string("format");
    if (format != "json" && format != "chirp") {
        return bad("format must be json or chirp.");
    }
    return check_ids(command);
}

constexpr Operation kOperations[] = {
    {"listMemories"},
    {"saveMemory", kSave, true, check_save},
    {"deleteMemory", kDelete, true, check_ids},
    {"importMemories", kImport, true, check_import},
    {"exportMemories", kExport, false, check_export},
};

// ---- Changing the file ----------------------------------------------------------

[[nodiscard]] Refusal unreadable(const std::string& why)
{
    return {code::kRefused, std::format("The memories cannot be read: {}.", why)};
}

// What a job has of the part, which it must not touch.
struct Store {
    std::filesystem::path path;
    ui::MemoryWriteHook step;
    // The next id to give out as of the last write. A clock that is behind the
    // newest memory does not tell its id from a free one once it is deleted.
    std::shared_ptr<std::atomic<std::uint64_t>> next_id =
        std::make_shared<std::atomic<std::uint64_t>>(0);
};

// Reads the file, lets `change` at the book and writes it. `change` answers what
// makes the reply out of the new revision. With `expected` the file must be at
// that revision; without it the change is made on whatever is there, again when
// somebody else was quicker.
template <class Change>
[[nodiscard]] Answer<std::string> edited(const Store& store,
                                         const std::optional<std::string>& expected, bool import,
                                         bool grows, const Change& change)
{
    for (int attempt = 0; attempt < 5; ++attempt) {
        auto file = ui::read_memory_file(store.path, kMostFile);
        if (!file) {
            return std::unexpected(unreadable(file.error().message));
        }
        if (expected && *expected != file->revision) {
            break;
        }
        ui::never_reuse_ids(file->book, std::chrono::system_clock::now());
        file->book.next_id = std::max(file->book.next_id, store.next_id->load());
        auto reply = change(file->book);
        if (!reply) {
            return std::unexpected(reply.error());
        }
        if (grows && (file->book.next_id > kLastId ||
                      memory_list_json({.book = file->book}).size() > kMostMemoryReply - 4096)) {
            return refuse(code::kRefused, "The list of memories would be too long.");
        }
        const auto written = ui::write_memory_file(
            store.path, file->book, file->revision,
            {.wait = 5s,
             .bookmarks_pending = file->exists ? std::nullopt : std::optional(true),
             .by_gateway = true,
             .importing = import,
             .step = store.step});
        if (written) {
            store.next_id->store(file->book.next_id);
            return (*reply)(*written);
        }
        if (!written.error().conflict) {
            return refuse(code::kRefused, std::format("The memories could not be written: {}.",
                                                      written.error().message));
        }
        if (expected) {
            break;
        }
    }
    return refuse(code::kRefused, "The memories have been changed elsewhere. Load them again.");
}

[[nodiscard]] Answer<std::string> save(const Store& store, const std::string& revision,
                                       const MemoryItem& item)
{
    return edited(store, revision, false, true, [&](ui::MemoryBook& book) {
        std::uint64_t id = item.id;
        using Reply = std::function<std::string(std::string_view)>;
        ui::Memory* const held = item.id != 0 ? ui::find_memory(book, item.id) : nullptr;
        if (held != nullptr && item.changes(*held)) {
            item.apply_to(*held);
        } else {
            ui::Memory fresh = item.memory;
            fresh.created = item.created.value_or(0);
            fresh.used = item.used.value_or(0);
            if (ui::duplicate_of(book, fresh.freq_hz, fresh.name) != nullptr) {
                return Answer<Reply>(refuse(
                    code::kRefused, std::format("{} is already saved.", ui::memory_label(fresh))));
            }
            id = ui::add_memory(book, std::move(fresh), now_seconds());
            ui::Memory& added = book.memories.back();
            // Under its old id where that is free, so that one sent again after
            // a lost reply finds itself. Not one that was never given out.
            if (held == nullptr && item.id != 0 && item.id < id) {
                id = added.id = item.id;
            }
            if (item.removed) {
                added.created = item.created.value_or(0);
            }
            // Back into the lists a deleted one was in.
            for (const ListPlace& place : item.lists) {
                const auto list = std::ranges::find_if(book.scan_lists, [&](const auto& one) {
                    return one.kind == ui::ScanList::Kind::Memories && one.name == place.name;
                });
                if (list != book.scan_lists.end()) {
                    auto& members = list->members;
                    const std::size_t at = std::min(place.position, members.size());
                    members.insert(members.begin() + static_cast<std::ptrdiff_t>(at), id);
                }
            }
        }
        return Answer<Reply>([memory = *ui::find_memory(book, id)](std::string_view now) {
            return memory_saved_json(now, memory);
        });
    });
}

[[nodiscard]] Answer<std::string> remove(const Store& store, const std::string& revision,
                                         const std::vector<std::uint64_t>& ids)
{
    return edited(store, revision, false, false, [&](ui::MemoryBook& book) {
        using Reply = std::function<std::string(std::string_view)>;
        std::vector<RemovedMemory> removed;
        for (const std::uint64_t id : ids) {
            if (auto gone = ui::delete_memory(book, id)) {
                RemovedMemory& one = removed.emplace_back(std::move(gone->memory));
                for (const auto& member : gone->memberships) {
                    one.lists.push_back({book.scan_lists[member.list].name, member.position});
                }
            }
        }
        // Before anything is written: what the client is not told it lost, it
        // cannot put back.
        if (memories_deleted_json(revision, removed).size() > kMostMemoryReply) {
            return Answer<Reply>(
                refuse(code::kRefused, "That is too much to delete at once. Delete fewer."));
        }
        return Answer<Reply>([removed = std::move(removed)](std::string_view now) {
            return memories_deleted_json(now, removed);
        });
    });
}

// ---- Files from a client --------------------------------------------------------

// The readers were written for a file its owner picked, and compare each memory,
// tag and preset with all before it. This keeps a hostile one from taking them
// minutes.
[[nodiscard]] bool crowded(const std::string& bytes, const std::string& name)
{
    const std::string text = ui::decode_text(bytes);
    if (ui::detect_import_format(text, name) != ui::ImportFormat::Revenant) {
        return false;
    }
    const auto root = ui::json::parse(text);
    if (!root) {
        return false;
    }
    const auto count = [](const ui::json::Value* list) {
        return list != nullptr && list->is_array() ? list->items.size() : 0;
    };
    const ui::json::Value* memories = root->find("memories");
    return count(memories) > kMostImported || count(root->find("band_presets")) > 2000 ||
           (memories != nullptr &&
            std::ranges::any_of(memories->items, [&](const ui::json::Value& item) {
                return count(item.find("tags")) > kMostTags;
            }));
}

[[nodiscard]] Answer<std::string> import(const Store& store, const std::string& bytes,
                                         const std::string& name, bool commit)
{
    if (crowded(bytes, name)) {
        return refuse(code::kRefused, "That file holds more than can be imported at once.");
    }
    auto read = ui::import_memories(bytes, name);
    if (!read) {
        return refuse(code::kRefused,
                      std::format("That file was not imported: {}.", read.error().message));
    }
    if (read->entries.size() > kMostImported) {
        return refuse(code::kRefused, std::format("That file holds {} memories. At most {} can be "
                                                  "imported at once.",
                                                  read->entries.size(), kMostImported));
    }
    std::erase_if(read->entries, [&](const ui::Memory& entry) {
        std::string why = beyond_bounds(entry);
        if (why.empty()) {
            return false;
        }
        read->skipped.push_back({0, ui::memory_label(entry), std::move(why)});
        return true;
    });

    const auto plan_on = [&](const ui::MemoryBook& book, ui::ImportPlan& plan) {
        plan = ui::plan_import(book, *read);
        ImportedMemories out{.format = ui::import_format_name(read->format),
                             .skipped = read->skipped};
        out.skipped.insert(out.skipped.end(), plan.duplicates.begin(), plan.duplicates.end());
        return out;
    };
    if (!commit) {
        const auto file = ui::read_memory_file(store.path, kMostFile);
        if (!file) {
            return std::unexpected(unreadable(file.error().message));
        }
        ui::ImportPlan plan;
        ImportedMemories out = plan_on(file->book, plan);
        out.added = std::move(plan.to_add);
        return memories_imported_json(file->revision, out);
    }
    // No revision: an import only adds, and what is there already is looked for
    // in the file as it is now.
    return edited(store, std::nullopt, true, true, [&](ui::MemoryBook& book) {
        using Reply = std::function<std::string(std::string_view)>;
        ui::ImportPlan plan;
        ImportedMemories out = plan_on(book, plan);
        const auto before = static_cast<std::ptrdiff_t>(book.memories.size());
        ui::apply_import(book, std::move(plan), now_seconds());
        out.added.assign(book.memories.begin() + before, book.memories.end());
        return Answer<Reply>([out = std::move(out)](std::string_view now) {
            return memories_imported_json(now, out);
        });
    });
}

// ---- The part -------------------------------------------------------------------

class Memories final : public Part {
public:
    explicit Memories(MemoriesConfig config)
        : path_(config.path),
          store_{config.path, std::move(config.step)},
          log_(std::move(config.log))
    {
    }

    std::string_view name() const override { return "memories"; }
    std::span<const Operation> operations() const override { return kOperations; }

    void started(Bench& bench) override
    {
        look(true);
        tell(bench);
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (now < next_look_) {
            return;
        }
        look(false);
        next_look_ = now + (open_fault_.empty() ? Clock::duration(kLookEvery) : kLookAgain);
        tell(bench);
    }

    Answer<Outcome> run(const Command& command, Bench& bench) override
    {
        look(false);
        tell(bench);
        const ui::MemoryFile& file = parsed();
        if (command.op == "listMemories") {
            // Not in fault_: it stands beside a list that reads, and comes and
            // goes without a change of the file's content.
            const std::string fault = fault_.empty() && ui::memory_file_read_only(path_)
                                          ? "The memories file is read-only."
                                          : fault_;
            std::string json = memory_list_json({.revision = revision(),
                                                 .book = file.book,
                                                 .path = utf8(path_),
                                                 .writable = fault.empty(),
                                                 .fault = fault,
                                                 .unreadable = file.skipped.size(),
                                                 .overwritten = overwritten_,
                                                 .copy = copy_});
            if (json.size() > kMostMemoryReply) {
                return refuse(code::kRefused, "The list of memories is too long to send.");
            }
            return Outcome{.json = std::move(json)};
        }
        if (command.op == "exportMemories") {
            return exported(command, file.book);
        }
        return Part::run(command, bench);
    }

    Answer<Job> begin(const Command& command, Bench& bench) override
    {
        if (path_.empty()) {
            return refuse(code::kRefused, std::string(kNotShared));
        }
        // An import writes to whatever is there, and its write would hide that an
        // older desktop made the last one.
        look(false);
        Job job;
        if (command.op == "saveMemory") {
            auto item = read_memory_item(*object_arg(command, "item"));
            if (!item) {
                return std::unexpected(item.error());
            }
            job.work = [store = store_, revision = *command.get_string("revision"),
                        item = std::move(*item)](rpc::Client&) {
                return save(store, revision, item);
            };
        } else if (command.op == "deleteMemory") {
            job.work = [store = store_, revision = *command.get_string("revision"),
                        ids = memory_ids(command).value_or(std::vector<std::uint64_t>())](
                           rpc::Client&) { return remove(store, revision, ids); };
        } else if (command.op == "importMemories") {
            const Bytes data = from_base64(*command.get_string("data")).value_or(Bytes());
            job.work = [store = store_, bytes = std::string(data.begin(), data.end()),
                        name = *command.get_string("name"),
                        commit = *command.get_bool("commit")](rpc::Client&) {
                return import(store, bytes, name, commit);
            };
        } else {
            return Part::begin(command, bench);
        }
        // The event before the reply, so that a client that is refused for an
        // old revision has heard of the new one.
        job.after = [this](Answer<std::string> done, Bench& then) -> Answer<Outcome> {
            look(true);
            tell(then);
            if (!done) {
                return std::unexpected(done.error());
            }
            return Outcome{.json = std::move(*done)};
        };
        return job;
    }

private:
    static constexpr std::string_view kNotShared = "This gateway shares no memories.";

    // Reads the file if it is another one than last time. `again` reads it
    // whatever its time and size say.
    void look(bool again)
    {
        if (path_.empty()) {
            return;
        }
        const ui::MemoryFileStamp stamp = ui::memory_file_stamp(path_);
        if (!again && looked_ && stamp == seen_) {
            return;
        }
        looked_ = true;
        seen_ = stamp;
        auto text = ui::read_memory_text(path_, kMostFile);
        open_fault_ = text ? std::string() : text.error().message;
        if (!text) {
            // Another program may let go of it with neither time nor size changed.
            looked_ = false;
            text_ = {};
            parsed_.reset();
            return;
        }
        if (text->revision != text_.revision || text->exists != text_.exists) {
            text_ = std::move(*text);
            parsed_.reset();
            watch_older();
        }
    }

    // A desktop up to v0.11.0 reads the file once and rewrites it whole from what
    // it read, so what everybody else did since is gone. When it read the file is
    // not known, and so neither is what its user has seen: a memory missing from
    // its file may be one they deleted. Its file therefore stays as it is, and
    // the list from before is kept beside it.
    void watch_older()
    {
        const auto file = ui::parse_memory_file(text_);
        if (!file || !file->exists) {
            return;
        }
        if (!file->older_writer) {
            shared_ = text_.text;
            return;
        }
        if (shared_.empty()) {
            return;
        }
        const std::filesystem::path copy = ui::before_older_path(path_);
        std::filesystem::path fresh = copy;
        fresh += L".new";
        std::error_code failed;
        {
            std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
            out << shared_;
            out.close();
            if (!out) {
                failed = std::make_error_code(std::errc::io_error);
            }
        }
        if (!failed) {
            std::filesystem::rename(fresh, copy, failed);
        }
        if (failed) {
            std::error_code ignored;
            std::filesystem::remove(fresh, ignored);
        }
        shared_.clear();
        overwritten_ = now_seconds();
        copy_ = failed ? std::string() : utf8(copy.filename());
        if (log_) {
            log_(failed ? "an older Revenant wrote over the memories, and the list from before "
                          "could not be kept"
                        : std::format("an older Revenant wrote over the memories; the list from "
                                      "before is in {}",
                                      copy_));
        }
    }

    void tell(Bench& bench) { bench.tell("memories", memories_event(revision())); }

    [[nodiscard]] std::string revision() const
    {
        return open_fault_.empty() ? text_.revision : "unreadable";
    }

    // The book in the file as last read, empty with fault_ set where there is
    // none. Read out of the text only when somebody asks.
    const ui::MemoryFile& parsed()
    {
        if (!parsed_) {
            parsed_.emplace();
            fault_ = path_.empty() ? std::string(kNotShared)
                     : open_fault_.empty()
                         ? std::string()
                         : unreadable(open_fault_).message;
            if (fault_.empty()) {
                if (auto file = ui::parse_memory_file(text_)) {
                    *parsed_ = std::move(*file);
                } else {
                    fault_ = unreadable(file.error().message).message;
                }
            }
        }
        return *parsed_;
    }

    [[nodiscard]] Answer<Outcome> exported(const Command& command, const ui::MemoryBook& book) const
    {
        if (!fault_.empty()) {
            return refuse(code::kRefused, fault_);
        }
        const auto ids = memory_ids(command);
        const std::unordered_set<std::uint64_t> wanted =
            ids ? std::unordered_set<std::uint64_t>(ids->begin(), ids->end())
                : std::unordered_set<std::uint64_t>();
        std::vector<std::size_t> rows;
        for (std::size_t i = 0; i < book.memories.size(); ++i) {
            if (!ids || wanted.contains(book.memories[i].id)) {
                rows.push_back(i);
            }
        }
        if (rows.empty()) {
            return refuse(code::kRefused, "There are no such memories to export.");
        }
        std::string json;
        if (*command.get_string("format") == "chirp") {
            std::vector<ui::Memory> memories;
            for (const std::size_t row : rows) {
                memories.push_back(book.memories[row]);
            }
            const ui::ChirpExport out = ui::export_chirp_csv(memories);
            json = memories_exported_json("revenant-memories.csv", out.text, out.skipped);
        } else {
            json = memories_exported_json("revenant-memories.json",
                                          ui::export_revenant_json(book, rows), {});
        }
        if (json.size() > kMostMemoryReply) {
            return refuse(code::kRefused, "That is too much for one file. Export fewer at a time.");
        }
        return Outcome{.json = std::move(json)};
    }

    const std::filesystem::path path_;
    const Store store_;
    const std::function<void(const std::string&)> log_;
    // The file as a program last left it that shares it.
    std::string shared_;
    std::optional<std::int64_t> overwritten_;
    std::string copy_;
    ui::MemoryFileStamp seen_;
    bool looked_ = false;
    std::string open_fault_;
    ui::MemoryFileText text_;
    std::optional<ui::MemoryFile> parsed_;
    std::string fault_;
    Clock::time_point next_look_{};
};

}  // namespace

std::span<const Operation> memories_operations() { return kOperations; }

std::unique_ptr<Part> make_memories(MemoriesConfig config)
{
    return std::make_unique<Memories>(std::move(config));
}

}  // namespace revenant::gateway
