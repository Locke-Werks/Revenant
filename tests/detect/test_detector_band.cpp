// The detector on the band's own axis: core/detect/detector.h, below_band_.
//
// A frame begins half a coarse channel below the band, and those bins hold the
// band's top half channel (core/dsp/band_order.h). So the frame has a seam
// where that half channel begins, and its two ends are the same place there: a
// signal across it is the frame's last bins and its first. These cases put a
// signal on both sides of the seam, across it, and at both edges of the band.
//
// The frames carry no noise statistics worth the name: a flat floor with a
// little scatter, and the signal 20 dB over it. Where a signal is placed is
// what is under test and not whether it is found.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "core/detect/detector.h"
#include "core/dsp/types.h"
#include "core/engine/engine.h"

using namespace revenant;

namespace {

// 1000 Hz a bin and 128 kHz a coarse channel, so the half channel is 64 bins.
constexpr dsp::SampleRate kRate = 1'024'000;
constexpr std::uint32_t kChannels = 8;
constexpr std::uint32_t kTransform = 256;
constexpr std::int64_t kBins = 1024;
constexpr dsp::Hertz kBinHz = 1'000;
constexpr std::int64_t kHalfChannelBins = 64;
constexpr dsp::Hertz kCentre = 100'000'000;
constexpr dsp::Hertz kSeam = kRate / 2 - kHalfChannelBins * kBinHz;
constexpr std::uint64_t kFrameStep = 8'192;

class Band {
public:
    Band() {
        geometry_.transform = kTransform;
        geometry_.bins_per_channel = kTransform / 2;
        geometry_.channels = kChannels;
        geometry_.bins = static_cast<std::uint32_t>(kBins);
        geometry_.bin_width_numerator = kRate;
        geometry_.bin_width_denominator = kBins;
        geometry_.bin_zero_numerator = -kRate * (std::int64_t{kChannels} + 1);
        geometry_.bin_zero_denominator = 2 * std::int64_t{kChannels};

        detect::DetectorConfig config;
        config.source_rate = kRate;
        config.source_center = kCentre;
        config.grid_channels = kChannels;
        config.average_seconds = 0.2;
        config.decision_interval_seconds = 0.05;
        auto made = detect::Detector::create(config, geometry_);
        REQUIRE(made.has_value());
        detector_.emplace(std::move(*made));
    }

    // Feeds a signal `width` hertz wide around an offset from the centre. The
    // band is periodic, and a bin's place in the frame follows from that.
    void feed(dsp::Hertz offset, dsp::Hertz width, double seconds) {
        std::vector<float> power(static_cast<std::size_t>(kBins));
        const auto frames =
            static_cast<int>(std::llround(seconds * static_cast<double>(kRate) / kFrameStep));
        for (int n = 0; n < frames; ++n) {
            for (float& db : power) {
                db = -90.0F + scatter_(generator_);
            }
            const std::int64_t half = width / kBinHz / 2;
            for (std::int64_t k = -half; k <= half; ++k) {
                // Bin zero is -rate/2 less the half channel.
                const std::int64_t at = offset / kBinHz + k + kBins / 2 + kHalfChannelBins;
                power[static_cast<std::size_t>(((at % kBins) + kBins) % kBins)] =
                    -70.0F + scatter_(generator_);
            }
            engine::SpectrumFrame frame;
            frame.power_db = power;
            frame.geometry = geometry_;
            frame.start = start_;
            frame.count = kFrameStep;
            frame.sequence = sequence_++;
            start_ += kFrameStep;
            REQUIRE(detector_->consume(frame).has_value());
        }
    }

    [[nodiscard]] const detect::Detector& detector() const { return *detector_; }

    [[nodiscard]] std::string describe() const {
        std::string out;
        for (const detect::Track& track : detector_->tracks()) {
            out += std::format("id {} {:+} Hz, {} Hz wide, {}; ", track.id,
                               track.center - kCentre, track.bandwidth,
                               detect::track_state_name(track.state));
        }
        return out;
    }

private:
    engine::SpectrumGeometry geometry_;
    std::optional<detect::Detector> detector_;
    std::mt19937 generator_{1444};
    std::uniform_real_distribution<float> scatter_{-0.5F, 0.5F};
    dsp::SampleIndex start_ = 0;
    std::uint64_t sequence_ = 0;
};

}  // namespace

// REJECTS: a detector that reads the frame as written, which puts the last
// three a sample rate low, cuts the one across the seam in two, and is right
// about the rest; and one that turns the frame by the wrong amount, which
// moves the rest.
TEST_CASE("a signal anywhere in the band is one track where it was received",
          "[detect][band]") {
    constexpr dsp::Hertz kWidth = 11'000;
    for (const dsp::Hertz offset : {-kRate / 2 + 6'000, dsp::Hertz{-300'000}, dsp::Hertz{-1'000},
                                    dsp::Hertz{250'000}, kSeam - 8'000, kSeam, kSeam + 8'000,
                                    kRate / 2 - 7'000}) {
        Band band;
        band.feed(offset, kWidth, 1.5);
        INFO(std::format("signal at {:+} Hz; {}", offset, band.describe()));
        const auto tracks = band.detector().tracks();
        REQUIRE(tracks.size() == 1);
        CHECK(std::abs(tracks[0].center - (kCentre + offset)) <= kBinHz);
        CHECK(std::abs(tracks[0].bandwidth - kWidth) <= 2 * kBinHz);

        // The channel a receiver there is placed on.
        const std::int64_t channel =
            std::llround(static_cast<double>(offset) * kChannels / static_cast<double>(kRate));
        CHECK(tracks[0].channel_valid);
        CHECK(tracks[0].channel == static_cast<std::uint32_t>((channel + kChannels) % kChannels));

        // The level statistics read the frame itself, by another index.
        CHECK(tracks[0].level_mean_db > -65.0);
    }
}

// REJECTS: a tracker that lets go of a drifting signal at the seam and begins
// another one on the other side, or that holds both.
TEST_CASE("a signal followed across the seam stays one track", "[detect][band]") {
    for (const int direction : {1, -1}) {
        Band band;
        std::optional<std::uint64_t> id;
        for (dsp::Hertz away = -20'000; away <= 20'000; away += 1'000) {
            const dsp::Hertz offset = kSeam + direction * away;
            band.feed(offset, 11'000, 0.4);
            INFO(std::format("signal at {:+} Hz; {}", offset, band.describe()));
            const auto tracks = band.detector().tracks();
            REQUIRE(tracks.size() == 1);
            if (!id.has_value()) {
                id = tracks[0].id;
            }
            CHECK(tracks[0].id == *id);
            CHECK(std::abs(tracks[0].center - (kCentre + offset)) <= 6'000);
        }
        CHECK(band.detector().stats().tracks_born == 1);
    }
}

// The one place a band has to end. A signal across the Nyquist frequency is in
// the samples at both edges, and each edge says what is there. Nothing may be
// listed outside the band, which is what a client would move by a sample rate.
TEST_CASE("a signal across the band's edge is listed at the edges and never outside",
          "[detect][band]") {
    Band band;
    band.feed(-kRate / 2, 11'000, 1.5);
    INFO(band.describe());
    const auto tracks = band.detector().tracks();
    REQUIRE(tracks.size() == 2);
    for (const detect::Track& track : tracks) {
        CHECK(track.center >= kCentre - kRate / 2);
        CHECK(track.center <= kCentre + kRate / 2);
        CHECK(std::abs(std::abs(track.center - kCentre) - kRate / 2) <= 6'000);
    }
}
