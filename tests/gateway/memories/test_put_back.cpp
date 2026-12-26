// Putting deleted memories back, as docs/gateway-protocol.md says a client does
// it: the removed items as they came, one at a time, the last one first, each
// with the latest revision. None of it may cost another memory.
//
// The file is in a folder of the test's own.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tests/gateway/support/fake_bench.h"
#include "tests/support/temp_path.h"
#include "tools/gateway/parts/memories/part.h"
#include "tools/gateway/wire.h"

using namespace revenant;
using namespace revenant::gateway;
using revenant::gateway::test::FakeBench;

namespace fs = std::filesystem;

namespace {

using Names = std::vector<std::string>;

struct Folder {
    fs::path root = revenant::test::unique_temp_path("gateway-put-back");
    fs::path file = root / "memories.json";

    Folder() { fs::create_directories(root); }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    ~Folder()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    [[nodiscard]] ui::MemoryFile read() const
    {
        auto out = ui::read_memory_file(file);
        REQUIRE(out);
        return *out;
    }

    // What the desktop does with a change of its user's.
    template <class Edit>
    void desktop(const Edit& change) const
    {
        ui::MemoryFile held = read();
        change(held.book);
        REQUIRE(ui::write_memory_file(file, held.book, held.revision));
    }

    // Memories 1 to `count`, named M1 and so on, all in the scan list Watch.
    void stock(int count) const
    {
        desktop([&](ui::MemoryBook& book) {
            ui::ScanList list;
            list.name = "Watch";
            for (int i = 1; i <= count; ++i) {
                ui::Memory one;
                one.id = static_cast<std::uint64_t>(i);
                one.name = std::format("M{}", i);
                one.freq_hz = 100'000'000 + i * 1'000'000;
                one.mode = "nfm";
                one.notes = std::format("Note {}", i);
                one.created = 1000 + i;
                list.members.push_back(one.id);
                book.next_id = one.id + 1;
                book.memories.push_back(std::move(one));
            }
            book.scan_lists.push_back(list);
        });
    }

    // Everything in the file, by name, and no id twice.
    [[nodiscard]] Names names() const
    {
        Names out;
        std::vector<std::uint64_t> ids;
        for (const ui::Memory& memory : read().book.memories) {
            out.push_back(memory.name);
            ids.push_back(memory.id);
        }
        std::ranges::sort(out);
        std::ranges::sort(ids);
        CHECK(std::ranges::adjacent_find(ids) == ids.end());
        return out;
    }

    // The scan list, in its order, by the names of its members.
    [[nodiscard]] Names watched() const
    {
        const ui::MemoryFile held = read();
        Names out;
        REQUIRE(held.book.scan_lists.size() == 1);
        for (const std::uint64_t id : held.book.scan_lists[0].members) {
            const ui::Memory* memory = ui::find_memory(held.book, id);
            out.push_back(memory != nullptr ? memory->name : "?");
        }
        return out;
    }
};

// The objects of the reply's `items`, each as the text it came in.
[[nodiscard]] Names items_of(std::string_view reply)
{
    Names out;
    const std::size_t key = reply.find("\"items\":[");
    REQUIRE(key != std::string_view::npos);
    int depth = 0;
    std::size_t from = 0;
    for (std::size_t at = key + 9; at < reply.size(); ++at) {
        if (reply[at] == '{' && depth++ == 0) {
            from = at;
        } else if (reply[at] == '}' && --depth == 0) {
            out.emplace_back(reply.substr(from, at + 1 - from));
        } else if (reply[at] == ']' && depth == 0) {
            break;
        }
    }
    return out;
}

// A gateway on the file. Another one on the same file is the gateway after a
// restart.
struct Gateway {
    std::unique_ptr<Part> part;
    FakeBench bench;

    explicit Gateway(const fs::path& path) : part(make_memories({path, {}, {}})), bench(*part)
    {
        part->started(bench);
    }

    [[nodiscard]] std::string ok(std::string_view op, const std::string& args)
    {
        const auto out = bench.send(op, args);
        INFO(op << " " << args << ": " << (out ? std::string() : out.error().message));
        REQUIRE(out);
        return out->json;
    }
    [[nodiscard]] std::string revision()
    {
        const auto list = as_args(ok("listMemories", "{}"));
        REQUIRE(list);
        return *list->get_string("revision");
    }
    [[nodiscard]] Names remove(std::string_view ids)
    {
        return items_of(
            ok("deleteMemory", std::format(R"({{"ids":{},"revision":"{}"}})", ids, revision())));
    }
    // Answers what the reply says was saved.
    std::string save(std::string_view item, std::string_view at)
    {
        return ok("saveMemory", std::format(R"({{"item":{},"revision":"{}"}})", item, at));
    }
    std::string save(std::string_view item) { return save(item, revision()); }

    void put_back(Names items)
    {
        std::ranges::reverse(items);
        for (const std::string& item : items) {
            static_cast<void>(save(item));
        }
    }
};

constexpr std::string_view kNew = R"({"name":"New","hz":7100000,"mode":"lsb"})";

}  // namespace

TEST_CASE("Both of two deleted memories are there once both are put back",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(2);
    Gateway gateway(folder.file);
    const Names gone = gateway.remove(R"(["1","2"])");
    REQUIRE(gone.size() == 2);
    REQUIRE(folder.names().empty());
    gateway.put_back(gone);
    CHECK(folder.names() == Names{"M1", "M2"});
    CHECK(folder.watched() == Names{"M1", "M2"});
}

TEST_CASE("Any memories deleted together all come back", "[gateway][memories][put-back]")
{
    // Some at the end of the ids, all of them, and in another order.
    for (const std::string_view ids :
         {R"(["4","5"])", R"(["1","2","3","4","5"])", R"(["5","3","4"])", R"(["1","5"])"}) {
        INFO(ids);
        const Folder folder;
        folder.stock(5);
        Gateway gateway(folder.file);
        gateway.put_back(gateway.remove(ids));
        CHECK(folder.names() == Names{"M1", "M2", "M3", "M4", "M5"});
        CHECK(folder.watched() == Names{"M1", "M2", "M3", "M4", "M5"});
        for (const ui::Memory& memory : folder.read().book.memories) {
            CHECK(memory.notes == "Note " + memory.name.substr(1));
        }
    }
}

TEST_CASE("A memory put back leaves one made after the delete alone",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(2);
    Gateway gateway(folder.file);
    const Names gone = gateway.remove(R"(["2"])");
    gateway.save(kNew);
    gateway.put_back(gone);
    CHECK(folder.names() == Names{"M1", "M2", "New"});
    CHECK(folder.watched() == Names{"M1", "M2"});
}

TEST_CASE("Two clients putting back at the same time lose nothing",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(3);
    Gateway gateway(folder.file);
    const Names first = gateway.remove(R"(["2"])");
    const Names second = gateway.remove(R"(["3"])");
    REQUIRE(first.size() == 1);
    REQUIRE(second.size() == 1);

    // Both have the same revision, so one of them has to ask again.
    const std::string both = gateway.revision();
    gateway.save(second[0], both);
    const auto late = gateway.bench.send(
        "saveMemory", std::format(R"({{"item":{},"revision":"{}"}})", first[0], both));
    REQUIRE_FALSE(late);
    CHECK(late.error().code == code::kRefused);
    gateway.save(first[0]);
    CHECK(folder.names() == Names{"M1", "M2", "M3"});
}

TEST_CASE("One client makes a memory while another puts one back",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(3);
    Gateway gateway(folder.file);
    const Names gone = gateway.remove(R"(["2","3"])");
    REQUIRE(gone.size() == 2);
    gateway.save(gone[1]);
    gateway.save(kNew);
    gateway.save(gone[0]);
    CHECK(folder.names() == Names{"M1", "M2", "M3", "New"});
}

TEST_CASE("Memories come back after the gateway was started again",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(2);
    Names gone;
    {
        Gateway before(folder.file);
        gone = before.remove(R"(["1","2"])");
    }
    REQUIRE(gone.size() == 2);
    {
        Gateway between(folder.file);
        between.save(kNew);
    }
    Gateway after(folder.file);
    after.put_back(gone);
    CHECK(folder.names() == Names{"M1", "M2", "New"});
    CHECK(folder.watched() == Names{"M1", "M2"});
}

TEST_CASE("A memory the desktop made meanwhile is not replaced by one put back",
          "[gateway][memories][put-back]")
{
    const Folder folder;
    folder.stock(2);
    Gateway gateway(folder.file);
    const Names gone = gateway.remove(R"(["2"])");
    folder.desktop([](ui::MemoryBook& book) {
        ui::Memory made;
        made.name = "Desk";
        made.freq_hz = 7'100'000;
        made.mode = "lsb";
        ui::add_memory(book, made, 1'767'268'800);
    });
    gateway.put_back(gone);
    CHECK(folder.names() == Names{"Desk", "M1", "M2"});
}
