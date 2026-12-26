#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "tools/gateway/out_queue.h"

using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

[[nodiscard]] int next_type(OutQueue& queue)
{
    const auto frame = queue.next();
    return frame ? frame->at(4) : -1;
}

[[nodiscard]] SpectrumRow row(std::uint8_t view, std::uint32_t sequence)
{
    SpectrumRow out;
    out.view = view;
    out.sequence = sequence;
    out.px = {1};
    return out;
}

[[nodiscard]] SpectrumRow read_row(const std::optional<Bytes>& frame)
{
    REQUIRE(frame.has_value());
    const auto out = decode_spectrum(ByteView(*frame).subspan(5));
    REQUIRE(out.has_value());
    return *out;
}

}  // namespace

TEST_CASE("Sound goes before JSON and JSON before pictures", "[gateway][queue]")
{
    OutQueue queue;
    queue.image(ImageRows{1, 0, 1, 1, 0, {5}});
    queue.row(row(0, 1));
    queue.json("{}");
    queue.sound(SoundPacket{});
    CHECK(next_type(queue) == 2);
    CHECK(next_type(queue) == 0);
    CHECK(next_type(queue) == 1);
    CHECK(next_type(queue) == 4);
    CHECK(next_type(queue) == -1);
    CHECK(queue.empty());
}

TEST_CASE("The oldest sound is dropped past the limit", "[gateway][queue]")
{
    OutQueue queue;
    for (std::uint32_t i = 0; i < kMaxSoundQueued + 3; ++i) {
        SoundPacket p;
        p.sequence = i;
        p.opus = {1};
        queue.sound(p);
    }
    CHECK(queue.counters().sound_dropped == 3);
    const auto first = queue.next();
    REQUIRE(first.has_value());
    CHECK(decode_sound(ByteView(*first).subspan(5))->sequence == 3);
}

TEST_CASE("A newer row takes a waiting one's place and says so", "[gateway][queue]")
{
    OutQueue queue;
    queue.row(row(0, 1));
    queue.row(row(0, 2));
    queue.row(row(1, 1));
    const SpectrumRow first = read_row(queue.next());
    CHECK(first.sequence == 2);
    CHECK((first.flags & kRowGap) != 0);
    CHECK(read_row(queue.next()).view == 1);
    CHECK(queue.empty());
    CHECK(queue.counters().rows_replaced == 1);

    queue.row(row(0, 3));
    CHECK((read_row(queue.next()).flags & kRowGap) == 0);
}

TEST_CASE("History waits and is never replaced", "[gateway][queue]")
{
    OutQueue queue;
    for (std::uint32_t i = 0; i < 100; ++i) {
        queue.history(row(0, i));
    }
    queue.row(row(0, 200));
    CHECK(read_row(queue.next()).sequence == 200);
    for (std::uint32_t i = 0; i < 100; ++i) {
        CHECK(queue.sending_history());
        CHECK(read_row(queue.next()).sequence == i);
    }
    CHECK_FALSE(queue.sending_history());
    CHECK(queue.empty());
}

TEST_CASE("Pictures are forgotten when nobody looks, and JSON is not", "[gateway][queue]")
{
    OutQueue queue;
    queue.row(row(0, 1));
    queue.history(row(0, 1));
    PassbandRow band;
    band.vrx = 4;
    queue.passband(band);
    queue.json("{}");
    queue.forget_pictures();
    CHECK(next_type(queue) == 0);
    CHECK(queue.empty());
}

TEST_CASE("A client that stops reading overflows by count or by bytes", "[gateway][queue]")
{
    OutQueue count;
    for (std::size_t i = 0; i < kMaxJsonQueued; ++i) {
        count.json("{}");
    }
    CHECK_FALSE(count.overflowed());
    count.json("{}");
    CHECK(count.overflowed());

    OutQueue bytes;
    const std::string large(1024 * 1024, 'x');
    for (int i = 0; i < 4; ++i) {
        bytes.json(large);
    }
    CHECK(bytes.overflowed());
}

TEST_CASE("Image rows wait up to a bound and then are dropped", "[gateway][queue]")
{
    OutQueue queue;
    ImageRows rows;
    rows.image = 1;
    rows.width = 1024 * 1024;
    rows.rows = 1;
    rows.px.assign(1024 * 1024, 7);
    for (int i = 0; i < 60; ++i) {
        queue.image(rows);
    }
    // The end is told whatever waits, and that rows are missing.
    ImageRows end;
    end.image = 1;
    end.first_row = 60;
    end.width = rows.width;
    queue.image(end);
    std::size_t frames = 0;
    std::vector<ImageRows> got;
    while (const auto frame = queue.next()) {
        got.push_back(*decode_image(ByteView(*frame).subspan(5)));
        ++frames;
    }
    CHECK(frames == 48);
    CHECK(got[46].flags == 0);
    CHECK(got.back().rows == 0);
    CHECK(got.back().first_row == 60);
    CHECK(got.back().flags == kImageLost);
    CHECK(queue.image_bytes() == 0);
    // What was sent makes room again, and so does going to the background.
    queue.image(rows);
    CHECK(queue.next().has_value());
    for (int i = 0; i < 60; ++i) {
        queue.image(rows);
    }
    queue.forget_pictures();
    queue.image(rows);
    CHECK(queue.next().has_value());
    // One that starts over has lost nothing yet.
    for (int i = 0; i < 60; ++i) {
        queue.image(rows);
    }
    while (queue.next()) {
    }
    rows.restart = true;
    queue.image(rows);
    CHECK(decode_image(ByteView(*queue.next()).subspan(5))->flags == 0);
}

TEST_CASE("The row rate halves under loss and comes back", "[gateway][queue]")
{
    RowRate rate;
    RowRate::Clock::time_point now{};
    std::uint64_t replaced = 0;
    const auto run = [&](std::chrono::milliseconds time, bool losing) {
        for (auto t = 0ms; t < time; t += 250ms) {
            replaced += losing ? 1 : 0;
            now += 250ms;
            rate.observe(replaced, now);
        }
    };
    CHECK(rate.rate() == 60.0);
    run(1250ms, true);
    CHECK(rate.rate() == 30.0);
    run(1000ms, true);
    CHECK(rate.rate() == 15.0);
    run(3000ms, true);
    CHECK(rate.rate() == 15.0);
    run(5250ms, false);
    CHECK(rate.rate() == 30.0);
    run(5000ms, false);
    CHECK(rate.rate() == 60.0);
}
