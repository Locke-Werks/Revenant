// What happens to the memory file when a write goes wrong, and when two programs
// write it at once: models/memory_file.h.
//
// EVERY CASE NAMES THE WRONG IMPLEMENTATION IT REJECTS, as in the other tests
// here. The programs are real ones: this test program started again with the
// name of a hidden case, which does nothing unless it is handed a file. Each is
// stopped by the handle it was started with, never by name.
//
// Every case has a folder of its own in the temporary directory. The user's
// file is not opened here.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "models/memory_file.h"

using namespace revenant::ui;

namespace {

constexpr wchar_t kChildFile[] = L"REVENANT_TEST_MEMORY_FILE";
constexpr wchar_t kChildJob[] = L"REVENANT_TEST_MEMORY_JOB";
constexpr DWORD kKilled = 77;
constexpr int kEach = 25;

struct Folder {
    std::filesystem::path path;

    Folder()
    {
        static std::atomic<int> count{0};
        path = std::filesystem::temp_directory_path() /
               ("revenant-memory-safety-" + std::to_string(GetCurrentProcessId()) + "-" +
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
    [[nodiscard]] std::set<std::string> names() const
    {
        std::set<std::string> out;
        for (const auto& entry : std::filesystem::directory_iterator(path)) {
            out.insert(entry.path().filename().string());
        }
        return out;
    }
};
using Names = std::set<std::string>;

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

// The file as a desktop up to v0.11.0 leaves it.
[[nodiscard]] std::string old_file()
{
    MemoryBook book;
    add_memory(book, place("one", 100'000'000), 1);
    return memory_book_to_json(book);
}

// Adds a memory to what is there.
[[nodiscard]] std::expected<std::string, MemoryWriteError> add(
    const std::filesystem::path& path, const std::string& name, const MemoryWriteOptions& options)
{
    auto file = read_memory_file(path);
    if (!file) {
        return std::unexpected(MemoryWriteError{false, file.error().message});
    }
    add_memory(file->book, place(name, 101'000'000), 2);
    return write_memory_file(path, file->book, file->revision, options);
}

[[nodiscard]] std::wstring variable(const wchar_t* name)
{
    wchar_t text[1024];
    const DWORD size = GetEnvironmentVariableW(name, text, 1024);
    return size < 1024 ? std::wstring(text, size) : std::wstring();
}

// This program again, in the hidden case below.
[[nodiscard]] HANDLE start(const std::filesystem::path& file, const std::wstring& job)
{
    wchar_t self[1024];
    REQUIRE(GetModuleFileNameW(nullptr, self, 1024) < 1024);
    std::wstring line = L"\"" + std::wstring(self) + L"\" \"another writer of the memory file\"";
    SetEnvironmentVariableW(kChildFile, file.c_str());
    SetEnvironmentVariableW(kChildJob, job.c_str());
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child{};
    const BOOL started = CreateProcessW(self, line.data(), nullptr, nullptr, FALSE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child);
    SetEnvironmentVariableW(kChildFile, nullptr);
    SetEnvironmentVariableW(kChildJob, nullptr);
    REQUIRE(started);
    CloseHandle(child.hThread);
    return child.hProcess;
}

[[nodiscard]] DWORD finished(HANDLE child)
{
    DWORD code = ~0U;
    if (WaitForSingleObject(child, 60'000) != WAIT_OBJECT_0) {
        TerminateProcess(child, 1);
        WaitForSingleObject(child, 5'000);
    }
    GetExitCodeProcess(child, &code);
    CloseHandle(child);
    return code;
}

}  // namespace

TEST_CASE("another writer of the memory file", "[.memory_child]")
{
    const std::filesystem::path file = variable(kChildFile);
    const std::wstring job = variable(kChildJob);
    if (file.empty() || job.empty()) {
        SKIP("only for the cases below");
    }
    if (job.starts_with(L"die ")) {
        const auto at = static_cast<MemoryWriteStep>(std::stoi(job.substr(4)));
        (void)add(file, "never", {.by_gateway = true, .importing = true, .step = [at](auto step) {
                      if (step == at) {
                          TerminateProcess(GetCurrentProcess(), kKilled);
                      }
                      return 0UL;
                  }});
        FAIL("the write came to its end");
    }
    const std::string name = std::filesystem::path(job).string();
    for (int i = 0; i < kEach;) {
        const auto written =
            add(file, name + std::to_string(i), {.wait = std::chrono::seconds(30)});
        if (written) {
            ++i;
        } else {
            INFO(written.error().message);
            REQUIRE(written.error().conflict);
        }
    }
}

TEST_CASE("two programs at the same time lose nobody's memory", "[memory_safety]")
{
    // Rejects a lock that only holds inside one process.
    const Folder folder;
    put(folder.file(), old_file());
    const HANDLE one = start(folder.file(), L"a");
    const HANDLE two = start(folder.file(), L"b");
    CHECK(finished(one) == 0);
    CHECK(finished(two) == 0);
    const auto file = read_memory_file(folder.file());
    REQUIRE(file);
    std::set<std::string> held;
    std::set<std::uint64_t> ids;
    for (const Memory& memory : file->book.memories) {
        held.insert(memory.name);
        ids.insert(memory.id);
    }
    CHECK(held.size() == 2 * kEach + 1);
    CHECK(ids.size() == file->book.memories.size());
    CHECK(folder.names() == Names{"memories.json"});
}

TEST_CASE("a writer killed in the middle leaves the old file whole", "[memory_safety]")
{
    // Rejects writing in place, a lock file that outlives its owner, a half
    // made file that is taken for something, and a copy lost with its writer.
    for (const MemoryWriteStep step :
         {MemoryWriteStep::HalfNew, MemoryWriteStep::HalfCopy, MemoryWriteStep::PlaceCopy,
          MemoryWriteStep::PlaceNew, MemoryWriteStep::Tidy}) {
        INFO("step " << static_cast<int>(step));
        const Folder folder;
        const std::string before = old_file();
        put(folder.file(), before);
        put(before_import_path(folder.file()), "an earlier copy");
        CHECK(finished(start(folder.file(), L"die " + std::to_wstring(static_cast<int>(step)))) ==
              kKilled);

        const bool written = step == MemoryWriteStep::Tidy;
        const auto file = read_memory_file(folder.file());
        REQUIRE(file);
        CHECK(file->book.memories.size() == (written ? 2 : 1));
        CHECK((contents(folder.file()) == before) != written);
        CHECK(folder.names().size() > 2);

        const auto next = add(folder.file(), "next", {.wait = std::chrono::milliseconds(500)});
        REQUIRE(next);
        const auto after = read_memory_file(folder.file());
        REQUIRE(after);
        CHECK(after->book.memories.size() == (written ? 3 : 2));
        // Only the copy of an import that happened has replaced the earlier one.
        CHECK((contents(before_import_path(folder.file())) == "an earlier copy") != written);
        Names names = folder.names();
        names.erase("memories.before-gateway.json");
        CHECK(names == Names{"memories.json", "memories.before-import.json"});
    }
}

TEST_CASE("a write that fails says why and leaves everything as it was", "[memory_safety]")
{
    const Folder folder;
    const std::string before = old_file();
    put(folder.file(), before);
    put(before_import_path(folder.file()), "an earlier copy");
    const auto failing = [&](MemoryWriteStep at, unsigned long code) {
        const auto out =
            add(folder.file(), "new", {.wait = std::chrono::milliseconds(200),
                                       .by_gateway = true,
                                       .importing = true,
                                       .step = [=](MemoryWriteStep step) {
                                           return step == at ? code : 0UL;
                                       }});
        REQUIRE_FALSE(out);
        CHECK_FALSE(out.error().conflict);
        CHECK(contents(folder.file()) == before);
        CHECK(contents(before_import_path(folder.file())) == "an earlier copy");
        CHECK(folder.names() == Names{"memories.json", "memories.before-import.json"});
        return out.error().message;
    };
    CHECK(failing(MemoryWriteStep::HalfNew, ERROR_DISK_FULL) ==
          "the new file could not be written (the disk is full)");
    CHECK(failing(MemoryWriteStep::HalfCopy, ERROR_DISK_FULL) ==
          "the copy memories.before-gateway.json could not be made (the disk is full)");
    CHECK(failing(MemoryWriteStep::PlaceCopy, ERROR_ACCESS_DENIED) ==
          "the copy memories.before-gateway.json could not be made (access is denied)");
    CHECK(failing(MemoryWriteStep::PlaceNew, ERROR_HANDLE_DISK_FULL) ==
          "the new file could not take the old one's place (the disk is full)");
}

TEST_CASE("a read-only file is not written and not copied", "[memory_safety]")
{
    // Rejects MoveFileEx left to find out, after the copies are made.
    const Folder folder;
    const std::string before = old_file();
    put(folder.file(), before);
    REQUIRE(SetFileAttributesW(folder.file().c_str(), FILE_ATTRIBUTE_READONLY));
    CHECK(memory_file_read_only(folder.file()));
    const auto out = add(folder.file(), "new", {.by_gateway = true, .importing = true});
    REQUIRE_FALSE(out);
    CHECK(out.error().message == "the file is read-only");
    CHECK(contents(folder.file()) == before);
    CHECK(folder.names() == Names{"memories.json"});
    REQUIRE(SetFileAttributesW(folder.file().c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK_FALSE(memory_file_read_only(folder.file()));
    CHECK(add(folder.file(), "new", {}));
}

TEST_CASE("the copy for the gateway is made once, the one for an import each time",
          "[memory_safety]")
{
    const Folder folder;
    const auto gateway = before_gateway_path(folder.file());
    const auto import = before_import_path(folder.file());
    CHECK(gateway.filename() == "memories.before-gateway.json");
    CHECK(import.filename() == "memories.before-import.json");
    const std::string first = old_file();
    put(folder.file(), first);

    REQUIRE(add(folder.file(), "two", {.by_gateway = true}));
    const std::string copy = contents(gateway);
    // The file to the letter, but for the mark: put back, it is nobody's old work.
    CHECK(copy == "{\"shared\": true," + first.substr(1));
    const auto held = read_memory_file(gateway);
    REQUIRE(held);
    CHECK(held->book.memories.size() == 1);
    CHECK_FALSE(held->older_writer);
    CHECK_FALSE(std::filesystem::exists(import));

    const std::string second = contents(folder.file());
    REQUIRE(add(folder.file(), "three", {.by_gateway = true, .importing = true}));
    CHECK(contents(gateway) == copy);
    CHECK(contents(import) == second);
    const std::string third = contents(folder.file());
    REQUIRE(add(folder.file(), "four", {.importing = true}));
    CHECK(contents(import) == third);
    // An ordinary save of a desktop makes neither.
    REQUIRE(add(folder.file(), "five", {}));
    CHECK(contents(import) == third);

    // Nothing of a person's in it yet, so nothing to copy.
    const Folder fresh;
    REQUIRE(add(fresh.file(), "one", {.bookmarks_pending = true, .by_gateway = true}));
    REQUIRE(add(fresh.file(), "two", {.by_gateway = true}));
    CHECK(fresh.names() == Names{"memories.json"});
    // From the first write of a desktop there is.
    REQUIRE(add(fresh.file(), "three", {.bookmarks_pending = false}));
    REQUIRE(add(fresh.file(), "four", {.by_gateway = true}));
    CHECK(fresh.names() == Names{"memories.json", "memories.before-gateway.json"});
}

TEST_CASE("a file an older desktop wrote can be told", "[memory_safety]")
{
    const Folder folder;
    put(folder.file(), old_file());
    auto file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK(file->older_writer);

    // Rejects a write that only adds the mark: nobody could tell any more.
    const auto same = write_memory_file(folder.file(), file->book, file->revision);
    REQUIRE(same);
    CHECK(*same == file->revision);

    REQUIRE(add(folder.file(), "two", {}));
    file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK_FALSE(file->older_writer);

    // The older desktop reads the new file with this parser and writes with
    // this writer: both are v0.11.0's, unchanged.
    const auto read = memory_book_from_json(contents(folder.file()));
    REQUIRE(read);
    CHECK(read->book.memories.size() == 2);
    CHECK(read->skipped.empty());
    put(folder.file(), memory_book_to_json(read->book));
    file = read_memory_file(folder.file());
    REQUIRE(file);
    CHECK(file->older_writer);
}
