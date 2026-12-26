// The memory file on disk, which the desktop and the gateway both write:
// models/memory_file.h.
//
// EVERY CASE NAMES THE WRONG IMPLEMENTATION IT REJECTS, on the rule the rest
// of ui/tests follows. The wrong ones here lose an operator's memories without
// a word: a writer that does not look before it writes, one that drops what it
// does not understand, a lock that outlives the program that held it.
//
// Every case has a folder of its own in the temporary directory. The user's
// file is not opened here.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "models/memory_file.h"

using namespace revenant::ui;

namespace {

struct Folder {
    std::filesystem::path path;

    Folder()
    {
        static std::atomic<int> count{0};
        path = std::filesystem::temp_directory_path() /
               ("revenant-memory-file-" + std::to_string(GetCurrentProcessId()) + "-" +
                std::to_string(count++));
        std::filesystem::create_directories(path);
    }
    ~Folder()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;

    [[nodiscard]] std::filesystem::path file() const { return path / "memories.json"; }
};

void put(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

[[nodiscard]] std::string contents(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

[[nodiscard]] Memory place(std::string name, std::int64_t hz)
{
    Memory memory;
    memory.name = std::move(name);
    memory.freq_hz = hz;
    memory.mode = "nfm";
    return memory;
}

// What an older desktop wrote, then edited by hand and by a program from the
// future: members nobody here knows, and entries that do not read.
const std::string kOldFile = R"({
  "format": "revenant-memories",
  "version": 1,
  "colour": "amber",
  "memories": [
    { "id": 7, "name": "tower", "hz": 118300000, "mode": "am", "low": 0, "high": 0,
      "tags": ["air"], "notes": "", "group": "", "rating": 5, "created": "last week" },
    { "id": 8, "name": "broken", "hz": "none", "mode": "am" },
    { "name": "no id", "hz": 146520000, "mode": "nfm", "stars": [1, 2] }
  ],
  "scan_lists": [
    { "name": "field", "kind": "memories", "members": [7], "dwell": 2 },
    { "name": "later", "kind": "spiral" }
  ],
  "band_presets": [ { "key": "", "low": 1 } ]
}
)";

}  // namespace

TEST_CASE("a file that is not there is an empty book that can be written", "[memory_file]")
{
    const Folder folder;
    const auto path = folder.path / "not" / "made" / "memories.json";
    const auto file = read_memory_file(path);
    REQUIRE(file);
    CHECK_FALSE(file->exists);
    CHECK(file->revision == kNoMemoryFile);
    CHECK_FALSE(memory_file_stamp(path).exists);

    MemoryBook book;
    add_memory(book, place("calling", 146'520'000), 1'790'197'451);
    const auto written = write_memory_file(path, book, kNoMemoryFile);
    REQUIRE(written);

    // A new file is what the desktop has always written, and the mark.
    auto expected = json::parse(memory_book_to_json(book));
    REQUIRE(expected);
    expected->set("shared", json::boolean(true));
    CHECK(contents(path) == json::write(*expected));
    const auto again = read_memory_file(path);
    REQUIRE(again);
    CHECK(again->revision == *written);
    CHECK(again->book.memories.size() == 1);
    CHECK(memory_file_stamp(path).exists);
    // Neither the lock nor the half made file stays.
    CHECK(std::distance(std::filesystem::directory_iterator(path.parent_path()), {}) == 1);
}

TEST_CASE("a write on an old revision is refused and leaves the file alone", "[memory_file]")
{
    const Folder folder;
    MemoryBook book;
    add_memory(book, place("one", 100'000'000), 1);
    const auto first = write_memory_file(folder.file(), book, kNoMemoryFile);
    REQUIRE(first);
    add_memory(book, place("two", 101'000'000), 1);
    const auto second = write_memory_file(folder.file(), book, *first);
    REQUIRE(second);
    CHECK(*second != *first);

    const std::string held = contents(folder.file());
    const auto late = write_memory_file(folder.file(), MemoryBook{}, *first);
    REQUIRE_FALSE(late);
    CHECK(late.error().conflict);
    CHECK(contents(folder.file()) == held);
    const auto new_file = write_memory_file(folder.file(), MemoryBook{}, kNoMemoryFile);
    REQUIRE_FALSE(new_file);
    CHECK(new_file.error().conflict);
}

TEST_CASE("the revision follows a writer that knows nothing of revisions", "[memory_file]")
{
    // Rejects a counter in the file: this writer would leave it as it was.
    const Folder folder;
    put(folder.file(), kOldFile);
    const auto before = read_memory_file(folder.file());
    REQUIRE(before);
    MemoryBook book = before->book;
    book.memories.front().name = "Tower";
    put(folder.file(), memory_book_to_json(book));
    const auto after = read_memory_file(folder.file());
    REQUIRE(after);
    CHECK(after->revision != before->revision);
    CHECK(after->revision.size() == 16);
}

TEST_CASE("a write keeps what this version does not understand", "[memory_file]")
{
    const Folder folder;
    put(folder.file(), kOldFile);
    auto file = read_memory_file(folder.file());
    REQUIRE(file);
    REQUIRE(file->book.memories.size() == 2);
    CHECK(file->skipped.size() == 2);

    SECTION("in what is edited and in what is not")
    {
        find_memory(file->book, 7)->notes = "short range";
        add_memory(file->book, place("new", 162'550'000), 1'790'197'451);
        REQUIRE(write_memory_file(folder.file(), file->book, file->revision));

        const auto root = json::parse(contents(folder.file()));
        REQUIRE(root);
        CHECK(root->find("colour")->text == "amber");
        const auto& memories = root->find("memories")->items;
        REQUIRE(memories.size() == 4);
        CHECK(memories[0].find("rating")->text == "5");
        CHECK(memories[0].find("notes")->text == "short range");
        CHECK(memories[1].find("name")->text == "no id");
        CHECK(memories[1].find("stars")->items.size() == 2);
        CHECK(memories[1].find("id")->text == "8");
        CHECK(memories[2].find("name")->text == "new");
        CHECK(memories[3].find("name")->text == "broken");
        const auto& lists = root->find("scan_lists")->items;
        REQUIRE(lists.size() == 2);
        CHECK(lists[0].find("dwell")->text == "2");
        CHECK(lists[1].find("kind")->text == "spiral");
        CHECK(root->find("band_presets")->items.size() == 1);
    }
    SECTION("an entry nobody touched, to the letter")
    {
        find_memory(file->book, 8)->name = "named";
        REQUIRE(write_memory_file(folder.file(), file->book, file->revision));
        const auto root = json::parse(contents(folder.file()));
        REQUIRE(root);
        CHECK(root->find("memories")->items[0].find("created")->text == "last week");
    }
    SECTION("and a deleted memory still goes")
    {
        REQUIRE(delete_memory(file->book, 7));
        REQUIRE(write_memory_file(folder.file(), file->book, file->revision));
        const auto again = read_memory_file(folder.file());
        REQUIRE(again);
        CHECK(find_memory(again->book, 7) == nullptr);
        CHECK(again->book.scan_lists.front().members.empty());
    }
}

TEST_CASE("a book the file already holds is not written again", "[memory_file]")
{
    const Folder folder;
    MemoryBook book;
    add_memory(book, place("one", 100'000'000), 1);
    const auto first = write_memory_file(folder.file(), book, kNoMemoryFile);
    REQUIRE(first);
    const MemoryFileStamp stamp = memory_file_stamp(folder.file());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto again = write_memory_file(folder.file(), book, *first);
    REQUIRE(again);
    CHECK(*again == *first);
    CHECK(memory_file_stamp(folder.file()) == stamp);
}

TEST_CASE("a file that cannot be trusted is never written over", "[memory_file]")
{
    const Folder folder;
    for (const std::string text : {std::string("{ half"), std::string(R"({"format":"other"})"),
                                   std::string(R"({"format":"revenant-memories","version":2})"),
                                   std::string()}) {
        INFO(text);
        put(folder.file(), text);
        CHECK_FALSE(read_memory_file(folder.file()));
        const auto written = write_memory_file(folder.file(), MemoryBook{}, memory_revision(text));
        REQUIRE_FALSE(written);
        CHECK_FALSE(written.error().conflict);
        CHECK(contents(folder.file()) == text);
    }
    put(folder.file(), kOldFile);
    CHECK_FALSE(read_memory_file(folder.file(), 100));
}

TEST_CASE("one writer waits for another, and not for ever", "[memory_file]")
{
    const Folder folder;
    std::filesystem::path lock = folder.file();
    lock += L".lock";
    const HANDLE held = CreateFileW(lock.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);

    const auto refused = write_memory_file(folder.file(), MemoryBook{}, kNoMemoryFile,
                                           {.wait = std::chrono::milliseconds(50)});
    REQUIRE_FALSE(refused);
    CHECK_FALSE(refused.error().conflict);
    CHECK_FALSE(std::filesystem::exists(folder.file()));

    // What Windows does with the handle of a program that dies.
    std::thread dies([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CloseHandle(held);
    });
    CHECK(write_memory_file(folder.file(), MemoryBook{}, kNoMemoryFile,
                            {.wait = std::chrono::milliseconds(5000)}));
    dies.join();
    // The lock file of a machine that lost its power is no lock.
    put(lock, "");
    const auto now = read_memory_file(folder.file());
    REQUIRE(now);
    CHECK(write_memory_file(folder.file(), MemoryBook{}, now->revision));
}

TEST_CASE("writers at the same time lose nobody's memory", "[memory_file]")
{
    // Rejects the check without the lock, and the lock without the check.
    const Folder folder;
    constexpr int kWriters = 4;
    constexpr int kEach = 10;
    std::atomic<bool> writing{true};
    std::atomic<int> torn{0};
    std::thread reader([&] {
        while (writing) {
            torn += read_memory_file(folder.file()) ? 0 : 1;
        }
    });
    std::vector<std::thread> writers;
    std::atomic<int> failures{0};
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < kEach;) {
                auto file = read_memory_file(folder.file());
                if (!file) {
                    ++failures;
                    return;
                }
                add_memory(file->book, place("w" + std::to_string(w), 100'000'000 + i), 1);
                const auto written = write_memory_file(folder.file(), file->book, file->revision,
                                                       {.wait = std::chrono::seconds(20)});
                if (written) {
                    ++i;
                } else if (!written.error().conflict) {
                    ++failures;
                    return;
                }
            }
        });
    }
    for (std::thread& writer : writers) {
        writer.join();
    }
    writing = false;
    reader.join();
    CHECK(failures == 0);
    CHECK(torn == 0);
    const auto file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK(file->book.memories.size() == kWriters * kEach);
}

TEST_CASE("a file made before any desktop says so until a desktop clears it", "[memory_file]")
{
    const Folder folder;
    MemoryBook book;
    add_memory(book, place("one", 100'000'000), 1);
    REQUIRE(write_memory_file(folder.file(), book, kNoMemoryFile, {.bookmarks_pending = true}));
    auto file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK(file->bookmarks_pending);

    add_memory(file->book, place("two", 101'000'000), 1);
    REQUIRE(write_memory_file(folder.file(), file->book, file->revision));
    file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK(file->bookmarks_pending);

    REQUIRE(write_memory_file(folder.file(), file->book, file->revision,
                              {.bookmarks_pending = false}));
    file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK_FALSE(file->bookmarks_pending);
    CHECK(file->book.memories.size() == 2);
}

TEST_CASE("the default file is the desktop's", "[memory_file]")
{
    const std::filesystem::path path = default_memory_path();
    CHECK(path.is_absolute());
    CHECK(path.filename() == "memories.json");
    CHECK(path.parent_path().filename() == "Revenant");
    CHECK(path.parent_path().parent_path().filename() == "Locke Werks");
}
