// The memories, on a file in a folder of the test's own. The other writer in
// these tests is the desktop: it writes through the same functions.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/support/temp_path.h"
#include "tools/gateway/crypto.h"
#include "tools/gateway/parts/memories/part.h"
#include "tools/gateway/parts/memories/wire.h"
#include "tools/gateway/wire.h"

using namespace revenant;
using namespace revenant::gateway;
using revenant::gateway::test::FakeBench;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

struct Desk {
    fs::path root = revenant::test::unique_temp_path("gateway-memories");
    fs::path file = root / "memories.json";

    Desk() { fs::create_directories(root); }
    Desk(const Desk&) = delete;
    Desk& operator=(const Desk&) = delete;
    ~Desk()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    void put(std::string_view text) const { std::ofstream(file, std::ios::binary) << text; }
    [[nodiscard]] std::string text() const
    {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
    [[nodiscard]] ui::MemoryFile read() const
    {
        auto out = ui::read_memory_file(file);
        REQUIRE(out);
        return *out;
    }
    // What the desktop does with a change of its user's.
    template <class Edit>
    std::string edit(const Edit& change) const
    {
        ui::MemoryFile held = read();
        change(held.book);
        const auto written = ui::write_memory_file(file, held.book, held.revision);
        REQUIRE(written);
        return *written;
    }
    // Harbour is 1, Airfield 2, and both are in the scan list Watch.
    std::string stock() const
    {
        return edit([](ui::MemoryBook& book) {
            ui::Memory one;
            one.name = "Harbour";
            one.freq_hz = 156'800'000;
            one.mode = "nfm";
            one.notes = "Calling channel";
            one.tags = {"marine"};
            ui::add_memory(book, one, 1000);
            ui::Memory two;
            two.name = "Airfield";
            two.freq_hz = 118'300'000;
            two.mode = "am";
            ui::add_memory(book, two, 2000);
            ui::ScanList list;
            list.name = "Watch";
            list.members = {1, 2};
            book.scan_lists.push_back(list);
        });
    }
};

struct Rig {
    std::unique_ptr<Part> part;
    FakeBench bench;
    std::vector<std::string> log;

    explicit Rig(const fs::path& path, ui::MemoryWriteHook step = {})
        : part(make_memories({path, std::move(step),
                              [this](const std::string& line) { log.push_back(line); }})),
          bench(*part)
    {
        part->started(bench);
    }

    // The next look at the file.
    void look()
    {
        clock += 2s;
        part->tick(bench, clock);
    }
    std::chrono::steady_clock::time_point clock = std::chrono::steady_clock::now();

    Command ok(std::string_view op, const std::string& args = "{}")
    {
        const auto out = bench.send(op, args);
        INFO(op << " " << args.substr(0, 300));
        const std::string why = out ? std::string() : out.error().message;
        INFO(why);
        REQUIRE(out);
        auto parsed = as_args(out->json);
        REQUIRE(parsed);
        return *parsed;
    }
    Refusal no(std::string_view op, const std::string& args)
    {
        const auto out = bench.send(op, args);
        INFO(op << " " << args.substr(0, 300));
        REQUIRE_FALSE(out);
        return out.error();
    }
    [[nodiscard]] bool told(const std::string& revision)
    {
        return bench.states["memories"] == memories_event(revision);
    }
};

// A desktop as v0.11.0 is: it reads once and rewrites the file whole from what
// it holds, with no lock and no look at what is there. Its reader and writer are
// memory_book_from_json and memory_book_to_json, which have not changed since.
struct OldDesktop {
    const Desk& desk;
    ui::MemoryBook book;

    explicit OldDesktop(const Desk& at) : desk(at), book(at.read().book) {}
    void save() const { desk.put(ui::memory_book_to_json(book)); }
};

[[nodiscard]] std::vector<std::string> names(const Desk& desk)
{
    std::vector<std::string> out;
    for (const ui::Memory& memory : desk.read().book.memories) {
        out.push_back(memory.name);
    }
    return out;
}
using Names = std::vector<std::string>;

[[nodiscard]] std::vector<std::string> folder(const Desk& desk)
{
    std::vector<std::string> out;
    for (const auto& entry : fs::directory_iterator(desk.root)) {
        out.push_back(entry.path().filename().string());
    }
    std::ranges::sort(out);
    return out;
}

[[nodiscard]] std::string revision(const Command& reply) { return *reply.get_string("revision"); }

[[nodiscard]] std::string delete_args(std::string_view id, std::string_view at)
{
    return std::format(R"({{"ids":["{}"],"revision":"{}"}})", id, at);
}

[[nodiscard]] std::vector<Command> items(const Command& reply, std::string_view key = "items")
{
    auto out = objects_arg(reply, key);
    REQUIRE(out);
    return *out;
}

[[nodiscard]] std::string save_args(std::string_view item, std::string_view at)
{
    return std::format(R"({{"item":{},"revision":"{}"}})", item, at);
}

[[nodiscard]] std::string import_args(std::string_view text, bool commit,
                                      std::string_view name = "radio.csv")
{
    const ByteView bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    return std::format(R"({{"name":"{}","data":"{}","commit":{}}})", name, base64(bytes), commit);
}

[[nodiscard]] std::string decoded(const Command& reply)
{
    const auto bytes = from_base64(*reply.get_string("data"));
    REQUIRE(bytes);
    return {bytes->begin(), bytes->end()};
}

constexpr std::string_view kChirp =
    "Location,Name,Frequency,Duplex,Offset,Tone,rToneFreq,cToneFreq,DtcsCode,DtcsPolarity,Mode,"
    "TStep,Skip,Comment\n"
    "1,Repeater,146.940000,-,0.600000,,88.5,88.5,023,NN,FM,5.00,,\n"
    "2,Harbour,156.800000,,0.000000,,88.5,88.5,023,NN,FM,5.00,,\n";

}  // namespace

TEST_CASE("The published memories examples are accepted or refused as they say",
          "[gateway][memories]")
{
    fixtures::Cases cases;
    fixtures::add_memories(cases);
    fixtures::check_cases(cases, memories_operations());
}

TEST_CASE("Without a file there are no memories and nothing to write", "[gateway][memories]")
{
    Rig rig{fs::path()};
    const Command list = rig.ok("listMemories");
    CHECK(items(list).empty());
    CHECK_FALSE(*list.get_bool("writable"));
    CHECK_FALSE(list.get_string("fault")->empty());
    CHECK(rig.no("saveMemory", save_args(R"({"hz":1000000,"mode":"am"})", "0")).code ==
          code::kRefused);
    CHECK(rig.no("deleteMemory", R"({"ids":["1"],"revision":"0"})").code == code::kRefused);
    CHECK(rig.no("importMemories", import_args(kChirp, true)).code == code::kRefused);
    CHECK(rig.no("exportMemories", R"({"format":"json"})").code == code::kRefused);
}

TEST_CASE("The list is the desktop's file", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    CHECK(rig.told(now));
    const Command list = rig.ok("listMemories");
    CHECK(revision(list) == now);
    CHECK(*list.get_bool("writable"));
    CHECK_FALSE(list.has("fault"));
    CHECK_FALSE(list.has("unreadable"));
    const auto held = items(list);
    REQUIRE(held.size() == 2);
    CHECK(*held[0].get_string("id") == "1");
    CHECK(*held[0].get_string("name") == "Harbour");
    CHECK(*held[0].get_i64("hz") == 156'800'000);
    CHECK(*held[0].get_string("createdNs") == "1000000000000");
    CHECK_FALSE(held[0].has("usedNs"));
    const auto scans = items(list, "scanLists");
    REQUIRE(scans.size() == 1);
    CHECK(*scans[0].get_string("kind") == "memories");
    CHECK(texts_arg(scans[0], "ids") == std::vector<std::string>{"1", "2"});
}

TEST_CASE("A field with nothing to say is left out of a reply", "[gateway][memories]")
{
    const Desk desk;
    // One entry of each kind with everything, one with as little as the file
    // allows, and one that does not read.
    desk.put(R"({"format":"revenant-memories","version":1,"memories":[)"
             R"({"id":1,"name":"bare","hz":1000000,"mode":"am"},)"
             R"({"id":2,"name":"broken","hz":"none","mode":"am"}],)"
             R"("scan_lists":[{"name":"Watch","kind":"memories","members":[1]}]})");
    const std::string full = desk.edit([](ui::MemoryBook& book) {
        ui::Memory memory;
        memory.name = "full";
        memory.freq_hz = 2'000'000;
        memory.mode = "am";
        memory.used = 60;
        memory.notch_setup = ui::NotchSetup{};
        ui::add_memory(book, memory, 50);
        ui::ScanList range;
        range.kind = ui::ScanList::Kind::Range;
        range.name = "any mode";
        range.low_hz = 1'000'000;
        range.high_hz = 2'000'000;
        range.step_hz = 1000;
        book.scan_lists.push_back(range);
        range.name = "one mode";
        range.mode = "am";
        book.scan_lists.push_back(range);
        ui::remember_band_preset(book, "am|a", -5, 5, {}, 0);
        ui::remember_band_preset(book, "am|b", -5, 5, {}, 70);
    });
    Rig rig(desk.file);
    const Command list = rig.ok("listMemories");
    CHECK(*list.get_i64("unreadable") == 1);
    CHECK_FALSE(list.has("fault"));
    const auto held = items(list);
    REQUIRE(held.size() == 2);
    for (const std::string_view key : {"notch", "createdNs", "usedNs"}) {
        INFO(key);
        CHECK_FALSE(held[0].has(key));
        CHECK(held[1].has(key));
    }
    const auto scans = items(list, "scanLists");
    REQUIRE(scans.size() == 3);
    CHECK_FALSE(scans[1].has("mode"));
    CHECK(*scans[2].get_string("mode") == "am");
    const auto presets = items(list, "presets");
    REQUIRE(presets.size() == 2);
    CHECK_FALSE(presets[0].has("updatedNs"));
    CHECK(*presets[1].get_string("updatedNs") == "70000000000");

    const Command gone =
        rig.ok("deleteMemory", std::format(R"({{"ids":["1","{}"],"revision":"{}"}})",
                                           *held[1].get_string("id"), full));
    REQUIRE(items(gone).size() == 2);
    CHECK(items(gone)[0].has("scanLists"));
    // A removed one has it even when it was in none.
    CHECK(items(items(gone)[1], "scanLists").empty());

    ImportedMemories out{.format = "CHIRP CSV", .skipped = {{3, "a", "b"}, {0, "c", "d"}}};
    const auto reply = as_args(memories_imported_json("0", out));
    REQUIRE(reply);
    CHECK(*items(*reply, "problems")[0].get_i64("line") == 3);
    CHECK_FALSE(items(*reply, "problems")[1].has("line"));
}

TEST_CASE("The first memory makes the file, and leaves the desktop its old bookmarks",
          "[gateway][memories]")
{
    const Desk desk;
    Rig rig(desk.root / "new" / "memories.json");
    CHECK(rig.told("0"));
    const Command list = rig.ok("listMemories");
    CHECK(revision(list) == "0");
    CHECK(*list.get_bool("writable"));
    const Command saved =
        rig.ok("saveMemory", save_args(R"({"name":"First","hz":7100000,"mode":"lsb"})", "0"));
    CHECK(rig.told(revision(saved)));
    const auto file = ui::read_memory_file(desk.root / "new" / "memories.json");
    REQUIRE(file);
    CHECK(file->bookmarks_pending);
    REQUIRE(file->book.memories.size() == 1);
    CHECK(file->book.memories[0].created > 1'700'000'000);
}

TEST_CASE("A save replaces what it names and keeps what it leaves out", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    const Command saved = rig.ok(
        "saveMemory",
        save_args(R"({"id":"1","name":" Port ","hz":156800000,"mode":"nfm","lowHz":-5000,)"
                  R"("highHz":5000,"createdNs":"1000000000000","usedNs":"9000000000",)"
                  R"("notch":{"autoNotch":true,"notches":[]}})",
                  now));
    const ui::MemoryFile file = desk.read();
    CHECK(file.revision == revision(saved));
    REQUIRE(file.book.memories.size() == 2);
    const ui::Memory& one = file.book.memories[0];
    CHECK(one.name == "Port");
    CHECK(one.notes == "Calling channel");
    CHECK(one.tags == std::vector<std::string>{"marine"});
    CHECK(one.passband_high == 5000);
    CHECK(one.created == 1000);
    CHECK(one.used == 9);
    CHECK(one.notch_setup);

    // Another mode without edges takes the mode's own, and null the notches.
    rig.ok("saveMemory", save_args(R"({"id":"1","hz":156800000,"mode":"am","notch":null})",
                                   revision(saved)));
    const ui::MemoryFile again = desk.read();
    CHECK(again.book.memories[0].passband_high == 0);
    CHECK_FALSE(again.book.memories[0].notch_setup);
}

TEST_CASE("A save on an old revision changes nothing and tells the new one", "[gateway][memories]")
{
    const Desk desk;
    const std::string old = desk.stock();
    Rig rig(desk.file);
    const std::string now =
        desk.edit([](ui::MemoryBook& book) { book.memories[0].name = "Changed here"; });
    const std::string before = desk.text();
    CHECK(rig.no("saveMemory", save_args(R"({"id":"1","hz":1000000,"mode":"am"})", old)).code ==
          code::kRefused);
    CHECK(rig.no("deleteMemory", std::format(R"({{"ids":["1"],"revision":"{}"}})", old)).code ==
          code::kRefused);
    CHECK(desk.text() == before);
    CHECK(rig.told(now));
}

TEST_CASE("One memory is not saved twice", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    CHECK(rig.no("saveMemory",
                 save_args(R"({"name":"Harbour","hz":156800000,"mode":"nfm"})", now))
              .code == code::kRefused);
    CHECK(desk.read().revision == now);
}

TEST_CASE("What is deleted can be put back where it was", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    const auto gone = rig.bench.send(
        "deleteMemory", std::format(R"({{"ids":["1","1","77"],"revision":"{}"}})", now));
    REQUIRE(gone);
    const Command reply = *as_args(gone->json);
    REQUIRE(items(reply).size() == 1);
    CHECK(desk.read().book.memories.size() == 1);
    CHECK(desk.read().book.scan_lists[0].members == std::vector<std::uint64_t>{2});

    // The item as it came, without a look inside.
    const auto root = ui::json::parse(gone->json);
    REQUIRE(root);
    const std::size_t from = gone->json.find("\"items\":[") + 9;
    const std::string item = gone->json.substr(from, gone->json.rfind(']') - from);
    const Command back = rig.ok("saveMemory", save_args(item, revision(reply)));
    const ui::MemoryFile file = desk.read();
    CHECK(revision(back) == file.revision);
    REQUIRE(file.book.memories.size() == 2);
    const ui::Memory& put = file.book.memories.back();
    CHECK(put.name == "Harbour");
    CHECK(put.created == 1000);
    CHECK(file.book.scan_lists[0].members == std::vector<std::uint64_t>{put.id, 2});
}

TEST_CASE("The id of a deleted memory is not given out again", "[gateway][memories]")
{
    const Desk desk;
    std::string now = desk.stock();
    std::vector<std::string> given = {"1", "2"};
    // Each time the newest goes, and the gateway is started again.
    for (int i = 0; i < 3; ++i) {
        Rig rig(desk.file);
        now = revision(rig.ok("deleteMemory", delete_args(given.back(), now)));
        const Command saved =
            rig.ok("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", now));
        now = revision(saved);
        const std::string id = *object_arg(saved, "item")->get_string("id");
        CHECK(std::ranges::find(given, id) == given.end());
        given.push_back(id);
    }
}

TEST_CASE("An id is not given out again while the clock is behind", "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    // Made by a clock an hour or so ahead of this one's.
    const std::uint64_t ahead = 4'000'000'000'000'000;
    desk.edit([&](ui::MemoryBook& book) { book.memories[1].id = ahead; });
    Rig rig(desk.file);
    std::string now = revision(rig.ok("listMemories"));
    std::vector<std::string> given;
    for (int i = 0; i < 3; ++i) {
        const Command saved =
            rig.ok("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", now));
        given.push_back(*object_arg(saved, "item")->get_string("id"));
        now = revision(rig.ok("deleteMemory", delete_args(given.back(), revision(saved))));
    }
    CHECK(given == std::vector<std::string>{std::to_string(ahead + 1), std::to_string(ahead + 2),
                                            std::to_string(ahead + 3)});
}

TEST_CASE("A memory put back twice is there once, under its old id", "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    // Two of one second, as an import makes them, and one that never had a time.
    desk.edit([](ui::MemoryBook& book) {
        book.memories[1].created = book.memories[0].created;
        ui::Memory old;
        old.id = 3;
        old.name = "Old";
        old.freq_hz = 5'000'000;
        old.mode = "am";
        book.memories.push_back(old);
    });
    Rig rig(desk.file);
    for (const std::string_view id : {"1", "2", "3"}) {
        INFO(id);
        const ui::MemoryFile before = desk.read();
        const auto gone = rig.bench.send("deleteMemory", delete_args(id, before.revision));
        REQUIRE(gone);
        const std::size_t from = gone->json.find("\"items\":[") + 9;
        const std::string item = gone->json.substr(from, gone->json.rfind(']') - from);
        const Command back = rig.ok("saveMemory", save_args(item, desk.read().revision));
        CHECK(*object_arg(back, "item")->get_string("id") == id);
        const std::string once = desk.text();
        // The reply was lost.
        rig.ok("saveMemory", save_args(item, desk.read().revision));
        CHECK(desk.text() == once);
        const ui::MemoryFile after = desk.read();
        CHECK(after.book.memories.size() == 3);
        for (const ui::Memory& memory : before.book.memories) {
            const ui::Memory* now = ui::find_memory(after.book, memory.id);
            REQUIRE(now != nullptr);
            CHECK(now->name == memory.name);
            CHECK(now->created == memory.created);
        }
    }

    // Another one of the same second has the id by now.
    const auto gone = rig.bench.send("deleteMemory", delete_args("2", desk.read().revision));
    REQUIRE(gone);
    desk.edit([](ui::MemoryBook& book) {
        ui::Memory desk_made;
        desk_made.id = 2;
        desk_made.name = "Desk";
        desk_made.freq_hz = 7'100'000;
        desk_made.mode = "lsb";
        desk_made.created = 1000;
        book.memories.push_back(desk_made);
    });
    const std::size_t from = gone->json.find("\"items\":[") + 9;
    const std::string item = gone->json.substr(from, gone->json.rfind(']') - from);
    const Command back = rig.ok("saveMemory", save_args(item, desk.read().revision));
    CHECK(*object_arg(back, "item")->get_string("id") != "2");
    CHECK(ui::find_memory(desk.read().book, 2)->name == "Desk");
    CHECK(desk.read().book.memories.size() == 4);
}

TEST_CASE("An id nobody gave out is not taken from a client", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    const Command saved = rig.ok(
        "saveMemory",
        save_args(R"({"id":"9007199254740992","name":"New","hz":7100000,"mode":"lsb"})", now));
    CHECK(*object_arg(saved, "item")->get_string("id") != "9007199254740992");
}

TEST_CASE("A deleted memory is told from the one an older desktop gave its id",
          "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    desk.edit([](ui::MemoryBook& book) { book.scan_lists.clear(); });
    Rig rig(desk.file);
    const auto gone =
        rig.bench.send("deleteMemory", delete_args("2", desk.read().revision));
    REQUIRE(gone);
    // In no list, and it says so.
    CHECK(gone->json.find(R"("scanLists":[])") != std::string::npos);

    // It counts on from the highest id in the file, which is 1.
    OldDesktop old(desk);
    ui::Memory made;
    made.name = "Desk";
    made.freq_hz = 7'100'000;
    made.mode = "lsb";
    REQUIRE(ui::add_memory(old.book, made, 3000) == 2);
    old.save();
    const std::string now = revision(rig.ok("listMemories"));

    std::string item;
    std::string at = now;
    SECTION("by its scan lists")
    {
        item = R"({"id":"2","name":"Airfield","hz":118300000,"mode":"am","scanLists":[]})";
    }
    SECTION("by when it was made")
    {
        item = R"({"id":"2","name":"Airfield","hz":118300000,"mode":"am","createdNs":"2000000000000"})";
    }
    const Command back = rig.ok("saveMemory", save_args(item, at));
    CHECK(names(desk) == Names{"Harbour", "Desk", "Airfield"});
    const std::string id = *object_arg(back, "item")->get_string("id");
    CHECK(id != "2");
    CHECK(std::to_string(desk.read().book.memories[2].id) == id);

    // A change of the one that has the id now, with and without its time.
    at = revision(rig.ok("saveMemory",
                         save_args(R"({"id":"2","name":"Desk 2","hz":7100000,"mode":"lsb"})",
                                   revision(back))));
    rig.ok("saveMemory",
           save_args(R"({"id":"2","name":"Desk 3","hz":7100000,"mode":"lsb","createdNs":"3000000000000"})",
                     at));
    CHECK(names(desk) == Names{"Harbour", "Desk 3", "Airfield"});
    // Sent a second time it is there already.
    CHECK(rig.no("saveMemory", save_args(item, desk.read().revision)).code == code::kRefused);
}

TEST_CASE("A change by the desktop is told within a second or so", "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    Rig rig(desk.file);
    const auto start = std::chrono::steady_clock::now();
    rig.part->tick(rig.bench, start);
    const std::size_t before = rig.bench.told.size();
    const std::string now =
        desk.edit([](ui::MemoryBook& book) { ui::delete_memory(book, 2); });
    rig.part->tick(rig.bench, start + 500ms);
    CHECK(rig.bench.told.size() == before);
    rig.part->tick(rig.bench, start + 1100ms);
    CHECK(rig.told(now));
    CHECK(rig.bench.told.size() == before + 1);
    rig.part->tick(rig.bench, start + 2200ms);
    CHECK(rig.bench.told.size() == before + 1);
    CHECK(items(rig.ok("listMemories")).size() == 1);

    // Another engine, and another client.
    rig.part->stopped();
    const std::string later =
        desk.edit([](ui::MemoryBook& book) { ui::delete_memory(book, 1); });
    rig.part->started(rig.bench);
    CHECK(rig.told(later));
    rig.part->reset();
    CHECK(items(rig.ok("listMemories")).empty());
}

TEST_CASE("A file that does not read is shown as that and left alone", "[gateway][memories]")
{
    const Desk desk;
    for (const std::string_view text :
         {std::string_view("{ half"), std::string_view(R"({"format":"revenant-memories","version":9})")}) {
        desk.put(text);
        Rig rig(desk.file);
        const Command list = rig.ok("listMemories");
        CHECK_FALSE(*list.get_bool("writable"));
        CHECK_FALSE(list.get_string("fault")->empty());
        CHECK(items(list).empty());
        CHECK(rig.no("saveMemory", save_args(R"({"hz":1000000,"mode":"am"})", revision(list))).code ==
              code::kRefused);
        CHECK(rig.no("importMemories", import_args(kChirp, true)).code == code::kRefused);
        CHECK(rig.no("exportMemories", R"({"format":"json"})").code == code::kRefused);
        CHECK(desk.text() == text);
        // And read again as soon as somebody has mended it.
        fs::remove(desk.file);
        desk.stock();
        CHECK(*rig.ok("listMemories").get_bool("writable"));
    }
}

TEST_CASE("Every field of an item has its bounds", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    const auto long_text = [](std::size_t n) { return std::string(n, 'a'); };
    std::string many = "\"t\"";
    for (int i = 0; i < 64; ++i) {
        many += ",\"t\"";
    }
    const std::string bad[] = {
        R"("name":")" + long_text(501) + "\"",
        R"("name":"two\nlines")",
        R"("name":7)",
        R"("group":")" + long_text(501) + "\"",
        R"("notes":")" + long_text(8193) + "\"",
        R"("notes":"\u0007")",
        R"("tags":")" + long_text(3) + "\"",
        R"("tags":[")" + long_text(201) + "\"]",
        R"("tags":[1])",
        R"("tags":[)" + many + "]",
        R"("lowHz":5,"highHz":5)",
        R"("lowHz":-100000001,"highHz":5)",
        R"("usedNs":"-1")",
        R"("id":"0")",
        R"("id":"99999999999999999999")",
        R"("notch":true)",
        R"("notch":{"autoNotch":true})",
        R"("notch":{"autoNotch":true,"notches":[{"offsetHz":1,"widthHz":0,"depthDb":30,"on":true}]})",
        R"("scanLists":[{"name":"Watch"}])",
        R"("scanLists":["Watch"])",
    };
    for (const std::string& field : bad) {
        const std::string item = R"({"hz":1000000,"mode":"am",)" + field + "}";
        CHECK(rig.no("saveMemory", save_args(item, now)).code == code::kBadArgs);
    }
    CHECK(rig.no("saveMemory", save_args(R"({"hz":1.5,"mode":"am"})", now)).code == code::kBadArgs);
    CHECK(rig.no("saveMemory", save_args(R"({"mode":"am"})", now)).code == code::kBadArgs);
    CHECK(rig.no("saveMemory", save_args("[]", now)).code == code::kBadArgs);
    CHECK(desk.read().revision == now);
    rig.ok("saveMemory",
           save_args(R"({"hz":1000000,"mode":"am","notes":"two\nlines","name":"H\u00f6he"})", now));
}

TEST_CASE("An import shows what it would add, and then adds it", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    const Command seen = rig.ok("importMemories", import_args(kChirp, false));
    CHECK(revision(seen) == now);
    CHECK(*seen.get_i64("added") == 1);
    CHECK(*seen.get_i64("skipped") == 1);
    REQUIRE(items(seen, "preview").size() == 1);
    CHECK_FALSE(items(seen, "preview")[0].has("id"));
    CHECK(*items(seen, "problems")[0].get_string("what") == "Harbour");
    CHECK(desk.read().revision == now);

    // Changed in between: what is there already is looked for again.
    desk.edit([](ui::MemoryBook& book) { ui::delete_memory(book, 1); });
    const Command done = rig.ok("importMemories", import_args(kChirp, true));
    CHECK(*done.get_i64("added") == 2);
    CHECK(items(done, "preview")[0].has("id"));
    CHECK(desk.read().revision == revision(done));
    CHECK(desk.read().book.memories.size() == 3);
    CHECK(rig.told(revision(done)));

    // Nothing new writes nothing.
    const Command none = rig.ok("importMemories", import_args(kChirp, true));
    CHECK(*none.get_i64("added") == 0);
    CHECK(revision(none) == revision(done));
}

TEST_CASE("An import holds a file to the bounds of an item", "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    Rig rig(desk.file);
    ui::MemoryBook book;
    ui::Memory good;
    good.name = "Good";
    good.freq_hz = 1'000'000;
    good.mode = "am";
    ui::add_memory(book, good, 1);
    ui::Memory loud = good;
    loud.name = std::string(kMostMemoryName + 1, 'n');
    ui::add_memory(book, loud, 1);
    const Command seen =
        rig.ok("importMemories", import_args(ui::memory_book_to_json(book), false, "m.json"));
    CHECK(*seen.get_i64("added") == 1);
    CHECK(*seen.get_i64("skipped") == 1);

    std::string crowd = R"({"format":"revenant-memories","version":1,"memories":[)";
    for (std::size_t i = 0; i <= kMostImported; ++i) {
        crowd += i == 0 ? "{}" : ",{}";
    }
    CHECK(rig.no("importMemories", import_args(crowd + "]}", false, "m.json")).code ==
          code::kRefused);
    CHECK(rig.no("importMemories", import_args("nothing in here", true, "x.txt")).code ==
          code::kRefused);
    // Longer than a frame may be today, so the table is asked and not the part.
    const auto import = std::ranges::find(memories_operations(), "importMemories", &Operation::op);
    REQUIRE(import != memories_operations().end());
    const auto data = std::ranges::find(import->arguments, "data", &Argument::name);
    REQUIRE(data != import->arguments.end());
    CHECK(data->most == static_cast<double>(kMostImportText));
    CHECK(rig.no("importMemories", R"({"name":"a.csv","data":"QQ","commit":true})").code ==
          code::kBadArgs);
    CHECK(desk.read().book.memories.size() == 2);
}

TEST_CASE("An export holds what was asked for", "[gateway][memories]")
{
    const Desk desk;
    desk.stock();
    Rig rig(desk.file);
    const Command all = rig.ok("exportMemories", R"({"format":"json"})");
    CHECK(*all.get_string("name") == "revenant-memories.json");
    const auto book = ui::memory_book_from_json(decoded(all));
    REQUIRE(book);
    CHECK(book->book.memories.size() == 2);

    const Command one = rig.ok("exportMemories", R"({"format":"chirp","ids":["2","99"]})");
    CHECK(*one.get_string("name") == "revenant-memories.csv");
    CHECK(decoded(one).find("Airfield") != std::string::npos);
    CHECK(decoded(one).find("Harbour") == std::string::npos);
    CHECK(rig.no("exportMemories", R"({"format":"json","ids":["99"]})").code == code::kRefused);
}

TEST_CASE("The file is kept as it was before the gateway, and before an import",
          "[gateway][memories]")
{
    const Desk desk;
    const std::string first = desk.stock();
    Rig rig(desk.file);
    rig.ok("importMemories", import_args(kChirp, false));
    CHECK(folder(desk) == Names{"memories.json"});
    const Command saved =
        rig.ok("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", first));
    CHECK(ui::read_memory_file(ui::before_gateway_path(desk.file))->revision == first);
    CHECK_FALSE(fs::exists(ui::before_import_path(desk.file)));

    // Another run of the gateway keeps the first copy.
    Rig again(desk.file);
    again.ok("importMemories", import_args(kChirp, true));
    CHECK(ui::read_memory_file(ui::before_gateway_path(desk.file))->revision == first);
    CHECK(ui::read_memory_file(ui::before_import_path(desk.file))->revision == revision(saved));
}

TEST_CASE("A write that fails is refused by name and changes nothing", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    const std::string before = desk.text();
    ui::MemoryWriteStep at = ui::MemoryWriteStep::HalfNew;
    Rig rig(desk.file, [&](ui::MemoryWriteStep step) { return step == at ? 112UL : 0UL; });
    const auto all_refused = [&](std::string_view why) {
        for (const Refusal& refusal :
             {rig.no("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", now)),
              rig.no("deleteMemory", delete_args("1", now)),
              rig.no("importMemories", import_args(kChirp, true))}) {
            INFO(refusal.message);
            CHECK(refusal.code == code::kRefused);
            CHECK(refusal.message.find(why) != std::string::npos);
        }
        CHECK(desk.text() == before);
        CHECK(folder(desk) == Names{"memories.json"});
        CHECK(items(rig.ok("listMemories")).size() == 2);
    };
    SECTION("a full disk") { all_refused("the disk is full"); }
    SECTION("no room for the copy")
    {
        at = ui::MemoryWriteStep::HalfCopy;
        all_refused("the copy memories.before-gateway.json could not be made (the disk is full)");
    }
    SECTION("a read-only file")
    {
        fs::permissions(desk.file, fs::perms::owner_write | fs::perms::group_write |
                                       fs::perms::others_write,
                        fs::perm_options::remove);
        const Command list = rig.ok("listMemories");
        CHECK_FALSE(*list.get_bool("writable"));
        CHECK(*list.get_string("fault") == "The memories file is read-only.");
        all_refused("the file is read-only");
        fs::permissions(desk.file, fs::perms::owner_write, fs::perm_options::add);
        CHECK_FALSE(rig.ok("listMemories").has("fault"));
    }
}

TEST_CASE("A newer program's file is shown as read-only and left alone", "[gateway][memories]")
{
    const Desk desk;
    const std::string text =
        R"({"format":"revenant-memories","version":2,"memories":[{"id":1,"name":"x"}]})";
    desk.put(text);
    Rig rig(desk.file);
    const Command list = rig.ok("listMemories");
    CHECK_FALSE(*list.get_bool("writable"));
    CHECK_FALSE(list.get_string("fault")->empty());
    const std::string now = revision(list);
    CHECK(rig.no("saveMemory", save_args(R"({"hz":1000000,"mode":"am"})", now)).code ==
          code::kRefused);
    CHECK(rig.no("deleteMemory", delete_args("1", now)).code == code::kRefused);
    CHECK(rig.no("importMemories", import_args(kChirp, true)).code == code::kRefused);
    CHECK(rig.no("importMemories", import_args(kChirp, false)).code == code::kRefused);
    rig.look();
    CHECK(desk.text() == text);
    CHECK(folder(desk) == Names{"memories.json"});
}

TEST_CASE("A memory deleted on one side and changed on the other is kept", "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    Rig rig(desk.file);
    SECTION("deleted by the client, changed by the desktop")
    {
        desk.edit([](ui::MemoryBook& book) { book.memories[0].name = "Port"; });
        CHECK(rig.no("deleteMemory", delete_args("1", now)).code == code::kRefused);
        CHECK(names(desk) == Names{"Port", "Airfield"});
    }
    SECTION("changed by the client, deleted by the desktop")
    {
        const std::string later =
            desk.edit([](ui::MemoryBook& book) { ui::delete_memory(book, 1); });
        constexpr std::string_view kItem =
            R"({"id":"1","name":"Port","hz":156800000,"mode":"nfm","createdNs":"1000000000000"})";
        CHECK(rig.no("saveMemory", save_args(kItem, now)).code == code::kRefused);
        const Command back = rig.ok("saveMemory", save_args(kItem, later));
        CHECK(names(desk) == Names{"Airfield", "Port"});
        CHECK(desk.read().book.memories[1].id == 1);
        CHECK(desk.read().book.memories[1].created == 1000);
        CHECK(revision(back) == desk.read().revision);
    }
}

TEST_CASE("What an older desktop writes stands, and the list from before is kept",
          "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    OldDesktop old(desk);
    auto rig = std::make_unique<Rig>(desk.file);
    const fs::path copy = desk.root / "memories.before-older-desktop.json";
    const std::string later = revision(
        rig->ok("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", now)));
    const std::string changed = revision(rig->ok(
        "saveMemory", save_args(R"({"id":"1","name":"Port","hz":156800000,"mode":"nfm"})", later)));
    const std::string before = desk.text();
    CHECK_FALSE(rig->ok("listMemories").has("overwritten"));
    CHECK_FALSE(fs::exists(copy));
    const auto kept = [&] { return ui::read_memory_file(copy).value().book.memories.size(); };

    SECTION("saved without knowing the client's new memory")
    {
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Harbour", "Airfield"});
        CHECK(kept() == 3);
        CHECK(rig->told(desk.read().revision));
        const Command list = rig->ok("listMemories");
        const auto over = object_arg(list, "overwritten");
        REQUIRE(over);
        CHECK(over->get_string("copy") == "memories.before-older-desktop.json");
        CHECK(over->has("atNs"));
        REQUIRE(rig->log.size() == 1);
        CHECK(rig->log[0].find("memories.before-older-desktop.json") != std::string::npos);
        // The client's old revision does not fit any more.
        CHECK(rig->no("deleteMemory", delete_args("1", changed)).code == code::kRefused);
    }
    SECTION("deleted what the client had changed")
    {
        ui::delete_memory(old.book, 1);
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Airfield"});
        // Nor does it come back with the next start, or the next write.
        rig = std::make_unique<Rig>(desk.file);
        rig->look();
        CHECK(names(desk) == Names{"Airfield"});
        CHECK_FALSE(rig->ok("listMemories").has("overwritten"));
        rig->ok("saveMemory",
                save_args(R"({"name":"Next","hz":7200000,"mode":"lsb"})", desk.read().revision));
        CHECK(names(desk) == Names{"Airfield", "Next"});
        CHECK(kept() == 3);
    }
    SECTION("the same file read twice")
    {
        old.save();
        rig->look();
        old.save();
        rig->look();
        rig->look();
        CHECK(rig->log.size() == 1);
        CHECK(kept() == 3);
        // Another change at the old desktop is no loss of anybody's either.
        old.book.memories[0].notes = "Busy";
        old.save();
        rig->look();
        CHECK(rig->log.size() == 1);
        CHECK(kept() == 3);
    }
    SECTION("seen before an import writes to the file")
    {
        old.save();
        rig->ok("importMemories", import_args(kChirp, true));
        CHECK(names(desk) == Names{"Harbour", "Airfield", "Repeater"});
        CHECK(kept() == 3);
        CHECK(rig->log.size() == 1);
    }
    SECTION("and where the copy cannot be written it says so")
    {
        fs::create_directories(copy / "in the way");
        old.save();
        rig->look();
        const Command list = rig->ok("listMemories");
        const auto over = object_arg(list, "overwritten");
        REQUIRE(over);
        CHECK_FALSE(over->has("copy"));
        REQUIRE(rig->log.size() == 1);
        CHECK(rig->log[0].find("could not be kept") != std::string::npos);
        CHECK(folder(desk) == std::vector<std::string>{"memories.before-gateway.json",
                                                       "memories.before-older-desktop.json",
                                                       "memories.json"});
    }
}

TEST_CASE("A reply is never larger than a client's queue", "[gateway][memories]")
{
    const Desk desk;
    desk.edit([](ui::MemoryBook& book) {
        for (int i = 0; i < 500; ++i) {
            ui::Memory memory;
            memory.name = std::to_string(i);
            memory.freq_hz = 1'000'000 + i;
            memory.mode = "am";
            memory.notes = std::string(7000, 'n');
            ui::add_memory(book, memory, 1);
        }
    });
    Rig rig(desk.file);
    const std::string now = desk.read().revision;
    CHECK(rig.no("listMemories", "{}").code == code::kRefused);
    CHECK(rig.no("exportMemories", R"({"format":"json"})").code == code::kRefused);
    CHECK(rig.no("saveMemory", save_args(R"({"hz":1000000,"mode":"am"})", now)).code ==
          code::kRefused);
    std::string ids = "\"1\"";
    for (int i = 2; i <= 500; ++i) {
        ids += std::format(",\"{}\"", i);
    }
    CHECK(rig.no("deleteMemory", std::format(R"({{"ids":[{}],"revision":"{}"}})", ids, now)).code ==
          code::kRefused);
    CHECK(desk.read().revision == now);
    // Fewer do go, which is the way back to a list that can be sent.
    // The replies are longer than ok() reads.
    CHECK(rig.bench.send("deleteMemory",
                         std::format(R"({{"ids":[{}],"revision":"{}"}})",
                                     ids.substr(0, ids.find(",\"200\"")), now)));
    CHECK(desk.read().book.memories.size() == 301);
    const auto list = rig.bench.send("listMemories");
    REQUIRE(list);
    CHECK(list->json.size() > 2'000'000);
    CHECK(list->json.size() <= kMostMemoryReply);
}
