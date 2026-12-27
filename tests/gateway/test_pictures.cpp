// Spectrum rows as a client gets them: levels in the right pixel, nothing where
// there is nothing, and no more of them than were asked for.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/pictures.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;
using Catch::Approx;

namespace {

// 1000 bins of 1 kHz around the source's centre, -100 dB but for one.
[[nodiscard]] rpc::SpectrumFrame frame(std::size_t loud, float db = -40.0F)
{
    rpc::SpectrumFrame out;
    out.geometry.bins = 1000;
    out.geometry.bin_width = {.numerator = 1000, .denominator = 1};
    out.geometry.bin_zero = {.numerator = -500'000, .denominator = 1};
    out.power_db.assign(1000, -100.0F);
    out.power_db[loud] = db;
    out.count = 1;
    return out;
}

[[nodiscard]] double level(const SpectrumRow& row, std::size_t px)
{
    return static_cast<double>(row.zero_db) + row.px[px] * static_cast<double>(row.step_db);
}

[[nodiscard]] std::optional<SpectrumRow> next_row(OutQueue& queue)
{
    const auto frame = queue.next();
    if (!frame) {
        return std::nullopt;
    }
    const auto row = decode_spectrum(ByteView(*frame).subspan(5));
    REQUIRE(row.has_value());
    return *row;
}

constexpr std::int64_t kCenter = 100'000'000;

}  // namespace

TEST_CASE("a row has the peak of its bins under each pixel", "[pictures]")
{
    const auto f = frame(600);
    const SpectrumRow row = make_row(f.power_db, 99'500'000.0, 1000.0,
                                     {.center_hz = 100e6, .span_hz = 1e6, .width_px = 100}, true);
    CHECK(row.left_hz == Approx(99.5e6));
    CHECK(row.span_hz == Approx(1e6));
    REQUIRE(row.px.size() == 100);
    CHECK(level(row, 60) == Approx(-40.0).margin(0.3));
    CHECK(level(row, 20) == Approx(-100.0).margin(0.3));
    // The trace is the mean power under the pixel. A bin is centred on its
    // frequency, so half of one more reaches in: an eleventh of the loud one.
    REQUIRE(row.trace.size() == 100);
    const double mean = static_cast<double>(row.trace_zero_db) +
                        row.trace[60] * static_cast<double>(row.trace_step_db);
    CHECK(mean == Approx(-50.4).margin(0.3));
}

TEST_CASE("pixels outside the source are nothing", "[pictures]")
{
    const auto f = frame(0);
    const SpectrumRow row = make_row(f.power_db, 99'500'000.0, 1000.0,
                                     {.center_hz = 99.5e6, .span_hz = 1e6, .width_px = 100}, true);
    for (std::size_t i = 0; i < 49; ++i) {
        CHECK(row.px[i] == 0);
        CHECK(row.trace[i] == 0);
    }
    for (std::size_t i = 51; i < 100; ++i) {
        CHECK(row.px[i] >= 1);
        CHECK(row.trace[i] >= 1);
    }

    const SpectrumRow away =
        make_row(f.power_db, 99'500'000.0, 1000.0,
                 {.center_hz = 200e6, .span_hz = 1e6, .width_px = 64}, true);
    CHECK(away.px == std::vector<std::uint8_t>(64, 0));
}

TEST_CASE("a flat row and one with no numbers in it are still rows", "[pictures]")
{
    const base::View view{.center_hz = 100e6, .span_hz = 1e6, .width_px = 64};
    const SpectrumRow flat =
        make_row(std::vector<float>(1000, -90.0F), 99.5e6, 1000.0, view, false);
    CHECK(level(flat, 30) == Approx(-90.0));
    CHECK(flat.trace.empty());
    const SpectrumRow none =
        make_row(std::vector<float>(1000, -INFINITY), 99.5e6, 1000.0, view, true);
    CHECK(none.px == std::vector<std::uint8_t>(64, 1));
    CHECK(std::isfinite(none.zero_db));
}

TEST_CASE("a view is sent no faster than was asked", "[pictures]")
{
    Views views;
    OutQueue queue;
    views.set(kMainView, {.at = {.center_hz = 100e6, .span_hz = 1e6, .width_px = 100},
                          .max_rate = 20.0});
    auto now = Views::Clock::now();
    int rows = 0;
    // Two seconds of 73 a second.
    for (int i = 0; i < 146; ++i) {
        views.take(frame(500), kCenter, i, now, 60.0, queue);
        now += 13'699us;
        while (const auto row = next_row(queue)) {
            CHECK(row->sequence == static_cast<std::uint32_t>(rows));
            CHECK(row->view == kMainView);
            ++rows;
        }
    }
    CHECK(rows >= 38);
    CHECK(rows <= 42);

    views.off(kMainView);
    CHECK_FALSE(views.any());
    views.take(frame(500), kCenter, 0, now + 1s, 60.0, queue);
    CHECK(queue.empty());
}

TEST_CASE("history is what was seen, at the view of now", "[pictures]")
{
    Views views;
    OutQueue queue;
    auto now = Views::Clock::now();
    CHECK(views.history(kMainView, 10, queue) == 0);
    // Nobody was looking, and it is kept.
    for (std::size_t i = 0; i < 30; ++i) {
        views.take(frame(100 + i * 10), kCenter, static_cast<std::int64_t>(i), now, 60.0, queue);
        now += 20ms;
    }
    CHECK(queue.empty());
    views.set(kMainView, {.at = {.center_hz = 100e6, .span_hz = 1e6, .width_px = 100}});
    REQUIRE(views.history(kMainView, 10, queue) == 10);
    for (std::size_t i = 0; i < 10; ++i) {
        const auto row = next_row(queue);
        REQUIRE(row.has_value());
        CHECK(row->flags == kRowHistory);
        CHECK(row->time_ns == static_cast<std::int64_t>(29 - i));
        CHECK(level(*row, 39 - i) == Approx(-40.0).margin(0.6));
    }
    CHECK(queue.empty());
    views.forget_history();
    CHECK(views.history(kMainView, 10, queue) == 0);
}

TEST_CASE("a replay and the live band are never in one picture", "[pictures][replay]")
{
    Views views;
    OutQueue queue;
    auto now = Views::Clock::now();
    constexpr std::int64_t kSecond = 1'000'000'000;
    std::int64_t live_ns = 1'000 * kSecond;
    views.set(kMainView, {.at = {.center_hz = 100e6, .span_hz = 1e6, .width_px = 100}});
    std::vector<SpectrumRow> rows;
    const auto take = [&](bool replay, std::int64_t at) {
        auto f = frame(500);
        f.timeshift_replay = replay;
        views.take(f, kCenter, at, now, 60.0, queue);
        while (auto row = next_row(queue)) {
            rows.push_back(std::move(*row));
        }
    };
    const auto live = [&] { take(false, live_ns += kSecond / 50); };
    const auto history = [&] {
        rows.clear();
        views.history(kMainView, 1000, queue);
        while (auto row = next_row(queue)) {
            rows.push_back(std::move(*row));
        }
    };

    for (int i = 0; i < 10; ++i, now += 20ms) {
        live();
    }
    CHECK(rows.size() == 10);

    // Both come now, and the live ones no less often. A few of the replay's are
    // late, which does not bring the live ones back.
    rows.clear();
    std::int64_t then_ns = 900 * kSecond;
    for (int i = 0; i < 50; ++i, now += 20ms) {
        if (i < 20 || i > 24) {
            take(true, then_ns += kSecond / 50);
        }
        live();
    }
    CHECK(rows.size() == 45);
    for (const SpectrumRow& row : rows) {
        CHECK((row.flags & kRowReplay) != 0);
        CHECK(row.time_ns < 990 * kSecond);
    }
    history();
    CHECK(rows.size() == 45);
    for (const SpectrumRow& row : rows) {
        CHECK(row.flags == (kRowReplay | kRowHistory));
    }

    // Moved back: what lies after the new place is not its past.
    take(true, 890 * kSecond);
    history();
    CHECK(rows.size() == 1);

    // It ends. The live rows come back, with all that was live meanwhile.
    rows.clear();
    for (int i = 0; i < 10; ++i, now += 20ms) {
        live();
    }
    CHECK(rows.size() == 3);
    CHECK((rows.front().flags & kRowReplay) == 0);
    history();
    CHECK(rows.size() == 70);
    for (const SpectrumRow& row : rows) {
        CHECK(row.flags == kRowHistory);
    }

    // Another replay does not begin with the last one's rows.
    now += 20ms;
    take(true, 950 * kSecond);
    history();
    CHECK(rows.size() == 1);

    // Slow frames bring the live band back by the clock.
    rows.clear();
    now += 600ms;
    live();
    CHECK(rows.size() == 1);
    CHECK((rows.front().flags & kRowReplay) == 0);
}

TEST_CASE("the widest view has a signal at every pixel of the band", "[pictures]")
{
    // The engine's layout: 1000 bins that begin 25 below the band. Bin 5 is 20
    // short of the band's bottom, so it is 20 short of its top.
    auto f = frame(5);
    f.geometry.bin_zero = {.numerator = -525'000, .denominator = 1};
    CHECK(bins_below_band(f.geometry, 1000) == 25);
    CHECK(bins_below_band(frame(5).geometry, 1000) == 0);

    Views views;
    OutQueue queue;
    views.set(kMainView, {.at = {.center_hz = 100e6, .span_hz = 1e6, .width_px = 1000}});
    const auto now = Views::Clock::now();
    views.take(f, kCenter, 1, now, 60.0, queue);
    REQUIRE(views.history(kMainView, 1, queue) == 1);
    for (const std::uint8_t history : {std::uint8_t{0}, kRowHistory}) {
        const auto row = next_row(queue);
        REQUIRE(row.has_value());
        CHECK((row->flags & kRowHistory) == history);
        CHECK(std::ranges::count(row->px, std::uint8_t{0}) == 0);
        CHECK(level(*row, 980) == Approx(-40.0).margin(0.6));
        CHECK(level(*row, 5) == Approx(-100.0).margin(0.6));
    }

    // One inside the band stays where it is.
    f = frame(525);
    f.geometry.bin_zero = {.numerator = -525'000, .denominator = 1};
    views.take(f, kCenter, 2, now + 1s, 60.0, queue);
    const auto row = next_row(queue);
    REQUIRE(row.has_value());
    CHECK(level(*row, 500) == Approx(-40.0).margin(0.6));
}

TEST_CASE("a detection is where its signal is in the row", "[pictures]")
{
    rpc::DetectionList list;
    list.detections.resize(3);
    list.detections[0].id = 1;
    list.detections[0].center_hz = 99'480'000;
    list.detections[1].id = 2;
    list.detections[1].center_hz = 99'500'000;
    list.detections[2].id = 3;
    list.detections[2].center_hz = 100'400'000;
    place_in_band(list, kCenter, 1'000'000);
    REQUIRE(list.detections.size() == 3);
    CHECK(list.detections[0].id == 2);
    CHECK(list.detections[0].center_hz == 99'500'000);
    CHECK(list.detections[1].id == 3);
    CHECK(list.detections[1].center_hz == 100'400'000);
    CHECK(list.detections[2].id == 1);
    CHECK(list.detections[2].center_hz == 100'480'000);
}

TEST_CASE("a detection an engine sends at its true frequency is not moved", "[pictures]")
{
    // Both edges of the band and the half channel at its top, where an engine
    // after v0.13.0 no longer sends a frequency a sample rate low.
    const std::vector<std::int64_t> sent = {99'500'000, 99'510'000, 100'479'000, 100'499'000};
    rpc::DetectionList list;
    for (const std::int64_t hz : sent) {
        list.detections.emplace_back().center_hz = hz;
    }
    place_in_band(list, kCenter, 1'000'000);
    REQUIRE(list.detections.size() == sent.size());
    for (std::size_t i = 0; i < sent.size(); ++i) {
        CHECK(list.detections[i].center_hz == sent[i]);
    }
}

TEST_CASE("a passband has one scale for both of its rows", "[pictures]")
{
    rpc::PassbandFrame f;
    f.geometry.bins = 4;
    f.geometry.bin_width = {.numerator = 100, .denominator = 1};
    f.geometry.bin_zero = {.numerator = -200, .denominator = 1};
    f.power_db = {-100.0F, -90.0F, -50.0F, -100.0F};
    f.raw_power_db = {-100.0F, -90.0F, -20.0F, -100.0F};
    const PassbandRow row = make_passband(7, f, kCenter, true, false);
    CHECK(row.vrx == 7);
    CHECK(row.first_bin_hz == Approx(99'999'800.0));
    REQUIRE(row.raw_bins.size() == 4);
    const auto db = [&](std::uint8_t v) {
        return static_cast<double>(row.zero_db) + v * static_cast<double>(row.step_db);
    };
    CHECK(db(row.bins[2]) == Approx(-50.0).margin(0.3));
    CHECK(db(row.raw_bins[2]) == Approx(-20.0).margin(0.3));
    CHECK(make_passband(7, f, kCenter, false, false).raw_bins.empty());
}
