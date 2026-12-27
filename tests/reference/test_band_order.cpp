// core/dsp/band_order.h and core/rpc/band_order.h: a frame turned so its bins
// run from the band's bottom edge to its top one.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <numeric>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/dsp/band_order.h"
#include "core/rpc/band_order.h"
#include "core/rpc/types.h"

namespace dsp = revenant::dsp;
namespace rpc = revenant::rpc;

namespace {

// The layout core/engine/graph.cpp builds, unreduced.
[[nodiscard]] rpc::SpectrumGeometry engine_geometry(std::int64_t rate, std::uint32_t channels,
                                                    std::uint32_t transform)
{
    rpc::SpectrumGeometry g;
    g.transform = transform;
    g.bins_per_channel = transform / 2;
    g.channels = channels;
    g.bins = channels * g.bins_per_channel;
    g.bin_width = {rate, static_cast<std::int64_t>(channels / 2) * transform};
    g.bin_zero = {-rate * (static_cast<std::int64_t>(channels) + 1),
                  2 * static_cast<std::int64_t>(channels)};
    return g;
}

}  // namespace

TEST_CASE("every engine layout turns by half a coarse channel", "[band_order]")
{
    for (const std::int64_t rate : {48'000LL, 96'000LL, 2'400'000LL, 2'400'032LL, 20'000'000LL}) {
        for (const std::uint32_t channels : {4U, 16U, 64U, 1024U, 4096U}) {
            for (const std::uint32_t transform : {64U, 256U, 2048U}) {
                CAPTURE(rate, channels, transform);
                auto g = engine_geometry(rate, channels, transform);
                CHECK(rpc::to_band_order(g, g.bins) == transform / 4);
                // Exactly minus half the rate, as a rational.
                CHECK(g.bin_zero.numerator * 2 == -rate * g.bin_zero.denominator);
                CHECK(rpc::to_band_order(g, g.bins) == 0);
            }
        }
    }
}

TEST_CASE("a layout that already starts at the band is left alone", "[band_order]")
{
    CHECK(dsp::bins_below_band(-2'048'000.0, 1000.0, 4096) == 0);
    CHECK(dsp::bins_below_band(-2'047'500.0, 1000.0, 4096) == 0);
    CHECK(dsp::bins_below_band(0.0, 1000.0, 4096) == 0);
    CHECK(dsp::bins_below_band(-9e9, 1000.0, 4096) == 0);
    CHECK(dsp::bins_below_band(-2'048'000.0, 0.0, 4096) == 0);
    CHECK(dsp::bins_below_band(-2'048'000.0, 1000.0, 0) == 0);
}

TEST_CASE("the turned frame keeps every bin", "[band_order]")
{
    rpc::SpectrumFrame frame;
    frame.geometry = engine_geometry(2'400'000, 16, 64);
    frame.power_db.resize(frame.geometry.bins);
    std::iota(frame.power_db.begin(), frame.power_db.end(), 0.0F);
    rpc::to_band_order(frame);
    REQUIRE(frame.power_db.size() == 512);
    CHECK(frame.power_db.front() == 16.0F);
    CHECK(frame.power_db[495] == 511.0F);
    CHECK(frame.power_db[496] == 0.0F);
    CHECK(frame.power_db.back() == 15.0F);
}

TEST_CASE("a detection below the band is one at its top", "[band_order]")
{
    constexpr std::int64_t kCentre = 100'000'000;
    constexpr std::uint32_t kRate = 2'400'000;
    rpc::DetectionList list;
    for (const std::int64_t hz : {kCentre - 1'270'000, kCentre - 1'210'000, kCentre - 1'200'000,
                                  kCentre + 1'100'000}) {
        list.detections.emplace_back().center_hz = hz;
    }
    rpc::to_band_order(list, kCentre, kRate);
    REQUIRE(list.detections.size() == 4);
    CHECK(list.detections[0].center_hz == kCentre - 1'200'000);
    CHECK(list.detections[1].center_hz == kCentre + 1'100'000);
    CHECK(list.detections[2].center_hz == kCentre + 1'130'000);
    CHECK(list.detections[3].center_hz == kCentre + 1'190'000);

    // No source, no band to place anything in.
    CHECK(dsp::frequency_in_band(-5, 0, 0) == -5);
}

// What turning costs, printed rather than checked: a time depends on what else
// the machine is doing. Hidden, run by name.
TEST_CASE("the cost of turning a frame", "[.band_order_cost]")
{
    for (const std::size_t bins : {std::size_t{16'384}, std::size_t{65'536}, std::size_t{262'144}}) {
        std::vector<float> frame(bins, -90.0F);
        constexpr int kRuns = 2000;
        const auto began = std::chrono::steady_clock::now();
        for (int i = 0; i < kRuns; ++i) {
            dsp::rotate_to_band(frame, 512);
        }
        const std::chrono::duration<double, std::micro> took =
            std::chrono::steady_clock::now() - began;
        std::printf("%zu bins: %.2f us a frame\n", bins, took.count() / kRuns);
        CHECK(frame.back() == -90.0F);
    }
}
