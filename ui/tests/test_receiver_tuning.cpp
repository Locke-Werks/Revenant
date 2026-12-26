// What stands between passband frames and the two loops, models/
// receiver_tuning.h: the frame's axis, the filter that is searched, when a fit
// is due and what ends one. The rules themselves are test_aft.cpp's and
// test_auto_filter.cpp's.
//
// EVERY CASE NAMES THE WRONG IMPLEMENTATION IT REJECTS, on the rule the rest
// of ui/tests follows.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "models/receiver_tuning.h"

using Catch::Matchers::WithinAbs;
using namespace revenant;
using namespace revenant::ui;

namespace {

constexpr double kSource = 100'000'000.0;
constexpr std::int64_t kOffset = 500'000;
constexpr double kCentre = kSource + static_cast<double>(kOffset);
constexpr int kBins = 512;
constexpr double kBinHz = 37'500.0 / 1024.0;
constexpr float kNoiseDb = -100.0F;
constexpr double kFrameS = 65'536.0 / 2'400'000.0;

// The display tap's geometry around a receiver at `offset` from the source.
rpc::PassbandFrame quiet(std::uint64_t vrx = 7, std::int64_t offset = kOffset)
{
    rpc::PassbandFrame f;
    f.vrx = vrx;
    f.power_db.assign(kBins, kNoiseDb);
    f.geometry.transform = 1024;
    f.geometry.bins = kBins;
    f.geometry.rate = 37'500;
    f.geometry.bin_width = {37'500, 1024};
    f.geometry.bin_zero = {offset - 9'375, 1};
    f.percentile_low_db = kNoiseDb - static_cast<float>(kPercentileToNoiseMeanDb);
    return f;
}

double hz_of(const rpc::PassbandFrame& f, int bin)
{
    return kSource + f.geometry.bin_zero.hertz() + bin * kBinHz;
}

rpc::PassbandFrame with_carrier(rpc::PassbandFrame f, double hz)
{
    for (int i = 0; i < kBins; ++i) {
        const double d = (hz_of(f, i) - hz) / kBinHz;
        float& bin = f.power_db[static_cast<std::size_t>(i)];
        bin = std::max(bin, static_cast<float>(kNoiseDb + 30.0 - 3.0 * d * d));
    }
    return f;
}

rpc::PassbandFrame with_band(rpc::PassbandFrame f, double low_hz, double high_hz)
{
    for (int i = 0; i < kBins; ++i) {
        if (hz_of(f, i) >= low_hz && hz_of(f, i) <= high_hz) {
            f.power_db[static_cast<std::size_t>(i)] = kNoiseDb + 25.0F;
        }
    }
    return f;
}

TunedReceiver receiver(std::string_view mode)
{
    TunedReceiver r;
    r.mode = mode;
    r.centre_hz = kCentre;
    r.low_hz = r.granted_low_hz = -6'000;
    r.high_hz = r.granted_high_hz = 6'000;
    r.edge_limit_hz = 18'750;
    return r;
}

// Frames for `seconds`, and the edges if a fit came.
std::optional<AutoFilterFit> feed(AutoFilterDriver& driver, const rpc::PassbandFrame& frame,
                                  const TunedReceiver& r, double& now, double seconds)
{
    for (const double end = now + seconds; now < end; now += kFrameS) {
        if (const auto result = driver.take(frame, kSource, r, now); result.apply) {
            return result.apply;
        }
    }
    return std::nullopt;
}

}  // namespace

// Rejects taking bin_zero for the outer edge, which puts every measurement half
// a bin out, and an axis made of a geometry nobody has filled in.
TEST_CASE("a frame's axis is absolute and its bins sit half a bin in", "[receiver_tuning]")
{
    const rpc::PassbandFrame f = quiet();
    const PassbandAxis axis = passband_axis(f.geometry, kSource);
    CHECK_THAT(axis.bin_hz, WithinAbs(kBinHz, 1e-9));
    CHECK_THAT(axis.first_bin_hz(), WithinAbs(kCentre - 9'375.0, 1e-6));
    CHECK_THAT(axis.high_hz - axis.low_hz, WithinAbs(kBins * kBinHz, 1e-6));
    CHECK_THAT(axis.window_s, WithinAbs(1024.0 / 37'500.0, 1e-12));

    const PassbandAxis none = passband_axis({}, kSource);
    CHECK(none.low_hz == 0.0);
    CHECK(none.high_hz == 0.0);
    CHECK(none.window_s == 0.0);
}

// Rejects searching the edges asked for when the engine granted others.
TEST_CASE("the search is the granted filter, else the one asked for, else the frame",
          "[receiver_tuning]")
{
    const rpc::PassbandFrame f = quiet();
    const PassbandAxis axis = passband_axis(f.geometry, kSource);
    TunedReceiver r = receiver("am");
    r.granted_low_hz = -4'000;
    r.granted_high_hz = 5'000;
    CHECK(aft_frame(f, axis, r).search_low_hz == kCentre - 4'000.0);
    CHECK(aft_frame(f, axis, r).search_high_hz == kCentre + 5'000.0);

    r.granted_low_hz = r.granted_high_hz = 0;
    CHECK(aft_frame(f, axis, r).search_low_hz == kCentre - 6'000.0);

    r.low_hz = r.high_hz = 0;
    CHECK(aft_frame(f, axis, r).search_low_hz == axis.low_hz);
    CHECK(aft_frame(f, axis, r).search_high_hz == axis.high_hz);
}

// Rejects a loop that acts while off, one that ignores the operator's hand, and
// one that goes on from another receiver's measurements.
TEST_CASE("the tracking moves towards the carrier and holds after the operator",
          "[receiver_tuning]")
{
    AftDriver aft;
    TunedReceiver r = receiver("am");
    const double carrier = kCentre + 250.0;
    double now = 0.0;
    int moves = 0;
    const auto run = [&](double seconds, std::uint64_t vrx) {
        moves = 0;
        for (const double end = now + seconds; now < end; now += kFrameS) {
            const auto offset = static_cast<std::int64_t>(std::llround(r.centre_hz - kSource));
            const auto result =
                aft.take(with_carrier(quiet(vrx, offset), carrier), kSource, r, now);
            if (result.move_to_hz) {
                ++moves;
                r.centre_hz = *result.move_to_hz;
            }
        }
    };

    run(2.0, 7);
    CHECK(moves == 0);
    CHECK(aft.last().state == AftState::Off);

    CHECK(aft.set_enabled(true));
    CHECK_FALSE(aft.set_enabled(true));
    CHECK(aft.last().state == AftState::NoSignal);
    run(4.0, 7);
    CHECK(moves > 0);
    CHECK(aft.last().state == AftState::Locked);
    CHECK_THAT(r.centre_hz, WithinAbs(carrier, 37.0));

    r.centre_hz = kCentre;
    aft.operator_tuned(now);
    CHECK(aft.last().state == AftState::Yielding);
    run(2.5, 7);
    CHECK(moves == 0);
    run(4.0, 7);
    CHECK(moves > 0);

    // Another receiver is acquired afresh.
    run(kFrameS, 8);
    CHECK(aft.last().state == AftState::Acquiring);
    run(2.0, 8);
    CHECK(aft.last().state == AftState::Locked);
    aft.engine_gone();
    run(kFrameS, 8);
    CHECK(aft.last().state == AftState::Acquiring);

    // Off says nothing of the operator.
    CHECK(aft.set_enabled(false));
    aft.operator_tuned(now);
    CHECK(aft.last().state == AftState::Off);
}

// Rejects a filter that refits itself on every frame or retune.
TEST_CASE("switching the auto filter on fits once", "[receiver_tuning]")
{
    AutoFilterDriver filter;
    TunedReceiver r = receiver("nfm");
    const auto signal = with_band(quiet(), kCentre - 3'000.0, kCentre + 3'000.0);
    double now = 0.0;
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));

    CHECK(filter.set_enabled(true));
    CHECK_FALSE(filter.set_enabled(true));
    CHECK(filter.due());
    const auto fit = feed(filter, signal, r, now, 2.0);
    REQUIRE(fit);
    CHECK_THAT(fit->low_hz, WithinAbs(-3'050.0, 60.0));
    CHECK(fit->low_hz == -fit->high_hz);
    CHECK_FALSE(filter.due());
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));

    // The next tune onto a detection fits again.
    CHECK(filter.arm());
    CHECK(feed(filter, signal, r, now, 2.0));
}

// Rejects tying the labelled click's one fit to the toggle.
TEST_CASE("a labelled click fits once with the auto filter off", "[receiver_tuning]")
{
    AutoFilterDriver filter;
    const TunedReceiver r = receiver("nfm");
    const auto signal = with_band(quiet(), kCentre - 3'000.0, kCentre + 3'000.0);
    double now = 0.0;
    CHECK_FALSE(filter.arm(false));
    CHECK(filter.arm(true));
    CHECK(feed(filter, signal, r, now, 2.0));
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));
    CHECK_FALSE(filter.enabled());
}

// Rejects holding a fit over the operator's own hand, and leaving the last
// fit's words over a receiver that is somewhere else.
TEST_CASE("the operator's hand drops a fit that is due", "[receiver_tuning]")
{
    AutoFilterDriver filter;
    TunedReceiver r = receiver("nfm");
    const auto signal = with_band(quiet(), kCentre - 3'000.0, kCentre + 3'000.0);
    double now = 0.0;
    filter.set_enabled(true);
    CHECK(filter.cancel(AutoFilterOutcome::Dragging, -5'000, 5'000));
    CHECK(filter.last().outcome == AutoFilterOutcome::Dragging);
    CHECK(filter.last().low_hz == -5'000);
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));

    filter.arm();
    r.dragging = true;
    CHECK(filter.take(signal, kSource, r, now).changed);
    CHECK_FALSE(filter.due());
    r.dragging = false;

    filter.arm();
    REQUIRE(feed(filter, signal, r, now, 2.0));
    CHECK_FALSE(filter.cancel(AutoFilterOutcome::Dragging, 0, 0));
    CHECK(filter.last().outcome == AutoFilterOutcome::Fitted);
    CHECK(filter.cancel(AutoFilterOutcome::Idle, 0, 0));
    CHECK(filter.last().outcome == AutoFilterOutcome::Idle);
}

// Rejects fitting before the engine has said where the receiver is and how far
// its edges may reach, and averaging two receivers together.
TEST_CASE("a fit waits for the engine and stays due", "[receiver_tuning]")
{
    AutoFilterDriver filter;
    TunedReceiver r = receiver("nfm");
    const auto signal = with_band(quiet(), kCentre - 3'000.0, kCentre + 3'000.0);
    double now = 0.0;
    filter.set_enabled(true);

    r.confirmed = false;
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));
    r.confirmed = true;
    r.edge_limit_hz = 0;
    CHECK_FALSE(feed(filter, signal, r, now, 2.0));
    CHECK(filter.due());
    r.edge_limit_hz = 18'750;

    // From the start again for another receiver, or when told to.
    auto other = signal;
    other.vrx = 8;
    CHECK_FALSE(feed(filter, other, r, now, 0.3));
    filter.measure_again();
    CHECK_FALSE(feed(filter, other, r, now, 0.3));
    CHECK(filter.due());
    CHECK(feed(filter, other, r, now, 1.0));
}
