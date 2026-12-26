// The desktop's changes and another writer's, put together:
// models/memory_merge.h.
//
// EVERY CASE NAMES THE WRONG IMPLEMENTATION IT REJECTS. Two of them are easy to
// write: the last writer wins, and whole memories instead of fields.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include "models/memory_merge.h"

using namespace revenant::ui;

namespace {

[[nodiscard]] Memory place(std::string name, std::int64_t hz)
{
    Memory memory;
    memory.name = std::move(name);
    memory.freq_hz = hz;
    memory.mode = "nfm";
    return memory;
}

// 1 to 3, all in the scan list "all".
[[nodiscard]] MemoryBook three()
{
    MemoryBook book;
    add_memory(book, place("one", 101'000'000), 10);
    add_memory(book, place("two", 102'000'000), 10);
    add_memory(book, place("three", 103'000'000), 10);
    ScanList list;
    list.name = "all";
    list.members = {1, 2, 3};
    book.scan_lists.push_back(list);
    return book;
}

[[nodiscard]] std::vector<std::string> names(const MemoryBook& book)
{
    std::vector<std::string> out;
    for (const Memory& memory : book.memories) {
        out.push_back(memory.name);
    }
    return out;
}

using Names = std::vector<std::string>;
using Ids = std::vector<std::uint64_t>;

}  // namespace

TEST_CASE("nothing changed on one side is the other side", "[memory_merge]")
{
    const MemoryBook base = three();
    MemoryBook other = base;
    other.memories[1].name = "deux";
    delete_memory(other, 3);
    CHECK(memory_book_to_json(merge_books(base, base, other).book) == memory_book_to_json(other));
    CHECK(memory_book_to_json(merge_books(base, other, base).book) == memory_book_to_json(other));
}

TEST_CASE("two edits of one memory both stay", "[memory_merge]")
{
    // Rejects taking the memory whole from either side.
    const MemoryBook base = three();
    MemoryBook mine = base;
    MemoryBook theirs = base;
    mine.memories[0].notes = "mine";
    mine.memories[0].name = "my name";
    mine.memories[0].used = 50;
    theirs.memories[0].name = "their name";
    theirs.memories[0].mode = "am";
    theirs.memories[0].passband_low = -4000;
    theirs.memories[0].passband_high = 4000;
    theirs.memories[0].used = 40;
    const Memory out = merge_books(base, mine, theirs).book.memories[0];
    CHECK(out.notes == "mine");
    CHECK(out.name == "my name");
    CHECK(out.mode == "am");
    CHECK(out.passband_low == -4000);
    CHECK(out.used == 50);
}

TEST_CASE("edges go with the mode they were set for", "[memory_merge]")
{
    const MemoryBook base = three();
    MemoryBook mine = base;
    MemoryBook theirs = base;
    mine.memories[0].mode = "usb";
    theirs.memories[0].passband_low = -8000;
    theirs.memories[0].passband_high = 8000;
    const Memory out = merge_books(base, mine, theirs).book.memories[0];
    CHECK(out.mode == "usb");
    CHECK(out.passband_low == 0);
    CHECK(out.passband_high == 0);
}

TEST_CASE("two new memories with one id are two memories", "[memory_merge]")
{
    const MemoryBook base = three();
    MemoryBook mine = base;
    MemoryBook theirs = base;
    add_memory(mine, place("mine", 110'000'000), 20);
    mine.scan_lists[0].members.push_back(4);
    add_memory(theirs, place("theirs", 111'000'000), 21);
    const MergedBook out = merge_books(base, mine, theirs);
    CHECK(names(out.book) == Names{"one", "two", "three", "theirs", "mine"});
    CHECK(out.renumbered.at(4) == 5);
    CHECK(out.book.memories.back().id == 5);
    CHECK(out.book.next_id == 6);
    CHECK(out.book.scan_lists[0].members == Ids{1, 2, 3, 5});
}

TEST_CASE("a delete holds, but not over an edit", "[memory_merge]")
{
    const MemoryBook base = three();
    SECTION("mine over nothing, and over a recall")
    {
        MemoryBook mine = base;
        MemoryBook theirs = base;
        delete_memory(mine, 1);
        theirs.memories[0].used = 99;
        theirs.memories[1].name = "deux";
        const MemoryBook out = merge_books(base, mine, theirs).book;
        CHECK(names(out) == Names{"deux", "three"});
        CHECK(out.scan_lists[0].members == Ids{2, 3});
    }
    SECTION("mine over their edit")
    {
        MemoryBook mine = base;
        MemoryBook theirs = base;
        delete_memory(mine, 1);
        theirs.memories[0].name = "uno";
        const MemoryBook out = merge_books(base, mine, theirs).book;
        CHECK(names(out) == Names{"uno", "two", "three"});
        CHECK(out.scan_lists[0].members == Ids{1, 2, 3});
    }
    SECTION("theirs over my edit")
    {
        MemoryBook mine = base;
        MemoryBook theirs = base;
        delete_memory(theirs, 1);
        mine.memories[0].name = "uno";
        const MemoryBook out = merge_books(base, mine, theirs).book;
        CHECK(names(out) == Names{"two", "three", "uno"});
        CHECK(out.scan_lists[0].members == Ids{2, 3, 1});
    }
    SECTION("theirs over nothing")
    {
        MemoryBook theirs = base;
        delete_memory(theirs, 2);
        MemoryBook mine = base;
        mine.memories[0].name = "uno";
        const MemoryBook out = merge_books(base, mine, theirs).book;
        CHECK(names(out) == Names{"uno", "three"});
        CHECK(out.scan_lists[0].members == Ids{1, 3});
    }
}

TEST_CASE("an id that was used again is not the same memory", "[memory_merge]")
{
    // Rejects going by the id alone, which would put my note on their station.
    const MemoryBook base = three();
    MemoryBook mine = base;
    mine.memories[2].notes = "keep me";
    MemoryBook theirs = base;
    delete_memory(theirs, 3);
    theirs.next_id = 3;
    add_memory(theirs, place("other", 130'000'000), 30);
    const MergedBook out = merge_books(base, mine, theirs);
    CHECK(names(out.book) == Names{"one", "two", "other", "three"});
    CHECK(out.book.memories[2].id == 3);
    CHECK(out.book.memories[2].notes.empty());
    CHECK(out.book.memories[3].id == 4);
    CHECK(out.book.memories[3].notes == "keep me");
}

TEST_CASE("scan lists and band presets of both sides stay", "[memory_merge]")
{
    const auto range = [](std::string name, std::int64_t low) {
        ScanList list;
        list.name = std::move(name);
        list.kind = ScanList::Kind::Range;
        list.low_hz = low;
        list.high_hz = low + 100'000;
        list.step_hz = 12'500;
        return list;
    };
    MemoryBook base = three();
    base.scan_lists.push_back(range("old", 144'000'000));
    remember_band_preset(base, "nfm|a", -5, 5, {}, 1);
    MemoryBook mine = base;
    MemoryBook theirs = base;
    mine.scan_lists.pop_back();
    mine.scan_lists.push_back(range("mine", 150'000'000));
    theirs.scan_lists.push_back(range("theirs", 160'000'000));
    remember_band_preset(mine, "nfm|a", -7, 7, {}, 2);
    remember_band_preset(theirs, "nfm|b", -9, 9, {}, 2);

    const MemoryBook out = merge_books(base, mine, theirs).book;
    REQUIRE(out.scan_lists.size() == 3);
    CHECK(out.scan_lists[1].name == "theirs");
    CHECK(out.scan_lists[2].name == "mine");
    REQUIRE(out.band_presets.size() == 2);
    CHECK(find_band_preset(out, "nfm|a")->passband_high == 7);
    CHECK(find_band_preset(out, "nfm|b")->passband_high == 9);
}

TEST_CASE("an undo finds its scan list where another writer put it", "[memory_merge]")
{
    MemoryBook before = three();
    MemoryBook after = before;
    ScanList first;
    first.name = "first";
    after.scan_lists.insert(after.scan_lists.begin(), first);
    auto gone = delete_memory(before, 2);
    REQUIRE(gone);
    delete_memory(after, 2);
    follow_scan_lists(*gone, before, after);
    restore_memory(after, *gone);
    CHECK(after.scan_lists[0].members.empty());
    CHECK(after.scan_lists[1].members == Ids{1, 2, 3});

    auto lost = delete_memory(before, 1);
    REQUIRE(lost);
    follow_scan_lists(*lost, before, MemoryBook{});
    CHECK(lost->memberships.empty());
}
