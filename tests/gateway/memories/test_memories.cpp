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
#include "tools/gateway/parts/memories/changes.h"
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

    explicit Rig(const fs::path& path, ui::MemoryWriteHook step = {})
        : part(make_memories({path, std::move(step)})), bench(*part)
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
    CHECK_FALSE(items(gone)[1].has("scanLists"));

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
                  R"("highHz":5000,"createdNs":"5000000000","usedNs":"9000000000",)"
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
        CHECK(desk.read().book.memories[1].id == 3);
        CHECK(desk.read().book.memories[1].created == 1000);
        CHECK(revision(back) == desk.read().revision);
    }
}

TEST_CASE("What clients did is laid again over an older desktop's file", "[gateway][memories]")
{
    const Desk desk;
    std::string now = desk.stock();
    OldDesktop old(desk);
    auto rig = std::make_unique<Rig>(desk.file);
    now = revision(rig->ok(
        "saveMemory", save_args(R"({"id":"1","name":"Port","hz":156800000,"mode":"nfm"})", now)));
    now = revision(rig->ok(
        "saveMemory",
        save_args(R"({"name":"New","hz":7100000,"mode":"lsb",)"
                  R"("scanLists":[{"name":"Watch","position":0}]})",
                  now)));

    SECTION("beside what its user did")
    {
        old.book.memories[0].notes = "Busy";
        old.book.memories[1].name = "Tower";
        old.save();
        CHECK(names(desk) == Names{"Harbour", "Tower"});
        rig->look();
        CHECK(names(desk) == Names{"Port", "Tower", "New"});
        const ui::MemoryFile file = desk.read();
        CHECK(file.book.memories[0].notes == "Busy");
        CHECK(file.book.scan_lists[0].members == std::vector<std::uint64_t>{3, 1, 2});
        CHECK_FALSE(file.older_writer);
        CHECK(rig->told(file.revision));

        // And after its next change, which knows nothing of this either.
        old.book.memories[1].name = "Airfield tower";
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield tower", "New"});
        // Quiet from then on.
        const std::string still = desk.text();
        rig->look();
        rig->look();
        CHECK(desk.text() == still);
    }
    SECTION("where both changed one field its user's holds")
    {
        old.book.memories[0].name = "Marina";
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Marina", "Airfield", "New"});
    }
    SECTION("by another run of the gateway")
    {
        rig.reset();
        old.save();
        rig = std::make_unique<Rig>(desk.file);
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield", "New"});
    }
    SECTION("before the next change of a client, which hides whose file it was")
    {
        old.save();
        rig->ok("saveMemory",
                save_args(R"({"name":"Newer","hz":7200000,"mode":"lsb"})", desk.read().revision));
        CHECK(names(desk) == Names{"Port", "Airfield", "New", "Newer"});
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield", "New", "Newer"});
    }
    SECTION("but not what a newer desktop deleted since")
    {
        desk.edit([](ui::MemoryBook& book) { ui::delete_memory(book, 3); });
        rig->look();
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield"});
    }
    SECTION("nor what a client deleted")
    {
        now = revision(rig->ok("deleteMemory", delete_args("2", now)));
        rig->ok("deleteMemory", delete_args("3", now));
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port"});
        CHECK(desk.read().book.scan_lists[0].members == std::vector<std::uint64_t>{1});
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port"});
    }
    SECTION("a change outlasts a delete, whoever made which")
    {
        rig->ok("deleteMemory", delete_args("2", now));
        old.book.memories[1].name = "Tower";
        ui::delete_memory(old.book, 1);
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Tower", "Port", "New"});
    }
    SECTION("and a delete in the older desktop holds over nothing")
    {
        ui::delete_memory(old.book, 2);
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "New"});
    }
    SECTION("under another id where the older desktop gave it away")
    {
        ui::Memory other;
        other.name = "Its own";
        other.freq_hz = 14'200'000;
        other.mode = "usb";
        ui::add_memory(old.book, other, 5);
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield", "Its own", "New"});
        const ui::MemoryFile file = desk.read();
        CHECK(file.book.memories[2].id == 3);
        CHECK(file.book.memories[3].id == 4);
        CHECK(file.book.next_id == 5);
    }
    SECTION("once for a station its user saved as well")
    {
        ui::Memory same;
        same.name = "new";
        same.freq_hz = 7'100'000;
        same.mode = "lsb";
        ui::add_memory(old.book, same, 5);
        old.save();
        rig->look();
        CHECK(names(desk) == Names{"Port", "Airfield", "new"});
    }
}

TEST_CASE("The gateway does not fight a program that keeps writing the old file",
          "[gateway][memories]")
{
    const Desk desk;
    const std::string now = desk.stock();
    const OldDesktop old(desk);
    Rig rig(desk.file);
    rig.ok("saveMemory", save_args(R"({"name":"New","hz":7100000,"mode":"lsb"})", now));
    int laid = 0;
    for (int i = 0; i < 20; ++i) {
        old.save();
        rig.look();
        laid += names(desk).size() == 3 ? 1 : 0;
    }
    CHECK(laid == 5);
    // It is only put off.
    rig.clock += 61s;
    rig.look();
    CHECK(names(desk) == Names{"Harbour", "Airfield", "New"});
}

TEST_CASE("The remembered changes are bounded and survive a broken file", "[gateway][memories]")
{
    const Desk desk;
    ui::MemoryBook before;
    ui::MemoryBook after;
    for (std::size_t i = 0; i < kMostChanges + 100; ++i) {
        ui::Memory memory;
        memory.name = std::to_string(i);
        memory.freq_hz = 1'000'000;
        memory.mode = "am";
        ui::add_memory(after, memory, 1);
    }
    ClientChanges changes;
    note_changes(changes, before, after, 100);
    ui::MemoryBook newest = after;
    newest.memories.back().name = "last";
    note_changes(changes, after, newest, 200);

    ChangesFile file(desk.file);
    file.keep(changes, 300);
    CHECK(file.changes().size() == kMostChanges);
    CHECK(file.changes().back().now->name == "last");
    const fs::path kept = desk.root / "memories.gateway-changes.json";
    CHECK(fs::file_size(kept) <= kMostChangesBytes + 1000);
    CHECK(ChangesFile(desk.file).changes().size() == kMostChanges);

    // Quick with as many as there can be.
    ui::MemoryBook empty;
    ClientChanges full = file.changes();
    const auto start = std::chrono::steady_clock::now();
    CHECK(lay_changes(full, empty));
    CHECK(empty.memories.size() == kMostChanges);
    CHECK(std::chrono::steady_clock::now() - start < 2s);

    // A month later there is nothing left, and no file.
    file.keep(file.changes(), 300 + kChangesKept);
    CHECK(file.changes().empty());
    CHECK_FALSE(fs::exists(kept));

    std::ofstream(kept, std::ios::binary) << "{ half";
    CHECK(ChangesFile(desk.file).changes().empty());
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
