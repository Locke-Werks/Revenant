// Recordings, the engine's capture and its settings, on a folder of the test's
// own and a map for the desktop's settings. Most of it is what a client must not
// be able to reach.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/gateway/support/hostile.h"
#include "tests/support/temp_path.h"
#include "tools/gateway/parts/library/capture.h"
#include "tools/gateway/parts/library/folders.h"
#include "tools/gateway/parts/library/part.h"
#include "tools/gateway/parts/library/recordings.h"

using namespace revenant;
using namespace revenant::gateway;
using revenant::gateway::test::FakeBench;

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kReplayQuery = "?from=1767268800000000000&to=1767268805000000000&pace=1";

// The desktop's stored settings, a folder of recordings, one outside it, and a
// capture folder.
struct Desk {
    fs::path root = fs::weakly_canonical(revenant::test::unique_temp_path("gateway-library"));
    fs::path tapes = root / "tapes";
    fs::path outside = root / "outside";
    fs::path capture = root / "capture";
    std::map<std::string, std::string> stored;
    std::string unwritable;
    std::optional<launch::CaptureChoice> running;

    Desk()
    {
        for (const fs::path& folder : {tapes / "deeper", outside, capture / "inner"}) {
            fs::create_directories(folder);
        }
        stored["capture/folder"] = capture.string();
    }
    Desk(const Desk&) = delete;
    Desk& operator=(const Desk&) = delete;
    ~Desk()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    LibraryConfig config()
    {
        LibraryConfig out;
        out.read = [this](std::string_view group, std::string_view name) {
            const auto it = stored.find(std::format("{}/{}", group, name));
            return it == stored.end() ? std::nullopt : std::optional(it->second);
        };
        out.write = [this](std::string_view name, const std::string& value) -> Status {
            if (name == unwritable) {
                return fail("the store is read only");
            }
            stored[std::format("capture/{}", name)] = value;
            return {};
        };
        out.default_capture_folder = (root / "default").generic_string();
        out.running = [this] { return running; };
        return out;
    }

    // Newest first, with the centre that was typed.
    void opened(const std::vector<std::pair<fs::path, std::string>>& files)
    {
        std::vector<std::string> entries;
        for (const auto& [path, center] : files) {
            entries.push_back(JsonObject()
                                  .add_string("path", path.generic_string())
                                  .add_string("center", center)
                                  .add_string("rate", center.empty() ? "" : "48000")
                                  .add_string("format", "")
                                  .str());
        }
        stored["recordings/recent"] = json_list(entries);
    }
};

void write_file(const fs::path& path, std::string_view bytes)
{
    std::ofstream(path, std::ios::binary) << bytes;
}

// One second at 48 kHz, cu8.
void write_sigmf(const fs::path& folder, const std::string& stem, const std::string& dataset = {})
{
    write_file(folder / (stem + ".sigmf-meta"),
               std::format(R"({{"global":{{"core:version":"1.0.0","core:datatype":"cu8",)"
                           R"("core:sample_rate":48000{}}},"captures":[{{"core:sample_start":0,)"
                           R"("core:frequency":7100000}}],"annotations":[]}})",
                           dataset.empty() ? "" : R"(,"core:dataset":)" + json_string(dataset)));
    write_file(folder / (stem + ".sigmf-data"), std::string(96'000, 'x'));
}

[[nodiscard]] Command parsed(const Answer<Outcome>& answer)
{
    INFO((answer ? std::string() : answer.error().message));
    REQUIRE(answer.has_value());
    auto out = as_args(answer->json);
    REQUIRE(out.has_value());
    return *out;
}

[[nodiscard]] std::vector<std::string> names(const Command& list, std::string_view key)
{
    std::vector<std::string> out;
    for (const Command& item : objects_arg(list, key).value()) {
        out.push_back(*item.get_string("name"));
    }
    std::ranges::sort(out);
    return out;
}

[[nodiscard]] std::string text(const Command& c, std::string_view key)
{
    return c.get_string(key).value_or("(none)");
}

[[nodiscard]] Command item_named(const Command& list, std::string_view name)
{
    for (const Command& item : objects_arg(list, "items").value()) {
        if (text(item, "name") == name) {
            return item;
        }
    }
    FAIL("no item " << name);
    return {};
}

// The address the engine gets, or the reason it does not, after "no: ".
[[nodiscard]] std::string stated(Part& part, FakeBench& bench, const std::string& file,
                                 const StatedValues& values)
{
    const auto answer = part.source_address(bench, file, values);
    REQUIRE(answer.has_value());
    if (answer->has_value()) {
        return **answer;
    }
    CHECK(answer->error().code == code::kRefused);
    return "no: " + answer->error().message;
}

// 16 bit, two channels, 48 kHz, 1000 samples, and no centre.
void write_wav(const fs::path& path)
{
    std::string out;
    const auto put = [&out](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
        }
    };
    out += "RIFF";
    put(36 + 4000, 4);
    out += "WAVEfmt ";
    put(16, 4);
    put(1, 2);
    put(2, 2);
    put(48'000, 4);
    put(192'000, 4);
    put(4, 2);
    put(16, 2);
    out += "data";
    put(4000, 4);
    write_file(path, out + std::string(4000, 'x'));
}

[[nodiscard]] bool opens(Part& part, FakeBench& bench, const std::string& uri)
{
    const auto answer = part.source_address(bench, uri, {});
    REQUIRE(answer.has_value());
    if (answer->has_value()) {
        CHECK(**answer == uri);
        return true;
    }
    CHECK(answer->error().code == code::kRefused);
    return false;
}

[[nodiscard]] std::string folder_args(const std::string& folder)
{
    return JsonObject().add_string("folder", folder).str();
}

[[nodiscard]] bool junction(const fs::path& link, const fs::path& target)
{
    return std::system(std::format("mklink /J \"{}\" \"{}\" >nul 2>&1", link.string(),
                                   target.string())
                           .c_str()) == 0;
}

}  // namespace

TEST_CASE("The published library examples are accepted or refused as they say", "[gateway][library]")
{
    fixtures::Cases cases;
    fixtures::add_library(cases);
    fixtures::check_cases(cases, library_operations());
}

TEST_CASE("A library with no config allows nothing", "[gateway][library]")
{
    const auto part = make_library();
    FakeBench bench(*part);
    const Command list = parsed(bench.send("listRecordings"));
    CHECK_FALSE(list.has("folder"));
    CHECK(objects_arg(list, "items")->empty());
    CHECK(objects_arg(list, "recent")->empty());
    CHECK_FALSE(opens(*part, bench, "file:///C:/Windows/win.ini?pace=1"));
    CHECK_FALSE(opens(*part, bench, "capture:///C:/capture" + std::string(kReplayQuery)));
    CHECK_FALSE(part->source_address(bench, "rtlsdr://0", {}).has_value());

    const Command settings = parsed(bench.send("captureSettings"));
    CHECK_FALSE(*settings.get_bool("on"));
    CHECK(text(settings, "folder").empty());
    CHECK_FALSE(bench.send("captureSettings", R"({"on":true})").has_value());
    CHECK_FALSE(bench.send("captureSettings", folder_args("C:\\capture")).has_value());
}

TEST_CASE("Recordings are listed as the desktop would open them", "[gateway][library]")
{
    Desk desk;
    write_sigmf(desk.tapes, "harbour");
    write_sigmf(desk.tapes, "elsewhere", (desk.outside / "secret.sigmf-data").generic_string());
    write_sigmf(desk.outside, "secret");
    write_file(desk.tapes / "typed.cu8", std::string(96'000, 'x'));
    write_file(desk.tapes / "Plain Tape.cu8", std::string(96'000, 'x'));
    write_file(desk.tapes / "notes.txt", "private");
    write_file(desk.tapes / "deeper" / "below.cu8", "xx");
    write_file(desk.tapes / "now.open.sigmf-data", "xx");
    write_file(desk.outside / "other.cu8", std::string(96'000, 'x'));
    desk.opened({{desk.tapes / "gone.cu8", "7.1"},
                 {desk.tapes / "typed.cu8", "7.1"},
                 {desk.outside / "other.cu8", "14.2"}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);

    const Command list = parsed(bench.send("listRecordings"));
    CHECK(text(list, "folder") == desk.tapes.string());
    CHECK_FALSE(*list.get_bool("truncated"));
    CHECK(names(list, "items") ==
          std::vector<std::string>{"Plain Tape.cu8", "elsewhere.sigmf-meta", "harbour.sigmf-meta",
                                   "typed.cu8"});
    CHECK(names(list, "recent") == std::vector<std::string>{"other.cu8", "typed.cu8"});

    const Command harbour = item_named(list, "harbour.sigmf-meta");
    CHECK(text(harbour, "bytes") == "96000");
    CHECK(text(harbour, "durationNs") == "1000000000");
    CHECK(text(harbour, "format") == "cu8");
    CHECK(*harbour.get_i64("centerHz") == 7'100'000);
    CHECK(*harbour.get_i64("sampleRate") == 48'000);
    CHECK_FALSE(harbour.has("refusal"));
    CHECK(opens(*part, bench, text(harbour, "uri")));

    // What was typed for it on the desktop goes with it.
    const Command typed = item_named(list, "typed.cu8");
    CHECK(*typed.get_i64("centerHz") == 7'100'000);
    CHECK(opens(*part, bench, text(typed, "uri")));

    // Nobody said where it was tuned, and a sidecar may not lead elsewhere.
    for (const char* name : {"Plain Tape.cu8", "elsewhere.sigmf-meta"}) {
        const Command item = item_named(list, name);
        CHECK(item.has("refusal"));
        CHECK_FALSE(item.has("uri"));
    }
    for (const Command& item : objects_arg(list, "recent").value()) {
        CHECK(opens(*part, bench, text(item, "uri")));
    }

    CHECK(names(parsed(bench.send("listRecordings", R"({"filter":"tape plain"})")), "items") ==
          std::vector<std::string>{"Plain Tape.cu8"});
    CHECK(names(parsed(bench.send("listRecordings", R"({"filter":"private"})")), "items").empty());
}

TEST_CASE("A field with no value is left out of a reply", "[gateway][library]")
{
    CHECK(recordings_json({}) == R"({"items":[],"recent":[],"truncated":false})");

    RecordingItem bare;
    bare.name = "a.raw";
    bare.refusal = "no";
    RecordingItem full;
    full.uri = "file:///C:/r/b.cu8";
    full.name = "b.cu8";
    full.bytes = 4;
    full.center_hz = 0;
    full.rate = 2;
    full.format = "cu8";
    full.duration_ns = 1'000'000'000;
    full.notes = {"n"};
    RecordingList list;
    list.folder = "C:/r";
    list.items = {bare, full};
    list.truncated = true;
    CHECK(recordings_json(list) ==
          R"({"folder":"C:\\r","items":[{"name":"a.raw","bytes":"0","notes":[],"refusal":"no"},)"
          R"({"uri":"file:///C:/r/b.cu8","name":"b.cu8","bytes":"4","centerHz":0,"sampleRate":2,)"
          R"("format":"cu8","durationNs":"1000000000","notes":["n"]}],"recent":[],"truncated":true})");

    launch::CaptureChoice choice;
    choice.folder = L"C:\\capture";
    choice.retain = "1G";
    choice.max_age = "60s";
    CHECK(capture_settings_json(choice, false) ==
          R"({"on":false,"folder":"C:\\capture","retainBytes":"1073741824","maxAgeSeconds":60,)"
          R"("problems":{},"needsRestart":false})");
    choice.folder = L"capture";
    choice.retain = "plenty";
    choice.max_age = "long";
    const auto wrong = as_args(capture_settings_json(choice, true));
    REQUIRE(wrong.has_value());
    CHECK_FALSE(wrong->has("retainBytes"));
    CHECK_FALSE(wrong->has("maxAgeSeconds"));
    const auto problems = object_arg(*wrong, "problems");
    REQUIRE(problems.has_value());
    for (const char* field : {"folder", "retainBytes", "maxAgeSeconds"}) {
        CHECK(problems->has(field));
    }
}

TEST_CASE("The list of recordings is bounded", "[gateway][library]")
{
    Desk desk;
    for (std::size_t i = 0; i < kMostRecordings + 3; ++i) {
        write_file(desk.tapes / std::format("{:04}.cu8", i), "xx");
    }
    desk.opened({{desk.tapes / "0001.cu8", "7.1"}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const Command list = parsed(bench.send("listRecordings"));
    CHECK(objects_arg(list, "items")->size() == kMostRecordings);
    CHECK(*list.get_bool("truncated"));
}

TEST_CASE("What the desktop stored is read whatever it is", "[gateway][library]")
{
    CHECK(recent_from("").empty());
    CHECK(recent_from("[").empty());
    CHECK(recent_from("[1,2]").empty());
    CHECK(recent_from(R"({"path":"C:/a.wav"})").empty());
    CHECK(recent_from(R"([{"path":5},{"path":""},{"path":"C:/a.wav"}])").size() == 1);
    std::string many = "[";
    for (int i = 0; i < 40; ++i) {
        many += std::format(R"({}{{"path":"C:/{}.wav"}})", i == 0 ? "" : ",", i);
    }
    CHECK(recent_from(many + "]").size() == ui::kRecentRecordingsKept);
}

TEST_CASE("Only an address from the list opens a file", "[gateway][library]")
{
    Desk desk;
    write_sigmf(desk.tapes, "harbour");
    write_file(desk.outside / "other.cu8", std::string(96'000, 'x'));
    write_file(desk.tapes / "deeper" / "below.cu8", std::string(96'000, 'x'));
    write_file(desk.tapes / "long name of a tape.cu8", std::string(96'000, 'x'));
    desk.opened({{desk.tapes / "long name of a tape.cu8", "7.1"}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);

    const std::string tapes = desk.tapes.generic_string();
    const std::string good = "file:///" + tapes + "/harbour.sigmf-meta?pace=1";
    REQUIRE(opens(*part, bench, good));
    const std::string raw_query = "?rate=48000&format=cu8&center=7100000&pace=1";
    REQUIRE(opens(*part, bench, "file:///" + tapes + "/long name of a tape.cu8" + raw_query));

    const std::string root = desk.root.generic_string();
    const std::vector<std::string> hostile = {
        "file:",
        "file://",
        "file:///",
        "file:///?pace=1",
        "file:///" + tapes,
        "file:///" + tapes + "/?pace=1",
        // Out of the folder, or by a way round.
        "file:///" + root + "/outside/other.cu8" + raw_query,
        "file:///" + tapes + "/../outside/other.cu8" + raw_query,
        "file:///" + tapes + "/..%2Foutside%2Fother.cu8" + raw_query,
        "file:///" + tapes + "/..%5Coutside%5Cother.cu8" + raw_query,
        "file:///" + tapes + "/deeper/below.cu8" + raw_query,
        "file:///" + tapes + "/deeper/../harbour.sigmf-meta?pace=1",
        "file:///" + tapes + "/./harbour.sigmf-meta?pace=1",
        "file:///" + tapes + "//harbour.sigmf-meta?pace=1",
        // The same file, spelled as the list never does.
        "file:///" + tapes + "/%68arbour.sigmf-meta?pace=1",
        "file:///" + tapes + "/harbour.sigmf-meta",
        "file:///" + tapes + "/harbour.sigmf-meta.?pace=1",
        "file:///" + tapes + "/harbour.sigmf-meta ?pace=1",
        "file:///" + tapes + "/HARBOUR.sigmf-meta?pace=1",
        "FILE:///" + tapes + "/harbour.sigmf-meta?pace=1",
        "file:" + tapes + "/harbour.sigmf-meta?pace=1",
        "file://localhost/" + tapes + "/harbour.sigmf-meta?pace=1",
        "file:///" + tapes + "/LONGNA~1.CU8" + raw_query,
        // Streams, devices, shares and other prefixes.
        "file:///" + tapes + "/harbour.sigmf-meta:hidden?pace=1",
        "file:///" + tapes + "/harbour.sigmf-meta::$DATA?pace=1",
        "file:///" + tapes + "/NUL?pace=1",
        "file:///" + tapes + "/COM1.cu8" + raw_query,
        "file:////./PhysicalDrive0?pace=1",
        "file:////?/" + tapes + "/harbour.sigmf-meta?pace=1",
        "file://192.0.2.1/share/harbour.sigmf-meta?pace=1",
        "file://192.0.2.1/share/long name of a tape.cu8" + raw_query,
        "file:////192.0.2.1/share/harbour.sigmf-meta?pace=1",
        // Broken escapes, bytes that are no text, and a cut name.
        "file:///" + tapes + "/harbour.sigmf-meta%?pace=1",
        "file:///" + tapes + "/harbour.sigmf-meta%zz?pace=1",
        "file:///" + tapes + "/harbour.sigmf-meta%00.cu8?pace=1",
        "file:///" + tapes + "/\xff\xfe.cu8" + raw_query,
        std::string("file:///") + tapes + "/harbour.sigmf-meta" + std::string(1, '\0') + "?pace=1",
        "file:///" + tapes + "/" + std::string(5000, 'a') + ".cu8" + raw_query,
        // Arguments the list does not give.
        good + "&loop=1",
        good + "&meta=" + root + "/outside/x.sigmf-meta",
        good + "&pace=1",
        good + "#x",
        "file:///" + tapes + "/harbour.sigmf-meta?pace=0",
        "file:///" + tapes + "/long name of a tape.cu8?rate=48000&format=cu8&center=1&pace=1",
    };
    const StatedValues all{.center_hz = 7'100'000, .rate = 48'000, .format = "cu8"};
    for (const std::string& uri : hostile) {
        INFO(uri);
        CHECK_FALSE(opens(*part, bench, uri));
        // Nor with values, as it is or bare. Two of the bare ones are what the
        // list has.
        const std::string bare = uri.substr(0, uri.find('?'));
        if (bare != "file:///" + tapes + "/harbour.sigmf-meta" &&
            bare != "file:///" + tapes + "/long name of a tape.cu8") {
            CHECK(stated(*part, bench, bare, all).starts_with("no: Only a recording"));
        }
        if (uri.contains('?')) {
            CHECK(stated(*part, bench, uri, all).starts_with("no: Only a recording"));
        }
    }

    // Gone from the disk, or from what the desktop allows.
    fs::remove(desk.tapes / "harbour.sigmf-data");
    CHECK_FALSE(opens(*part, bench, good));
    write_sigmf(desk.tapes, "harbour");
    CHECK(opens(*part, bench, good));
    desk.opened({{desk.outside / "other.cu8", "7.1"}});
    CHECK_FALSE(opens(*part, bench, good));
}

TEST_CASE("What a file does not state can be said when it is opened", "[gateway][library]")
{
    Desk desk;
    write_sigmf(desk.tapes, "harbour");
    write_file(desk.tapes / "slow.sigmf-meta",
               R"({"global":{"core:version":"1.0.0","core:datatype":"cu8"},"captures":)"
               R"([{"core:sample_start":0,"core:frequency":7100000}],"annotations":[]})");
    write_file(desk.tapes / "slow.sigmf-data", std::string(96'000, 'x'));
    write_wav(desk.tapes / "evening.wav");
    write_file(desk.tapes / "plain.cu8", std::string(96'000, 'x'));
    write_file(desk.tapes / "odd.cs16", std::string(4001, 'x'));
    write_file(desk.tapes / "bare 100%.raw", std::string(96'000, 'x'));
    write_file(desk.tapes / "half.raw", std::string(96'000, 'x'));
    write_file(desk.tapes / "unlisted.raw", std::string(96'000, 'x'));
    desk.opened({{desk.tapes / "bare 100%.raw", ""}, {desk.tapes / "half.raw", "7.1"}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const std::string tapes = "file:///" + desk.tapes.generic_string();

    const Command list = parsed(bench.send("listRecordings"));
    const auto needs = [&](std::string_view key, std::string_view name) {
        for (const Command& item : objects_arg(list, key).value()) {
            if (text(item, "name") == name) {
                CHECK(item.has("needs") == item.has("file"));
                CHECK_FALSE((item.has("needs") && item.has("uri")));
                CHECK((!item.has("needs") || item.has("refusal")));
                return texts_arg(item, "needs").value_or(std::vector<std::string>{});
            }
        }
        FAIL("no item " << name);
        return std::vector<std::string>{};
    };
    using Needs = std::vector<std::string>;
    CHECK(needs("items", "harbour.sigmf-meta").empty());
    CHECK(needs("items", "slow.sigmf-meta") == Needs{"sampleRate"});
    CHECK(needs("items", "evening.wav") == Needs{"centerHz"});
    CHECK(needs("items", "plain.cu8") == Needs{"centerHz", "sampleRate"});
    CHECK(needs("recent", "bare 100%.raw") == Needs{"centerHz", "sampleRate", "format"});
    // The desktop's user typed the others.
    CHECK(needs("recent", "half.raw") == Needs{"format"});
    CHECK(text(item_named(list, "evening.wav"), "file") == tapes + "/evening.wav");

    const std::string wav = tapes + "/evening.wav";
    const std::string raw = tapes + "/bare 100%25.raw";
    CHECK(stated(*part, bench, wav, {.center_hz = 7'150'000}) == wav + "?center=7150000&pace=1");
    CHECK(stated(*part, bench, tapes + "/slow.sigmf-meta", {.rate = 48'000}) ==
          tapes + "/slow.sigmf-meta?rate=48000&pace=1");
    CHECK(stated(*part, bench, tapes + "/half.raw", {.format = "cs16"}) ==
          tapes + "/half.raw?rate=48000&format=cs16&center=7100000&pace=1");
    CHECK(stated(*part, bench, raw, {.center_hz = 1, .rate = 96'000, .format = "cf32"}) ==
          raw + "?rate=96000&format=cf32&center=1&pace=1");

    // One of them is still not said, and the reason names it.
    CHECK(stated(*part, bench, raw, {.rate = 96'000, .format = "cf32"}).contains("centre"));
    CHECK(stated(*part, bench, raw, {.center_hz = 1, .format = "cf32"}).contains("rate"));
    CHECK(stated(*part, bench, raw, {.center_hz = 1, .rate = 96'000}).contains("format"));
    // Without any it is refused as it always was.
    CHECK(stated(*part, bench, wav, {}).starts_with("no: Only a recording"));

    // The file says otherwise.
    const std::string harbour = tapes + "/harbour.sigmf-meta";
    CHECK(stated(*part, bench, wav, {.center_hz = 7'150'000, .rate = 96'000})
              .contains("states 48000 S/s"));
    CHECK(stated(*part, bench, wav, {.center_hz = 7'150'000, .format = "cu8"})
              .contains("states cs16"));
    CHECK(stated(*part, bench, harbour, {.center_hz = 7'100'001}).contains("states a centre"));
    CHECK(stated(*part, bench, harbour, {.center_hz = 7'100'000, .rate = 48'000, .format = "cu8"}) ==
          harbour + "?pace=1");
    CHECK(stated(*part, bench, tapes + "/odd.cs16", {.center_hz = 1, .rate = 48'000})
              .contains("whole number"));

    // On the disk, but not on the list.
    CHECK(stated(*part, bench, tapes + "/unlisted.raw",
                 {.center_hz = 1, .rate = 96'000, .format = "cu8"})
              .starts_with("no: Only a recording"));
    CHECK(stated(*part, bench, "capture:///C:/capture" + std::string(kReplayQuery),
                 {.center_hz = 1})
              .starts_with("no: "));
}

TEST_CASE("A link is neither listed nor opened", "[gateway][library]")
{
    Desk desk;
    write_sigmf(desk.outside, "secret");
    write_file(desk.tapes / "real.cu8", std::string(96'000, 'x'));
    std::error_code error;
    fs::create_symlink(desk.outside / "secret.sigmf-meta", desk.tapes / "link.sigmf-meta", error);
    if (error) {
        SKIP("this user may not make links");
    }
    fs::create_symlink(desk.outside / "secret.sigmf-data", desk.tapes / "half.sigmf-data", error);
    write_sigmf(desk.tapes, "whole");
    fs::remove(desk.tapes / "whole.sigmf-data");
    fs::create_symlink(desk.outside / "secret.sigmf-data", desk.tapes / "whole.sigmf-data", error);
    desk.opened({{desk.tapes / "real.cu8", "7.1"}, {desk.tapes / "link.sigmf-meta", ""}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);

    const Command list = parsed(bench.send("listRecordings"));
    CHECK(names(list, "items") == std::vector<std::string>{"real.cu8", "whole.sigmf-meta"});
    CHECK(names(list, "recent") == std::vector<std::string>{"real.cu8"});
    CHECK(item_named(list, "whole.sigmf-meta").has("refusal"));
    for (const char* name : {"link.sigmf-meta", "half.sigmf-data", "whole.sigmf-meta"}) {
        CHECK_FALSE(opens(*part, bench,
                          std::format("file:///{}/{}?pace=1", desk.tapes.generic_string(), name)));
    }
}

TEST_CASE("A folder the desktop reaches through a junction is listed by its real name",
          "[gateway][library]")
{
    Desk desk;
    write_sigmf(desk.outside, "harbour");
    REQUIRE(junction(desk.root / "door", desk.outside));
    desk.opened({{desk.root / "door" / "harbour.sigmf-meta", ""}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const Command list = parsed(bench.send("listRecordings"));
    CHECK(text(list, "folder") == desk.outside.string());
    CHECK(opens(*part, bench, text(item_named(list, "harbour.sigmf-meta"), "uri")));
    CHECK_FALSE(opens(*part, bench,
                      "file:///" + desk.root.generic_string() + "/door/harbour.sigmf-meta?pace=1"));
}

TEST_CASE("Names that are more than a name are not plain", "[gateway][library]")
{
    for (const char* name : {"a.wav", "COMET.wav", "a~1.wav", "..a", "CON1", "caf\xC3\xA9.wav"}) {
        INFO(name);
        CHECK(plain_name(name));
    }
    for (const char* name : {"", ".", "..", "a/b", "a\\b", "a:b", "C:", "a*", "a?", "a.", "a ",
                             "con", "Nul.wav", "aux .txt", "lpt9.cu8", "COM\xC2\xB9", "a\tb",
                             "CONIN$"}) {
        INFO(name);
        CHECK_FALSE(plain_name(name));
    }
    CHECK_FALSE(path_from("\xff").has_value());
    CHECK_FALSE(path_from(std::string_view("a\0b", 3)).has_value());
}

TEST_CASE("The engine is asked what a client asked", "[gateway][library]")
{
    Desk desk;
    const auto part = make_library(desk.config());
    FakeBench bench(*part);

    static_cast<void>(parsed(bench.send("captureCatalog", R"({"fromNs":"5","toNs":null})")));
    CHECK(bench.engine.called("capture_catalog 5 -1"));

    static_cast<void>(parsed(bench.send(
        "captureSearch",
        R"({"fromNs":"5","toNs":"9","lowHz":10,"highHz":20,"minConfidence":0.5,"minSnrDb":-3,)"
        R"("minDurationNs":"7","family":"fsk","decoder":"ais","decoded":[{"key":"k","value":"v"}]})")));
    REQUIRE(bench.engine.last_query.has_value());
    const rpc::CaptureQuery& query = *bench.engine.last_query;
    CHECK(query.from_ns == 5);
    CHECK(query.to_ns == 9);
    CHECK(query.freq_low_hz == 10);
    CHECK(query.freq_high_hz == 20);
    CHECK(query.min_confidence == 0.5);
    CHECK(query.min_snr_db == -3.0);
    CHECK(query.min_duration_ns == 7);
    CHECK(query.family == "fsk");
    CHECK(query.decoder == "ais");
    CHECK(query.decoded == std::vector<std::pair<std::string, std::string>>{{"k", "v"}});

    static_cast<void>(parsed(bench.send("captureSearch")));
    CHECK_FALSE(bench.engine.last_query->from_ns.has_value());
    CHECK_FALSE(bench.engine.last_query->freq_low_hz.has_value());
    CHECK_FALSE(bench.engine.last_query->min_snr_db.has_value());

    static_cast<void>(parsed(bench.send(
        "captureOccupancy",
        R"({"fromNs":"0","toNs":"2000","bucketNs":"1","lowHz":10,"highHz":20})")));
    CHECK(bench.engine.last_occupancy->to_ns == 2000);
    CHECK(bench.engine.last_occupancy->freq_high_hz == 20);
    const auto many = bench.send(
        "captureOccupancy", R"({"fromNs":"0","toNs":"2001","bucketNs":"1","lowHz":10,"highHz":20})");
    REQUIRE_FALSE(many.has_value());
    CHECK(many.error().code == code::kBadArgs);

    for (const char* op : {"capture_catalog", "capture_search", "capture_occupancy"}) {
        bench.engine.failing[op] = "this engine keeps no rolling capture";
    }
    for (const auto& answer :
         {bench.send("captureCatalog"), bench.send("captureSearch"),
          bench.send("captureOccupancy",
                     R"({"fromNs":"0","toNs":"9","bucketNs":"1","lowHz":10,"highHz":20})")}) {
        REQUIRE_FALSE(answer.has_value());
        CHECK(answer.error().code == code::kRefused);
        CHECK(answer.error().message == "The engine is not keeping a capture.");
    }
}

TEST_CASE("Search and catalog give the newest and no more than the bound", "[gateway][library]")
{
    Desk desk;
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    for (std::int64_t i = 0; i < 600; ++i) {
        rpc::CaptureHit hit;
        hit.start_ns = i;
        bench.engine.search_result.hits.push_back(hit);
    }
    bench.engine.search_result.matched = 600;
    bench.engine.search_result.skipped.assign(200, "unreadable");
    Command found = parsed(bench.send("captureSearch", R"({"limit":2})"));
    auto hits = objects_arg(found, "hits").value();
    REQUIRE(hits.size() == 2);
    CHECK(text(hits[0], "startNs") == "599");
    CHECK(text(hits[1], "startNs") == "598");
    CHECK(*found.get_u64("matched") == 600);
    CHECK(texts_arg(found, "skipped")->size() == kMostProblems);
    CHECK(objects_arg(parsed(bench.send("captureSearch")), "hits")->size() == kMostHits);

    for (std::int64_t i = 0; i < static_cast<std::int64_t>(kMostSegments) + 1; ++i) {
        rpc::CaptureSegment segment;
        segment.start_ns = i;
        bench.engine.catalog.segments.push_back(segment);
    }
    const Command catalog = parsed(bench.send("captureCatalog"));
    const auto segments = objects_arg(catalog, "segments").value();
    REQUIRE(segments.size() == kMostSegments);
    CHECK(text(segments.front(), "startNs") == "1");
    CHECK(*catalog.get_bool("truncated"));
}

TEST_CASE("Only the engine's own capture can be replayed", "[gateway][library]")
{
    Desk desk;
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const std::string query(kReplayQuery);
    const std::string saved = "capture:///" + desk.capture.generic_string();
    CHECK(opens(*part, bench, saved + query));

    // An engine somebody else started captures where it was told to, and says so
    // in what it finds.
    const std::string other = "capture:///D:/other%20place";
    CHECK_FALSE(opens(*part, bench, other + query));
    rpc::CaptureHit hit;
    hit.replay_uri = other + query;
    bench.engine.search_result.hits = {hit};
    static_cast<void>(parsed(bench.send("captureSearch")));
    CHECK(opens(*part, bench, other + query));

    const std::vector<std::string> hostile = {
        "capture:",
        "capture://" + query,
        "capture:///" + query,
        saved,
        saved + "?",
        saved + "?pace=1",
        saved + query + "&name=x",
        saved + query + "0",
        saved + "?from=5&to=5&pace=1",
        saved + "?from=9&to=5&pace=1",
        saved + "?from=-9&to=5&pace=1",
        saved + "?from=1&to=99999999999999999999&pace=1",
        saved + "?from=1&to=5&pace=0",
        saved + "?to=5&from=1&pace=1",
        saved + "/inner" + query,
        saved + "/.." + query,
        saved + "/../outside" + query,
        saved + "/inner/.." + query,
        saved + "%2F..%2Foutside" + query,
        saved + ":x" + query,
        saved + "%00" + query,
        saved + "%" + query,
        "capture:///" + desk.outside.generic_string() + query,
        "capture://192.0.2.1/share" + query,
        "capture:////./C:/" + query,
        "CAPTURE:///" + desk.capture.generic_string() + query,
    };
    for (const std::string& uri : hostile) {
        INFO(uri);
        CHECK_FALSE(opens(*part, bench, uri));
    }

    // Another client has the same engine; another engine may capture elsewhere.
    part->leaving(bench);
    part->stopped();
    part->reset();
    part->started(bench);
    CHECK(opens(*part, bench, other + query));
    part->stopped();
    part->started(bench);
    CHECK_FALSE(opens(*part, bench, other + query));
    CHECK(opens(*part, bench, saved + query));
}

TEST_CASE("The capture's settings are the desktop's", "[gateway][library]")
{
    Desk desk;
    desk.stored.erase("capture/folder");
    const auto part = make_library(desk.config());
    FakeBench bench(*part);

    // Nothing stored is what the desktop takes for it.
    Command now = parsed(bench.send("captureSettings"));
    CHECK_FALSE(*now.get_bool("on"));
    CHECK(text(now, "folder") == (desk.root / "default").string());
    CHECK(text(now, "retainBytes") == "53687091200");
    CHECK(*now.get_double("maxAgeSeconds") == 0.0);
    CHECK_FALSE(*now.get_bool("needsRestart"));
    CHECK(desk.stored.empty());

    now = parsed(bench.send("captureSettings",
                            R"({"on":true,"retainBytes":"1073741824","maxAgeSeconds":86400})"));
    CHECK(*now.get_bool("on"));
    CHECK(*now.get_bool("needsRestart"));
    CHECK(desk.stored == std::map<std::string, std::string>{{"capture/enabled", "true"},
                                                            {"capture/retain", "1G"},
                                                            {"capture/maxAge", "1d"}});
    // Zero is no limit, which is stored and not forgotten.
    now = parsed(bench.send("captureSettings", R"({"retainBytes":"0","maxAgeSeconds":0})"));
    CHECK(desk.stored["capture/retain"].empty());
    CHECK(text(now, "retainBytes") == "0");

    // Back to how the engine was started, and after another start.
    CHECK_FALSE(*parsed(bench.send("captureSettings", R"({"on":false})")).get_bool("needsRestart"));
    CHECK(*parsed(bench.send("captureSettings", R"({"on":true})")).get_bool("needsRestart"));
    part->stopped();
    part->started(bench);
    CHECK_FALSE(*parsed(bench.send("captureSettings")).get_bool("needsRestart"));

    // What the engine was started with is better than a guess.
    desk.running = launch::CaptureChoice{};
    CHECK(*parsed(bench.send("captureSettings")).get_bool("needsRestart"));
    EngineCapture starts(desk.config());
    CHECK_FALSE(starts.running().has_value());
    CHECK(starts.next().enabled);
    desk.running = starts.running();
    CHECK_FALSE(*parsed(bench.send("captureSettings")).get_bool("needsRestart"));
    CHECK_FALSE(EngineCapture().next().enabled);
}

TEST_CASE("An engine is started with the desktop's audio rate or the client's own",
          "[gateway][library]")
{
    std::optional<std::string> stored;
    EngineCapture starts({}, [&](std::string_view group, std::string_view name) {
        return group == "engine" && name == "highRateAudio" ? stored : std::nullopt;
    });
    CHECK(starts.next().audio_rate == 0);
    stored = "true";
    // Read at each start, and the engine that runs keeps what it has.
    CHECK(starts.running()->audio_rate == 0);
    CHECK(starts.next().audio_rate == 96'000);
    starts.choose_high_rate_audio(false);
    CHECK(starts.running()->audio_rate == 96'000);
    CHECK(starts.next().audio_rate == 0);
    stored = "false";
    starts.choose_high_rate_audio(true);
    CHECK(starts.next().audio_rate == 96'000);
    starts.choose_high_rate_audio(std::nullopt);
    CHECK(starts.next().audio_rate == 0);
}

TEST_CASE("A stored value nobody can read is reported and can be put right", "[gateway][library]")
{
    Desk desk;
    desk.stored["capture/retain"] = "plenty";
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const Command now = parsed(bench.send("captureSettings"));
    CHECK_FALSE(now.has("retainBytes"));
    CHECK(object_arg(now, "problems")->has("retainBytes"));
    CHECK_FALSE(bench.send("captureSettings", R"({"on":true})").has_value());
    CHECK(desk.stored["capture/retain"] == "plenty");
    CHECK(bench.send("captureSettings", R"({"on":true,"retainBytes":"1073741824"})").has_value());
}

TEST_CASE("A change that cannot be stored leaves nothing changed", "[gateway][library]")
{
    Desk desk;
    desk.stored["capture/retain"] = "50G";
    desk.unwritable = "enabled";
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const auto answer = bench.send("captureSettings", R"({"on":true,"retainBytes":"1073741824"})");
    REQUIRE_FALSE(answer.has_value());
    CHECK(answer.error().message ==
          "This computer could not save the change. The gateway's log says why.");
    CHECK(desk.stored["capture/retain"] == "50G");
    CHECK_FALSE(*parsed(bench.send("captureSettings")).get_bool("needsRestart"));
}

TEST_CASE("The capture folder stays inside the desktop's", "[gateway][library]")
{
    Desk desk;
    write_file(desk.tapes / "typed.cu8", std::string(96'000, 'x'));
    desk.opened({{desk.tapes / "typed.cu8", "7.1"}});
    const auto part = make_library(desk.config());
    FakeBench bench(*part);
    const std::string capture = desk.capture.string();
    const std::string before = desk.stored["capture/folder"];

    std::vector<std::string> hostile = {
        "capture",
        "C:",
        "C:\\",
        "\\",
        desk.root.string(),
        desk.outside.string(),
        // Recordings are not for the capture's limits to delete.
        desk.tapes.string(),
        capture + "2",
        capture + "\\..",
        capture + "\\..\\outside",
        capture + "\\inner\\..\\..\\outside",
        capture + "/../outside",
        capture + "\\\\inner",
        capture + "\\.\\inner",
        capture + "\\inner.",
        capture + "\\inner ",
        capture + "\\inner:stream",
        capture + "\\NUL",
        capture + "\\com1.x",
        capture + "\\a\"b",
        capture + "\\a\nb",
        "\\\\?\\" + capture,
        "\\\\.\\" + capture,
        "\\\\192.0.2.1\\share",
        "//192.0.2.1/share",
        "file:///" + capture,
    };
    if (junction(desk.capture / "door", desk.outside)) {
        hostile.push_back(capture + "\\door");
        hostile.push_back(capture + "\\door\\deeper");
    }
    for (const std::string& folder : hostile) {
        INFO(folder);
        const auto answer = bench.send("captureSettings", folder_args(folder));
        REQUIRE_FALSE(answer.has_value());
        CHECK(desk.stored["capture/folder"] == before);
    }
    // Written out here because JsonObject mends a byte that is not UTF-8.
    std::string raw = folder_args(capture + "\\@");
    raw[raw.find('@')] = '\xff';
    CHECK_FALSE(bench.send("captureSettings", raw).has_value());
    CHECK(desk.stored["capture/folder"] == before);

    for (const std::string& folder :
         {capture + "\\inner", capture + "\\new\\one", (desk.root / "default").string()}) {
        INFO(folder);
        CHECK(text(parsed(bench.send("captureSettings", folder_args(folder))), "folder") == folder);
        CHECK(desk.stored["capture/folder"] == folder);
    }
    // The desktop's own choice can be taken up again.
    CHECK(text(parsed(bench.send("captureSettings", folder_args(capture))), "folder") == capture);
    CHECK_FALSE(bench.send("captureSettings", folder_args(desk.outside.string())).has_value());
}

TEST_CASE("What a capture and a file's own words hold is cut and made text", "[gateway][library]")
{
    // Short and few enough that 600 of them fit in memory, and past every bound.
    const std::string bad = gateway::test::hostile(1'000);
    rpc::CaptureHit hit;
    hit.family = hit.decoder = bad;
    hit.decoded.assign(20, {bad, bad});
    rpc::CaptureSearchResult result;
    result.hits.assign(600, hit);
    // What waits for a client may be 4 MiB in all, and as_args reads only what a
    // client may send.
    CHECK(search_json(result, kMostHits).size() < 3 * 1024 * 1024);
    gateway::test::check_sound(search_json(result, 50), 512 * 1024);

    rpc::CaptureCatalog catalog;
    catalog.problems.assign(5'000, bad);
    gateway::test::check_sound(catalog_json(catalog), 128 * 1024);
}
