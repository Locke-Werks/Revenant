#include <algorithm>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "models/decoded_images.h"
#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/gateway/support/hostile.h"
#include "tools/gateway/out_queue.h"
#include "tools/gateway/parts/images/part.h"

using namespace revenant;
using namespace revenant::gateway;
using EventKind = rpc::DecodedImageEvent::Kind;

namespace {

struct Rig {
    std::unique_ptr<Part> part = make_images();
    test::FakeBench bench{*part};
    std::uint32_t vrx = bench.add(100'100'000, rpc::Demod::Usb);

    void give(rpc::DecodedImageEvent e, std::uint32_t to)
    {
        e.vrx = to == 0 ? 77 : bench.engine_ids.at(to);
        part->decoded_image(bench, to, e);
    }
    void open(std::uint64_t id, std::uint32_t width = 4,
              rpc::ImageColour colour = rpc::ImageColour::Gray8, std::string decoder = "sstv")
    {
        rpc::DecodedImageEvent e;
        e.kind = EventKind::Open;
        e.decoder = std::move(decoder);
        e.image_id = id;
        e.width = width;
        e.colour = colour;
        e.mode = "Robot 36";
        give(e, vrx);
    }
    void row(std::uint64_t id, std::uint32_t row, std::size_t bytes = 4, std::uint8_t value = 9)
    {
        rpc::DecodedImageEvent e;
        e.kind = EventKind::Row;
        e.decoder = "sstv";
        e.image_id = id;
        e.row = row;
        e.pixels.assign(bytes, value);
        give(e, vrx);
    }
    void close(std::uint64_t id, bool complete = true)
    {
        rpc::DecodedImageEvent e;
        e.kind = EventKind::Close;
        e.decoder = "sstv";
        e.image_id = id;
        e.complete = complete;
        give(e, vrx);
    }
    void tick() { part->tick(bench, Part::Clock::now()); }
    [[nodiscard]] std::string list() { return bench.send("listImages")->json; }
    [[nodiscard]] std::vector<Command> items()
    {
        return *objects_arg(*as_args(list()), "items");
    }
    [[nodiscard]] std::string refusal(std::string_view op, std::string_view args)
    {
        const auto answer = bench.send(op, args);
        return answer ? std::string() : std::string(answer.error().code);
    }
    // The end of the picture, as the last thing said.
    void check_closed(std::uint64_t image, bool complete)
    {
        REQUIRE_FALSE(bench.said.empty());
        const auto e = as_args(bench.said.back());
        CHECK(e->get_string("event") == "image");
        CHECK(e->get_string("state") == "close");
        CHECK(e->get_u64("image") == image);
        CHECK(e->get_bool("complete") == complete);
    }
};

void check_end(const ImageRows& frame, std::uint32_t image, std::uint32_t height)
{
    CHECK(frame.image == image);
    CHECK(frame.rows == 0);
    CHECK(frame.px.empty());
    CHECK(frame.first_row == height);
    CHECK(frame.flags == 0);
}

}  // namespace

TEST_CASE("The published images examples are accepted or refused as they say", "[gateway][images]")
{
    fixtures::Cases cases;
    fixtures::add_images(cases);
    fixtures::check_cases(cases, images_operations());
}

TEST_CASE("A picture is announced, sent in batches and listed", "[gateway][images]")
{
    Rig rig;
    rig.open(5);
    REQUIRE(rig.bench.said.size() == 1);
    CHECK(rig.bench.said[0] == std::format(R"({{"event":"image","image":1,"state":"open","vrx":{},)"
                                           R"("decoder":"sstv","mode":"Robot 36","width":4,)"
                                           R"("colour":"grey"}})",
                                           rig.vrx));
    for (const std::uint32_t row : {0U, 1U, 2U, 5U}) {
        rig.row(5, row);
    }
    CHECK(rig.bench.images.empty());
    rig.tick();
    REQUIRE(rig.bench.images.size() == 2);
    CHECK(rig.bench.images[0].image == 1);
    CHECK(rig.bench.images[0].first_row == 0);
    CHECK(rig.bench.images[0].rows == 3);
    CHECK(rig.bench.images[0].px.size() == 12);
    CHECK(rig.bench.images[1].first_row == 5);
    CHECK(rig.bench.images[1].rows == 1);
    rig.tick();
    CHECK(rig.bench.images.size() == 2);

    CHECK_FALSE(rig.items().at(0).has("complete"));
    CHECK(rig.items().at(0).get_u64("height") == 6);

    rig.row(5, 1, 4, 200);
    rig.close(5);
    REQUIRE(rig.bench.images.size() == 4);
    CHECK(rig.bench.images[2].first_row == 1);
    CHECK(rig.bench.images[2].px == Bytes(4, 200));
    check_end(rig.bench.images[3], 1, 6);
    CHECK(rig.bench.images[3].width == 4);
    rig.check_closed(1, true);
    CHECK(as_args(rig.bench.said.back())->get_u64("height") == 6);
    const auto item = rig.items().at(0);
    CHECK(item.get_bool("complete") == true);
    CHECK(item.get_u64("vrx") == rig.vrx);
    CHECK(item.get_u64("atMs").value_or(0) > 1'700'000'000'000);

    // Nothing after the close counts.
    rig.row(5, 9);
    rig.close(5, false);
    CHECK(rig.bench.said.size() == 2);
    CHECK(rig.items().at(0).get_u64("height") == 6);
}

TEST_CASE("getImage sends a picture again, in bounded frames over several ticks",
          "[gateway][images]")
{
    Rig rig;
    constexpr std::uint32_t kWidth = 2000;
    constexpr std::uint32_t kRows = 100;
    rig.open(1, kWidth, rpc::ImageColour::Rgb888);
    for (std::uint32_t y = 0; y < kRows; ++y) {
        rig.row(1, y, std::size_t{kWidth} * 3, static_cast<std::uint8_t>(y));
    }
    rig.close(1);
    rig.tick();
    rig.bench.images.clear();

    const auto reply = rig.bench.send("getImage", R"({"image":1})");
    REQUIRE(reply.has_value());
    CHECK(reply->json == R"({"image":1})");
    CHECK(rig.bench.images.empty());
    CHECK(rig.refusal("getImage", R"({"image":1})") == "busy");

    rig.tick();
    CHECK(rig.bench.images.size() == kImageFramesPerTick);
    CHECK(rig.refusal("getImage", R"({"image":1})") == "busy");
    for (int i = 0; i < 10; ++i) {
        rig.tick();
    }
    check_end(rig.bench.images.back(), 1, kRows);
    CHECK(rig.bench.images.back().colour == 1);
    rig.bench.images.pop_back();
    std::uint32_t next = 0;
    for (const ImageRows& rows : rig.bench.images) {
        CHECK(rows.restart == (next == 0));
        CHECK(rows.colour == 1);
        CHECK(rows.first_row == next);
        CHECK(rows.px.size() <= kImageFrameBytes);
        CHECK(rows.px.size() == std::size_t{rows.rows} * kWidth * 3);
        CHECK(rows.px.front() == static_cast<std::uint8_t>(next));
        next += rows.rows;
    }
    CHECK(next == kRows);
    CHECK(rig.bench.send("getImage", R"({"image":1})").has_value());
    CHECK(rig.refusal("getImage", R"({"image":2})") == "gone");
}

TEST_CASE("clearImages forgets everything, also what is being received or sent",
          "[gateway][images]")
{
    Rig rig;
    rig.open(1);
    rig.row(1, 0);
    REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
    REQUIRE(rig.bench.send("clearImages").has_value());
    rig.check_closed(1, false);
    CHECK(rig.list() == R"({"items":[]})");
    rig.bench.images.clear();
    rig.row(1, 1);
    rig.tick();
    CHECK(rig.bench.images.empty());
    // The number is not used again.
    rig.open(2);
    CHECK(rig.items().at(0).get_u64("image") == 2);
}

TEST_CASE("A picture ends with what it came from", "[gateway][images]")
{
    Rig rig;
    rig.open(1);
    SECTION("its receiver")
    {
        rig.bench.remove(rig.vrx);
    }
    SECTION("the engine's receiver under it")
    {
        rig.bench.renumber(rig.vrx);
        rig.part->receivers_changed(rig.bench);
    }
    SECTION("its decoder, by itself")
    {
        rig.part->decoder_ended(rig.bench, rig.vrx, "sstv", "fault");
    }
    SECTION("its decoder, turned off")
    {
        const auto named = [&](std::string_view names) {
            auto c = *as_args(std::format(R"({{"vrx":{},"names":{}}})", rig.vrx, names));
            c.op = "setDecoders";
            rig.part->commanded(rig.bench, c, {});
        };
        named(R"(["sstv","cw"])");
        REQUIRE(rig.bench.said.size() == 1);
        named(R"(["cw"])");
    }
    SECTION("a decoder that starts anew")
    {
        rig.open(1);
        REQUIRE(rig.bench.said.size() == 3);
        rig.bench.said.pop_back();
        CHECK(rig.items().size() == 2);
    }
    REQUIRE(rig.bench.said.size() == 2);
    rig.check_closed(1, false);
    CHECK(rig.items().at(0).get_bool("complete") == false);
}

TEST_CASE("A picture from the whole band has no receiver", "[gateway][images]")
{
    Rig rig;
    rpc::DecodedImageEvent e;
    e.kind = EventKind::Open;
    e.decoder = "wide";
    e.image_id = 1;
    e.width = 4;
    rig.give(e, 0);
    CHECK_FALSE(rig.items().at(0).has("vrx"));
    rig.tick();
    auto off = *as_args(R"({"decoder":"wide","on":false})");
    off.op = "widebandDecode";
    rig.part->commanded(rig.bench, off, {});
    rig.check_closed(1, false);
}

TEST_CASE("Pictures and their numbers outlive the engine, not the client", "[gateway][images]")
{
    Rig rig;
    rig.open(1);
    rig.row(1, 0);
    rig.close(1);
    rig.open(2);
    rig.row(2, 0);
    rig.bench.images.clear();
    const std::size_t said = rig.bench.said.size();

    rig.part->stopped();
    CHECK(rig.bench.said.size() == said);
    rig.bench.renumber(rig.vrx);
    rig.part->started(rig.bench);
    CHECK(rig.bench.said.size() == said + 1);
    rig.check_closed(2, false);
    REQUIRE(rig.bench.images.size() == 2);
    check_end(rig.bench.images[1], 2, 1);
    rig.open(1);
    CHECK(rig.items().size() == 3);
    CHECK(rig.items().at(2).get_u64("image") == 3);

    rig.part->stopped();
    rig.part->reset();
    const std::size_t before = rig.bench.said.size();
    rig.part->started(rig.bench);
    CHECK(rig.bench.said.size() == before);
    CHECK(rig.list() == R"({"items":[]})");
    CHECK(rig.refusal("getImage", R"({"image":1})") == "gone");
}

TEST_CASE("Sizes that are not what the engine says are not kept", "[gateway][images]")
{
    Rig rig;
    rig.open(1, 0);
    rig.open(2, kMostImageWidth + 1);
    CHECK(rig.bench.said.empty());
    rig.open(3);
    rig.row(3, 0, 3);
    rig.row(3, 0, 5);
    rig.row(3, 4'294'967'295U);
    rig.row(4, 0);
    rig.tick();
    CHECK(rig.bench.images.empty());
    CHECK(rig.items().at(0).get_u64("height") == 0);
}

TEST_CASE("getImage of a picture without rows sends its end", "[gateway][images]")
{
    Rig rig;
    rig.open(1);
    REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
    CHECK(rig.refusal("getImage", R"({"image":1})") == "busy");
    rig.tick();
    REQUIRE(rig.bench.images.size() == 1);
    check_end(rig.bench.images[0], 1, 0);
    CHECK(rig.bench.images[0].restart);
    CHECK(rig.bench.send("getImage", R"({"image":1})").has_value());
}

TEST_CASE("getImage waits for the client, and is busy until its end is out", "[gateway][images]")
{
    Rig rig;
    rig.open(1);
    rig.row(1, 0);
    rig.close(1);
    rig.bench.images.clear();
    REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
    rig.bench.image_bytes_waiting = kMostImagesWaiting;
    rig.tick();
    CHECK(rig.bench.images.empty());
    CHECK(rig.refusal("getImage", R"({"image":1})") == "busy");
    rig.bench.image_bytes_waiting = kMostImagesWaiting - 1;
    rig.tick();
    REQUIRE(rig.bench.images.size() == 2);
    check_end(rig.bench.images[1], 1, 1);
    CHECK(rig.bench.send("getImage", R"({"image":1})").has_value());
}

TEST_CASE("Rows that come during getImage are sent once and leave no hole", "[gateway][images]")
{
    Rig rig;
    constexpr std::uint32_t kWidth = 8192;
    for (std::uint32_t y = 0; y < 60; ++y) {
        if (y == 0) {
            rig.open(1, kWidth);
        }
        rig.row(1, y, kWidth);
    }
    REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
    rig.bench.images.clear();
    // Rows from before the first frame come with it and not before it.
    rig.tick();
    REQUIRE(rig.bench.images.size() == kImageFramesPerTick);
    CHECK(rig.bench.images[0].restart);
    CHECK(rig.bench.images[0].first_row == 0);

    rig.bench.images.clear();
    rig.row(1, 3, kWidth, 50);   // sent already, so it goes again
    rig.row(1, 50, kWidth, 60);  // yet to come
    rig.row(1, 60, kWidth, 70);  // new
    rig.close(1);
    rig.check_closed(1, true);
    REQUIRE(rig.bench.images.size() == 1);
    CHECK(rig.bench.images[0].first_row == 3);
    CHECK(rig.bench.images[0].px == Bytes(kWidth, 50));
    rig.tick();
    rig.tick();
    // One end for the picture and for what was asked.
    std::uint32_t next = 32;
    for (std::size_t i = 1; i + 1 < rig.bench.images.size(); ++i) {
        const ImageRows& rows = rig.bench.images[i];
        CHECK(rows.first_row == next);
        for (std::uint32_t y = 0; y < rows.rows; ++y) {
            const std::uint32_t at = next + y;
            CHECK(rows.px[std::size_t{y} * kWidth] == (at == 50 ? 60 : at == 60 ? 70 : 9));
        }
        next += rows.rows;
    }
    CHECK(next == 61);
    check_end(rig.bench.images.back(), 1, 61);
}

TEST_CASE("A picture that goes during getImage ends as one with rows missing",
          "[gateway][images]")
{
    Rig rig;
    constexpr std::uint32_t kWidth = 8192;
    rig.open(1, kWidth);
    rig.row(1, 99, kWidth);
    rig.tick();
    rig.bench.images.clear();
    REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
    const bool first = GENERATE(true, false);
    if (!first) {
        rig.tick();
    }
    const std::uint32_t sent = first ? 0 : 32;
    SECTION("cleared")
    {
        REQUIRE(rig.bench.send("clearImages").has_value());
    }
    SECTION("evicted")
    {
        for (std::uint64_t id = 2; id <= ui::kDecodedImageCapacity + 1; ++id) {
            rig.open(id);
        }
    }
    // Evicted, others have opened since and sent nothing.
    REQUIRE_FALSE(rig.bench.images.empty());
    const ImageRows& end = rig.bench.images.back();
    CHECK(end.image == 1);
    CHECK(end.rows == 0);
    CHECK(end.first_row == sent);
    CHECK(end.flags == kImageLost);
    CHECK(end.restart == first);
    CHECK(rig.refusal("getImage", R"({"image":1})") == "gone");
}

namespace {

constexpr std::uint32_t kWide = 8192;
constexpr std::size_t kRowBytes = std::size_t{kWide} * 3;

// A client on a slow line that does what the protocol page tells it to.
struct SlowClient {
    struct Picture {
        Bytes px;
        bool missing = false;
        bool asked = false;
        bool told_lost = false;
        std::optional<std::uint32_t> height;  // once closed
        std::optional<std::uint32_t> end;     // when the last frame was one
        [[nodiscard]] bool whole() const
        {
            return height && end == height && !missing && !asked;
        }
    };

    explicit SlowClient(Rig& r) : rig(r) {}

    Rig& rig;
    OutQueue queue;
    std::map<std::uint32_t, Picture> pictures;
    std::size_t read_said = 0;
    std::size_t line = 0;  // bytes the line could have carried and has not
    std::size_t most_waiting = 0;
    int asked = 0;
    int answered = 0;
    int ask_again = 0;
    int ticks = 0;

    void tick(std::size_t bytes)
    {
        ++ticks;
        rig.bench.image_bytes_waiting = queue.image_bytes();
        rig.tick();
        for (ImageRows& rows : std::exchange(rig.bench.images, {})) {
            queue.image(std::move(rows));
        }
        most_waiting = std::max(most_waiting, queue.image_bytes());
        for (; read_said < rig.bench.said.size(); ++read_said) {
            const auto e = as_args(rig.bench.said[read_said]);
            if (e->get_string("state") == "close") {
                pictures[number(*e, "image")].height = number(*e, "height");
            }
        }
        line += bytes;
        while (!queue.empty() && line >= kRowBytes) {
            const Bytes frame = *queue.next();
            line -= std::min(line, frame.size());
            take(*decode_image(ByteView(frame).subspan(5)));
        }
        if (queue.empty()) {
            line = 0;
        }
        for (auto& [image, p] : pictures) {
            if (!p.missing || p.asked || ticks < ask_again) {
                continue;
            }
            ++asked;
            const auto reply =
                rig.bench.send("getImage", std::format(R"({{"image":{}}})", image));
            p.asked = reply.has_value();
            answered += p.asked ? 1 : 0;
            if (!reply) {
                ask_again = ticks + 10;  // a second
                CHECK(reply.error().code == "busy");
            }
        }
    }
    // What waits is thrown away unread, and the client cannot trust any
    // picture it does not have whole.
    void background_and_back()
    {
        queue.forget_pictures();
        for (const Command& item : rig.items()) {
            Picture& p = pictures[number(item, "image")];
            if (!p.whole()) {
                p.missing = true;
                p.asked = false;
            }
        }
    }
    [[nodiscard]] static std::uint32_t number(const Command& c, std::string_view key)
    {
        return static_cast<std::uint32_t>(c.get_u64(key).value_or(0));
    }
    void take(const ImageRows& rows)
    {
        Picture& p = pictures[rows.image];
        const bool lost = (rows.flags & kImageLost) != 0;
        if (p.asked && rows.first_row == 0) {
            p.asked = false;
            p.missing = false;
        }
        p.missing = p.missing || lost;
        p.told_lost = p.told_lost || lost;
        if (rows.rows == 0) {
            p.end = rows.first_row;
            return;
        }
        p.end.reset();
        const std::size_t at = rows.first_row * kRowBytes;
        p.px.resize(std::max(p.px.size(), at + rows.px.size()));
        std::ranges::copy(rows.px, p.px.begin() + static_cast<std::ptrdiff_t>(at));
    }
    [[nodiscard]] bool done(std::size_t count) const
    {
        return pictures.size() == count &&
               std::ranges::all_of(pictures, [](const auto& p) { return p.second.whole(); });
    }
};

struct Pattern {
    std::uint64_t id = 0;
    std::uint32_t row = 0;
    std::uint32_t version = 0;
    void add(Bytes& out) const
    {
        for (std::size_t x = 0; x < kRowBytes; ++x) {
            out.push_back(static_cast<std::uint8_t>(id * 31 + row * 7 + version * 101 + x));
        }
    }
};

void give_row(Rig& rig, const Pattern& pattern)
{
    rpc::DecodedImageEvent e;
    e.kind = EventKind::Row;
    e.decoder = "sstv";
    e.image_id = pattern.id;
    e.row = pattern.row;
    e.pixels.reserve(kRowBytes);
    pattern.add(e.pixels);
    rig.give(std::move(e), rig.vrx);
}

// The first byte that is not the same, since a failure must not print 32 MB.
constexpr std::ptrdiff_t kSame = -1;
[[nodiscard]] std::ptrdiff_t differs_at(const Bytes& a, const Bytes& b)
{
    const auto at = std::ranges::mismatch(a, b);
    return at.in1 == a.end() && at.in2 == b.end() ? kSame : at.in1 - a.begin();
}

[[nodiscard]] Bytes whole_picture(std::uint64_t id, std::uint32_t rows)
{
    Bytes out;
    out.reserve(rows * kRowBytes);
    for (std::uint32_t y = 0; y < rows; ++y) {
        Pattern{id, y, 0}.add(out);
    }
    return out;
}

}  // namespace

TEST_CASE("A slow client learns of the rows it lost and gets the whole picture",
          "[gateway][images]")
{
    Rig rig;
    SlowClient client(rig);
    constexpr std::uint32_t kFull = 1300;
    constexpr std::uint32_t kLost = 900;
    constexpr std::uint32_t kEnd = 1100;
    rig.open(1, kWide, rpc::ImageColour::Rgb888);
    rig.open(2, kWide, rpc::ImageColour::Rgb888);
    for (std::uint32_t y = 0; y < kFull; ++y) {
        give_row(rig, {1, y});
    }
    rig.close(1);
    for (std::uint32_t y = 0; y < kLost; ++y) {
        give_row(rig, {2, y});
    }
    std::uint32_t next = kLost;
    constexpr std::size_t kLine = 512 * 1024;
    while (!client.done(2) && client.ticks < 1000) {
        client.tick(kLine);
        // The rest arrives once there is room, before and while the picture is
        // sent again, and one row that has been sent by then is put right.
        if (client.queue.image_bytes() < 40U * 1024 * 1024 && next < kEnd) {
            if (next == kLost + 130) {
                give_row(rig, {2, 3, 1});
            }
            give_row(rig, {2, next++});
            if (next == kEnd) {
                rig.close(2);
            }
        }
    }
    REQUIRE(client.done(2));
    CHECK_FALSE(client.pictures[1].told_lost);
    CHECK(client.pictures[2].told_lost);
    CHECK(client.asked == 1);
    CHECK(client.most_waiting <= kMaxImageBytes + kImageFrameBytes);
    CHECK(differs_at(client.pictures[1].px, whole_picture(1, kFull)) == kSame);
    Bytes expected = whole_picture(2, kEnd);
    Bytes corrected;
    Pattern{2, 3, 1}.add(corrected);
    std::ranges::copy(corrected, expected.begin() + static_cast<std::ptrdiff_t>(3 * kRowBytes));
    CHECK(differs_at(client.pictures[2].px, expected) == kSame);
}

TEST_CASE("A client that was in the background gets its pictures whole", "[gateway][images]")
{
    Rig rig;
    SlowClient client(rig);
    constexpr std::uint32_t kRows = 200;
    rig.open(1, kWide, rpc::ImageColour::Rgb888);
    rig.open(2, kWide, rpc::ImageColour::Rgb888);
    for (std::uint32_t y = 0; y < kRows; ++y) {
        give_row(rig, {1, y});
        give_row(rig, {2, y});
        if (y == 50) {
            REQUIRE(rig.bench.send("getImage", R"({"image":1})").has_value());
        }
        if (y > 50 && y % 10 == 0) {
            client.tick(64 * 1024);
        }
        if (y == 100) {
            client.background_and_back();
        }
    }
    rig.close(1);
    rig.close(2);
    while (!client.done(2) && client.ticks < 1000) {
        client.tick(256 * 1024);
    }
    REQUIRE(client.done(2));
    CHECK(client.answered <= 3);
    CHECK(differs_at(client.pictures[1].px, whole_picture(1, kRows)) == kSame);
    CHECK(differs_at(client.pictures[2].px, whole_picture(2, kRows)) == kSame);
}

TEST_CASE("A client that stays slow asks a bounded number of times", "[gateway][images]")
{
    Rig rig;
    SlowClient client(rig);
    constexpr std::uint32_t kRows = 1300;
    rig.open(1, kWide, rpc::ImageColour::Rgb888);
    rig.open(2, kWide, rpc::ImageColour::Rgb888);
    std::uint32_t next = 0;
    // Both pictures come in far faster than the line takes them.
    while (!client.done(2) && client.ticks < 4000) {
        for (int i = 0; i < 8 && next < kRows; ++i, ++next) {
            give_row(rig, {1, next});
            give_row(rig, {2, next});
            if (next + 1 == kRows) {
                rig.close(1);
                rig.close(2);
            }
        }
        client.tick(64 * 1024);
    }
    REQUIRE(client.done(2));
    CHECK((client.pictures[1].told_lost || client.pictures[2].told_lost));
    CHECK(differs_at(client.pictures[1].px, whole_picture(1, kRows)) == kSame);
    CHECK(differs_at(client.pictures[2].px, whole_picture(2, kRows)) == kSame);
    INFO(client.asked << " calls in " << client.ticks << " ticks");
    // Each picture is sent again once. The rest are `busy`, one a second while
    // the other is on its way.
    CHECK(client.answered <= 2);
    CHECK(client.asked < 60);
    CHECK(client.ticks < 2200);
}

TEST_CASE("The oldest pictures make room", "[gateway][images]")
{
    Rig rig;
    SECTION("by number")
    {
        for (std::uint64_t id = 1; id <= ui::kDecodedImageCapacity + 1; ++id) {
            rig.open(id);
        }
        const auto items = rig.items();
        CHECK(items.size() == ui::kDecodedImageCapacity);
        CHECK(items.front().get_u64("image") == 2);
        // The first was still open, and its end is said before the next opens.
        const auto end = as_args(rig.bench.said.at(rig.bench.said.size() - 2));
        CHECK(end->get_string("state") == "close");
        CHECK(end->get_u64("image") == 1);
    }
    SECTION("by size")
    {
        constexpr std::uint32_t kWidth = 8192;
        const auto last = static_cast<std::uint32_t>(kMostImageBytes / kWidth - 1);
        for (std::uint64_t id = 1; id <= 3; ++id) {
            rig.open(id, kWidth);
            rig.row(id, last, kWidth);
            rig.row(id, last + 1, kWidth);
            CHECK(rig.items().back().get_u64("height") == last + 1);
        }
        const auto items = rig.items();
        REQUIRE(items.size() == 2);
        CHECK(items.front().get_u64("image") == 2);
    }
    SECTION("the one that grows, when it is the oldest")
    {
        constexpr std::uint32_t kWidth = 8192;
        const auto last = static_cast<std::uint32_t>(kMostImageBytes / kWidth - 1);
        rig.open(1, kWidth);
        rig.open(2, kWidth);
        rig.open(3, kWidth);
        rig.row(2, last, kWidth);
        rig.row(3, last, kWidth);
        rig.row(1, 0, kWidth);
        CHECK(rig.items().size() == 2);
        rig.check_closed(1, false);
    }
}

TEST_CASE("The names a picture comes with are cut and made text", "[gateway][images]")
{
    Rig rig;
    rpc::DecodedImageEvent e;
    e.kind = EventKind::Open;
    e.decoder = e.mode = test::hostile();
    e.image_id = 1;
    e.width = 4;
    rig.give(e, rig.vrx);
    REQUIRE_FALSE(rig.bench.said.empty());
    test::check_sound(rig.bench.said.back(), 4 * 1024);
    test::check_sound(rig.list(), 4 * 1024);
}
