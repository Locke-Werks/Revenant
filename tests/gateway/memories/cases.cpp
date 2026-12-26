#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/memories/wire.h"

namespace revenant::gateway::fixtures {

namespace {

constexpr std::string_view kBefore = "9ae16a3b2f90404f";
constexpr std::string_view kAfter = "c3a5c85c97cb3127";
constexpr std::int64_t kNoon = kNoonNs / 1'000'000'000;

[[nodiscard]] ui::Memory harbour()
{
    ui::Memory out;
    out.id = 7;
    out.name = "Harbour";
    out.freq_hz = 156'800'000;
    out.mode = "nfm";
    out.passband_low = -6000;
    out.passband_high = 6000;
    out.tags = {"marine"};
    out.notes = "Calling channel";
    out.group = "Coast";
    out.created = kNoon;
    out.used = kNoon + 60;
    return out;
}

[[nodiscard]] ui::Memory airfield()
{
    ui::Memory out;
    out.id = 8;
    out.name = "Airfield";
    out.freq_hz = 118'300'000;
    out.mode = "am";
    ui::NotchSetup notch;
    notch.auto_notch = true;
    notch.notches[0] = {true, 1000, 30.0, 100};
    out.notch_setup = notch;
    out.created = kNoon;
    return out;
}

[[nodiscard]] std::string list(bool overwritten = false)
{
    MemoryList out;
    out.revision = kBefore;
    out.path = "C:/revenant/memories.json";
    out.writable = true;
    out.book.memories = {harbour(), airfield()};
    ui::ScanList picked;
    picked.name = "Watch";
    picked.members = {7, 8};
    ui::ScanList range;
    range.name = "Marine";
    range.kind = ui::ScanList::Kind::Range;
    range.low_hz = 156'000'000;
    range.high_hz = 162'000'000;
    range.step_hz = 25'000;
    range.mode = "nfm";
    out.book.scan_lists = {picked, range};
    ui::BandPreset preset;
    preset.key = "nfm|marine";
    preset.passband_low = -8000;
    preset.passband_high = 8000;
    preset.updated = kNoon;
    out.book.band_presets = {preset};
    if (overwritten) {
        out.overwritten = kNoon;
        out.copy = "memories.before-older-desktop.json";
    }
    return memory_list_json(out);
}

[[nodiscard]] std::string imported(bool commit)
{
    ui::Memory entry;
    entry.id = commit ? 9 : 0;
    entry.name = "Repeater";
    entry.freq_hz = 146'940'000;
    entry.mode = "nfm";
    entry.created = commit ? kNoon : 0;
    return memories_imported_json(
        commit ? kAfter : kBefore,
        {.format = "CHIRP CSV",
         .added = {entry},
         .skipped = {{3, "Harbour", "already in the list at 156.800 MHz"}}});
}

}  // namespace

void add_memories(Cases& cases)
{
    cases.valid("listMemories", "{}", list());
    cases.commands.push_back(
        {"listMemories, written over by an older desktop", "listMemories", "{}", list(true), ""});

    cases.valid("saveMemory",
                R"({"item":{"id":"7","name":"Harbour","hz":156800000,"mode":"nfm","lowHz":-6000,)"
                R"("highHz":6000,"tags":["marine"],"notes":"Calling channel","group":"Coast"},)"
                R"("revision":"9ae16a3b2f90404f"})",
                memory_saved_json(kAfter, harbour()));
    cases.valid("saveMemory",
                R"({"item":{"name":"Airfield","hz":118300000,"mode":"am","notch":{"autoNotch":true,)"
                R"("notches":[{"offsetHz":1000,"widthHz":100,"depthDb":30,"on":true}]}},)"
                R"("revision":"9ae16a3b2f90404f"})",
                memory_saved_json(kAfter, airfield()));
    // Put back after an older desktop gave its id to another.
    ui::Memory again = airfield();
    again.id = 1'767'268'800'000'000;
    cases.valid("saveMemory",
                R"({"item":{"id":"8","name":"Airfield","hz":118300000,"mode":"am","notch":)"
                R"({"autoNotch":true,"notches":[{"offsetHz":1000,"widthHz":100,"depthDb":30,)"
                R"("on":true}]},"createdNs":"1767268800000000000","scanLists":[]},)"
                R"("revision":"9ae16a3b2f90404f"})",
                memory_saved_json(kAfter, again));
    cases.invalid("saveMemory-no-revision", "saveMemory",
                  R"({"item":{"hz":118300000,"mode":"am"}})");
    cases.invalid("saveMemory-hz", "saveMemory",
                  R"({"item":{"hz":0,"mode":"am"},"revision":"0"})");
    cases.invalid("saveMemory-mode", "saveMemory",
                  R"({"item":{"hz":118300000,"mode":"fm"},"revision":"0"})");
    cases.invalid("saveMemory-one-edge", "saveMemory",
                  R"({"item":{"hz":118300000,"mode":"am","lowHz":-4000},"revision":"0"})");
    cases.invalid("saveMemory-numeric-id", "saveMemory",
                  R"({"item":{"id":7,"hz":118300000,"mode":"am"},"revision":"0"})");

    cases.valid("deleteMemory", R"({"ids":["7"],"revision":"9ae16a3b2f90404f"})",
                memories_deleted_json(kAfter, {{harbour(), {{"Watch", 0}}}}));
    cases.valid("deleteMemory", R"({"ids":["8"],"revision":"9ae16a3b2f90404f"})",
                memories_deleted_json(kAfter, {{airfield(), {}}}));
    cases.invalid("deleteMemory-none", "deleteMemory", R"({"ids":[],"revision":"0"})");
    cases.invalid("deleteMemory-id", "deleteMemory", R"({"ids":["seven"],"revision":"0"})");

    constexpr std::string_view kData =
        "TG9jYXRpb24sTmFtZSxGcmVxdWVuY3ksTW9kZQoxLFJlcGVhdGVyLDE0Ni45NDAwMDAsRk0K";
    const std::string data(kData);
    cases.valid("importMemories",
                R"({"name":"radio.csv","data":")" + data + R"(","commit":false})", imported(false));
    cases.valid("importMemories",
                R"({"name":"radio.csv","data":")" + data + R"(","commit":true})", imported(true));
    cases.invalid("importMemories-base64", "importMemories",
                  R"({"name":"radio.csv","data":"not base64","commit":false})");
    cases.invalid("importMemories-commit", "importMemories",
                  R"({"name":"radio.csv","data":""})");

    cases.valid("exportMemories", R"({"format":"chirp","ids":["7"]})",
                memories_exported_json("revenant-memories.csv",
                                       ui::export_chirp_csv({harbour()}).text, {}));
    cases.invalid("exportMemories-format", "exportMemories", R"({"format":"xml"})");
    cases.invalid("exportMemories-ids", "exportMemories", R"({"format":"json","ids":[]})");

    cases.event("memories", memories_event(kAfter));
}

}  // namespace revenant::gateway::fixtures
