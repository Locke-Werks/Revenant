// Spatial audio: audio/spatial.h on its own, and through AudioMix against real
// AudioRings, with the slots filled the way the player fills them.
//
// Each case names the wrong implementation it rejects. The sides are measured
// in both of the things a listener uses, the arrival time and the level, and
// for decoded voice inside the voice band, because a stage that only worked
// above 4 kHz would place an nfm receiver and leave P25 in the middle.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <vector>

#include "audio/audio_mix.h"
#include "audio/audio_ring.h"
#include "audio/mix_slots.h"
#include "audio/spatial.h"
#include "audio/voice_gain.h"
#include "models/receiver_rack.h"

using revenant::rpc::AudioChunk;
using namespace revenant::ui;

namespace {

constexpr std::uint32_t kDevice = 48'000;
constexpr std::uint32_t kVoice = 8'000;
constexpr double kPi = std::numbers::pi;

// A 2.4 MHz span around 852.5 MHz.
constexpr double kLow = 851.3e6;
constexpr double kHigh = 853.7e6;
constexpr double kMid = 852.5e6;

// `frames` of a function of the stream index, as one chunk from index zero.
template <typename F>
[[nodiscard]] AudioChunk chunk_of(std::uint32_t rate, std::size_t frames, F&& f,
                                  std::uint16_t channels = 1)
{
    AudioChunk chunk;
    chunk.sample_rate = rate;
    chunk.channel_count = channels;
    chunk.sample_index = 0;
    chunk.squelch_open = true;
    chunk.samples.resize(frames * channels);
    for (std::size_t n = 0; n < frames; ++n) {
        for (std::uint16_t c = 0; c < channels; ++c) {
            chunk.samples[n * channels + c] = static_cast<float>(f(n, c));
        }
    }
    return chunk;
}

[[nodiscard]] auto tone(double hz, std::uint32_t rate, double amplitude)
{
    return [=](std::size_t n, std::uint16_t) {
        return amplitude * std::sin(2.0 * kPi * hz * static_cast<double>(n) / rate);
    };
}

// The complex amplitude of `hz` in one channel, over whole cycles.
struct Phasor {
    double re = 0.0;
    double im = 0.0;
    [[nodiscard]] double size() const { return std::hypot(re, im); }
};

[[nodiscard]] Phasor phasor(const std::vector<float>& out, std::size_t stride,
                            std::size_t channel, double hz)
{
    Phasor sum;
    const std::size_t frames = out.size() / stride;
    for (std::size_t n = 0; n < frames; ++n) {
        const double angle = 2.0 * kPi * hz * static_cast<double>(n) / kDevice;
        sum.re += static_cast<double>(out[n * stride + channel]) * std::cos(angle);
        sum.im -= static_cast<double>(out[n * stride + channel]) * std::sin(angle);
    }
    sum.re *= 2.0 / static_cast<double>(frames);
    sum.im *= 2.0 / static_cast<double>(frames);
    return sum;
}

// How far the right ear leads the left on a tone, in level and in time. Only
// for a tone whose half period is longer than the largest delay, about
// 870 us, so under 570 Hz, or the phase does not say which ear is first.
struct Sides {
    double level_db = 0.0;
    double lead_us = 0.0;
};

[[nodiscard]] Sides sides_at(const std::vector<float>& out, std::size_t stride, double hz)
{
    const Phasor left = phasor(out, stride, 0, hz);
    const Phasor right = phasor(out, stride, 1, hz);
    const double cross_re = right.re * left.re + right.im * left.im;
    const double cross_im = right.im * left.re - right.re * left.im;
    return Sides{20.0 * std::log10(right.size() / left.size()),
                 std::atan2(cross_im, cross_re) / (2.0 * kPi * hz) * 1e6};
}

// What the published formulas say a source hard to one side does between the
// ears, written out here rather than read from audio/spatial.h: Woodworth's
// delay, and Brown and Duda's filter with alpha at 0 degrees for the near ear
// and at 180 for the far one. The filter leads at the near ear, so a tone's
// delay is longer than Woodworth's by up to 219 us at the bottom of the band.
// The level has the far ear's 6 dB on top.
[[nodiscard]] Sides published_side(double hz)
{
    const double w0 = 343.0 / 0.0875;
    const double x = 2.0 * kPi * hz / (2.0 * w0);
    const double near_alpha = 2.0;
    const double far_alpha = 1.05 + 0.95 * std::cos(180.0 / 150.0 * kPi);
    const double woodworth = (0.5 * kPi + 1.0) / w0;
    return Sides{20.0 * std::log10(std::hypot(1.0, near_alpha * x) /
                                   std::hypot(1.0, far_alpha * x)) +
                     6.0,
                 1e6 * (woodworth + (std::atan(near_alpha * x) - std::atan(far_alpha * x)) /
                                        (2.0 * kPi * hz))};
}

// The largest change of slope from one frame to the next in one channel,
// which is what a step or a kink is and a glide is not.
[[nodiscard]] double kink(const std::vector<float>& out, std::size_t stride, std::size_t channel)
{
    double worst = 0.0;
    for (std::size_t n = 2; n < out.size() / stride; ++n) {
        const auto at = [&](std::size_t i) {
            return static_cast<double>(out[i * stride + channel]);
        };
        worst = std::max(worst, std::abs(at(n) - 2.0 * at(n - 1) + at(n - 2)));
    }
    return worst;
}

// A rack as EngineLink publishes one: masks, gains, frequencies and stream
// ids, turned into slots by the player's own fill_mix_slots.
struct Rack {
    static constexpr std::size_t kSlots = kMaxReceivers;

    std::unique_ptr<std::array<AudioRing, kSlots>> rings =
        std::make_unique<std::array<AudioRing, kSlots>>();
    std::array<AudioRing*, kSlots> pointers{};
    std::array<MixSlot, kSlots> slots{};
    std::array<float, kSlots> gains{};
    std::array<double, kSlots> hz{};
    std::array<std::uint64_t, kSlots> streams{};
    MixMasks masks;
    bool spatial = true;
    int lead = 0;
    int focus = -1;

    Rack()
    {
        for (std::size_t i = 0; i < kSlots; ++i) {
            (*rings)[i].set_depth_millis(5'000);
            pointers[i] = &(*rings)[i];
            gains[i] = 1.0F;
            hz[i] = kMid;
            streams[i] = i + 1;
        }
    }

    void hear(std::size_t slot, double at_hz, const AudioChunk& chunk, bool voice = false)
    {
        (*rings)[slot].write(chunk);
        hz[slot] = at_hz;
        masks.heard |= std::uint64_t{1} << slot;
        if (voice) {
            masks.voice |= std::uint64_t{1} << slot;
        }
    }

    void unhear(std::size_t slot) { masks.heard &= ~(std::uint64_t{1} << slot); }

    MixPull pull(AudioMix& mix, std::vector<float>& out, std::size_t frames)
    {
        fill_mix_slots(
            masks, [this](std::size_t s) { return gains[s]; },
            [this](std::size_t s) { return span_azimuth(hz[s], kLow, kHigh); },
            [this](std::size_t s) { return streams[s]; }, slots);
        out.assign(frames * static_cast<std::size_t>(mix.out_channels()), -99.0F);
        const MixControl control{
            .lead = lead, .strips = slots, .spatial = spatial, .focus = focus};
        return mix.pull(pointers, control, out.data(), frames);
    }

    // Ten 10 ms pulls joined, after `settle` more thrown away.
    [[nodiscard]] std::vector<float> listen(AudioMix& mix, int settle = 20, int pulls = 10)
    {
        std::vector<float> all;
        std::vector<float> one;
        for (int i = 0; i < settle + pulls; ++i) {
            static_cast<void>(pull(mix, one, 480));
            if (i >= settle) {
                all.insert(all.end(), one.begin(), one.end());
            }
        }
        return all;
    }
};

}  // namespace

TEST_CASE("spatial audio: a frequency maps to a side of the span", "[audio][spatial]")
{
    // REJECTS: an azimuth past the ear for a receiver outside the span, which
    // a front-end move leaves for the moment before the engine removes it, and
    // a division by the zero width of a span nobody has described yet.
    const auto quarter = static_cast<float>(0.5 * kPi);
    CHECK(span_azimuth(kLow, kLow, kHigh) == -quarter);
    CHECK(span_azimuth(kMid, kLow, kHigh) == 0.0F);
    CHECK(span_azimuth(kHigh, kLow, kHigh) == quarter);
    CHECK(span_azimuth(kLow - 1e6, kLow, kHigh) == -quarter);
    CHECK(span_azimuth(kHigh + 1e6, kLow, kHigh) == quarter);
    CHECK(span_azimuth(kMid, kMid, kMid) == 0.0F);
    CHECK(span_azimuth(kMid, kHigh, kLow) == 0.0F);
    CHECK(span_azimuth(std::nan(""), kLow, kHigh) == 0.0F);

    float before = -2.0F;
    for (int i = 0; i <= 100; ++i) {
        const float now = span_azimuth(kLow + (kHigh - kLow) * i / 100.0, kLow, kHigh);
        CHECK(now > before);
        before = now;
    }
}

TEST_CASE("spatial audio: decoded voice at 8000 is heard on its own side", "[audio][spatial]")
{
    // REJECTS: a level cue that lives above 4 kHz, where an 8000 S/s stream
    // has nothing, and a path that places analog receivers and copies voice
    // to both ears as it came.
    for (const bool high : {false, true}) {
        Rack rack;
        rack.hear(3, high ? kHigh : kLow, chunk_of(kVoice, 8'000, [](std::size_t n, std::uint16_t c) {
                      return tone(300.0, kVoice, 0.1)(n, c) + tone(500.0, kVoice, 0.1)(n, c) +
                             tone(1'500.0, kVoice, 0.1)(n, c) + tone(3'000.0, kVoice, 0.05)(n, c);
                  }),
                  true);
        AudioMix mix(kDevice, 2);
        const std::vector<float> out = rack.listen(mix);
        const double sign = high ? 1.0 : -1.0;

        for (const double hz : {300.0, 500.0}) {
            const Sides sides = sides_at(out, 2, hz);
            INFO((high ? "high" : "low") << " edge, " << hz << " Hz: right leads by "
                                         << sides.lead_us << " us and " << sides.level_db
                                         << " dB");
            CHECK(std::abs(sign * sides.lead_us - published_side(hz).lead_us) < 5.0);
            CHECK(std::abs(sign * sides.level_db - published_side(hz).level_db) < 0.2);
            CHECK(sign * sides.level_db > 6.0);
        }
        for (const double hz : {1'500.0, 3'000.0}) {
            const Sides sides = sides_at(out, 2, hz);
            INFO(hz << " Hz: right over left " << sides.level_db << " dB");
            CHECK(std::abs(sign * sides.level_db - published_side(hz).level_db) < 0.5);
            CHECK(sign * sides.level_db > 12.0);
        }
    }
}

TEST_CASE("spatial audio: off leaves the mix bit for bit", "[audio][spatial]")
{
    // REJECTS: any part of the spatial stage run with the switch off. The
    // expected samples are written out from the inputs rather than read from a
    // second mix, so a change to both would not pass: at the device's rate a
    // stream is copied, scaled by its gain and summed.
    const auto a = [](std::size_t n) { return static_cast<float>(0.2 * std::sin(0.05 * n)); };
    const auto l = [](std::size_t n) { return static_cast<float>(0.15 * std::sin(0.031 * n)); };
    const auto r = [](std::size_t n) { return static_cast<float>(0.1 * std::cos(0.017 * n)); };

    for (const int channels : {1, 2, 6}) {
        Rack rack;
        rack.spatial = false;
        rack.focus = 0;
        rack.gains[1] = 0.5F;
        rack.hear(0, kLow, chunk_of(kDevice, 9'600, [&](std::size_t n, std::uint16_t) {
                      return a(n);
                  }));
        rack.hear(1, kHigh, chunk_of(kDevice, 9'600, [&](std::size_t n, std::uint16_t c) {
                      return c == 0 ? l(n) : r(n);
                  }, 2));

        AudioMix mix(kDevice, channels);
        std::vector<float> out;
        bool same = true;
        for (std::size_t pull = 0; pull < 10; ++pull) {
            static_cast<void>(rack.pull(mix, out, 480));
            for (std::size_t i = 0; i < 480; ++i) {
                const std::size_t n = pull * 480 + i;
                for (int c = 0; c < channels; ++c) {
                    float want = 0.0F;
                    want += 1.0F * a(n);
                    if (channels == 1) {
                        want += 0.5F * (0.0F + l(n) + r(n)) / 2.0F;
                    } else if (c < 2) {
                        want += 0.5F * (c == 0 ? l(n) : r(n));
                    }
                    same = same &&
                           out[i * static_cast<std::size_t>(channels) +
                               static_cast<std::size_t>(c)] == want;
                }
            }
        }
        INFO(channels << " channels");
        CHECK(same);
    }
}

TEST_CASE("spatial audio: off again is the plain mix again", "[audio][spatial]")
{
    // REJECTS: a switch that leaves a stage in the path once it has been on.
    // Two mixes on the same streams, one switched on and off along the way.
    Rack plain;
    plain.spatial = false;
    Rack toggled;
    for (Rack* rack : {&plain, &toggled}) {
        rack->hear(0, kLow, chunk_of(kVoice, 8'000, tone(440.0, kVoice, 0.2)), true);
        rack->hear(1, kHigh, chunk_of(kDevice, 48'000, tone(700.0, kDevice, 0.2)));
    }
    AudioMix a(kDevice, 2);
    AudioMix b(kDevice, 2);
    std::vector<float> out_a;
    std::vector<float> out_b;
    for (int i = 0; i < 40; ++i) {
        toggled.spatial = i >= 10 && i < 20;
        static_cast<void>(plain.pull(a, out_a, 480));
        static_cast<void>(toggled.pull(b, out_b, 480));
        INFO("pull " << i);
        if (i < 10 || i >= 24) {
            CHECK(out_a == out_b);
        } else if (i < 20) {
            CHECK(out_a != out_b);
        }
    }
}

TEST_CASE("spatial audio: an analog receiver goes left, ahead and right", "[audio][spatial]")
{
    // REJECTS: a pan with no delay, a delay with no level, and a centre that
    // is not flat: dead ahead both ears get the stream itself, delayed.
    for (const double at : {kLow, kMid, kHigh}) {
        Rack rack;
        rack.hear(0, at, chunk_of(kDevice, 48'000, tone(500.0, kDevice, 0.2)));
        AudioMix mix(kDevice, 2);
        const std::vector<float> out = rack.listen(mix);
        const Sides sides = sides_at(out, 2, 500.0);
        INFO("at " << at / 1e6 << " MHz the right leads by " << sides.lead_us << " us and "
                   << sides.level_db << " dB");
        if (at == kMid) {
            bool same = true;
            for (std::size_t n = 0; n < out.size(); n += 2) {
                same = same && out[n] == out[n + 1];
            }
            CHECK(same);
            CHECK(std::abs(phasor(out, 2, 0, 500.0).size() - 0.2) < 1e-5);
        } else {
            const double sign = at == kHigh ? 1.0 : -1.0;
            CHECK(std::abs(sign * sides.lead_us - published_side(500.0).lead_us) < 5.0);
            CHECK(std::abs(sign * sides.level_db - published_side(500.0).level_db) < 0.2);
        }
    }

    // Partway across, partway over.
    Rack rack;
    rack.hear(0, 0.5 * (kMid + kHigh), chunk_of(kDevice, 48'000, tone(500.0, kDevice, 0.2)));
    AudioMix mix(kDevice, 2);
    const Sides half = sides_at(rack.listen(mix), 2, 500.0);
    CHECK(half.lead_us > 380.0);
    CHECK(half.lead_us < published_side(500.0).lead_us - 200.0);
    CHECK(half.level_db > 3.0);
    CHECK(half.level_db < published_side(500.0).level_db);
}

TEST_CASE("spatial audio: left and right are mirror images", "[audio][spatial]")
{
    // REJECTS: a sign or an ear swapped in one of the two paths.
    const auto play = [](double at) {
        Rack rack;
        rack.hear(0, at, chunk_of(kDevice, 24'000, [](std::size_t n, std::uint16_t c) {
                      return tone(350.0, kDevice, 0.2)(n, c) + tone(4'100.0, kDevice, 0.1)(n, c);
                  }));
        AudioMix mix(kDevice, 2);
        return rack.listen(mix, 0, 20);
    };
    const std::vector<float> low = play(kMid - 700e3);
    const std::vector<float> high = play(kMid + 700e3);
    double worst = 0.0;
    for (std::size_t n = 0; n < low.size(); n += 2) {
        worst = std::max({worst, std::abs(static_cast<double>(low[n]) - high[n + 1]),
                          std::abs(static_cast<double>(low[n + 1]) - high[n])});
    }
    INFO("worst difference " << worst);
    CHECK(worst < 1e-6);
}

TEST_CASE("spatial audio: a rack of voice and analog keeps each on its side", "[audio][spatial]")
{
    // REJECTS: one placement for the whole mix, and a lead or a rate that
    // decides who is placed. Slot 40 is past the sixteen the mix once read.
    Rack rack;
    rack.lead = 1;
    rack.hear(0, kLow, chunk_of(kVoice, 8'000, tone(300.0, kVoice, 0.1)), true);
    rack.hear(1, kHigh, chunk_of(kDevice, 48'000, tone(400.0, kDevice, 0.1)));
    rack.hear(2, kHigh, chunk_of(kVoice, 8'000, tone(500.0, kVoice, 0.1)), true);
    rack.hear(40, kLow, chunk_of(kDevice, 48'000, tone(550.0, kDevice, 0.1)));
    AudioMix mix(kDevice, 2);
    const std::vector<float> out = rack.listen(mix);
    for (const auto& [hz, sign] : {std::pair{300.0, -1.0}, {400.0, 1.0}, {500.0, 1.0},
                                   {550.0, -1.0}}) {
        const Sides sides = sides_at(out, 2, hz);
        INFO(hz << " Hz: right leads by " << sides.lead_us << " us and " << sides.level_db
                << " dB");
        CHECK(sign * sides.lead_us > 600.0);
        CHECK(sign * sides.level_db > 6.0);
    }
}

TEST_CASE("spatial audio: the DV level lifts voice and nothing else", "[audio][spatial]")
{
    // REJECTS: the voice mask left out of the placed path, or put on the
    // wrong slot.
    const auto levels = [](double db) {
        Rack rack;
        rack.masks.voice_gain = voice_gain_amplitude(db);
        rack.hear(0, kLow, chunk_of(kVoice, 8'000, tone(400.0, kVoice, 0.02)), true);
        rack.hear(1, kLow, chunk_of(kDevice, 48'000, tone(700.0, kDevice, 0.02)));
        AudioMix mix(kDevice, 2);
        const std::vector<float> out = rack.listen(mix);
        return std::pair{phasor(out, 2, 0, 400.0).size(), phasor(out, 2, 0, 700.0).size()};
    };
    const auto flat = levels(0.0);
    const auto lifted = levels(12.0);
    CHECK(std::abs(20.0 * std::log10(lifted.first / flat.first) - 12.0) < 0.05);
    CHECK(std::abs(20.0 * std::log10(lifted.second / flat.second)) < 0.05);
}

TEST_CASE("spatial audio: a silent call is silent", "[audio][spatial]")
{
    // REJECTS: a stage that makes something of nothing. An encrypted call and
    // the gap between calls reach the mix as zeros.
    Rack rack;
    rack.masks.voice_gain = voice_gain_amplitude(30.0);
    rack.hear(0, kLow, chunk_of(kVoice, 8'000, [](std::size_t, std::uint16_t) { return 0.0; }),
              true);
    AudioMix mix(kDevice, 2);
    const std::vector<float> out = rack.listen(mix, 0, 20);
    CHECK(std::ranges::all_of(out, [](float v) { return v == 0.0F; }));
}

TEST_CASE("spatial audio: the others sit under a heard focused receiver", "[audio][spatial]")
{
    // REJECTS: ducking against the lead, which falls back to the first heard
    // receiver when the focused one is muted, so something would always be
    // pushed down.
    const auto levels = [](int focus, bool focus_heard) {
        Rack rack;
        rack.hear(0, kMid, chunk_of(kDevice, 48'000, tone(400.0, kDevice, 0.1)));
        rack.hear(1, kMid, chunk_of(kVoice, 8'000, tone(700.0, kVoice, 0.1)), true);
        rack.focus = focus;
        if (!focus_heard) {
            rack.focus = 2;
        }
        AudioMix mix(kDevice, 2);
        const std::vector<float> out = rack.listen(mix, 60, 10);
        return std::pair{phasor(out, 2, 0, 400.0).size(), phasor(out, 2, 0, 700.0).size()};
    };
    const double under = 0.1 * std::pow(10.0, -kFocusDuckDb / 20.0);
    const auto first = levels(0, true);
    CHECK(std::abs(first.first - 0.1) < 1e-3);
    CHECK(std::abs(first.second - under) < 1e-3);
    const auto second = levels(1, true);
    CHECK(std::abs(second.first - under) < 1e-3);
    CHECK(std::abs(second.second - 0.1) < 1e-3);
    for (const auto& none : {levels(-1, true), levels(0, false)}) {
        CHECK(std::abs(none.first - 0.1) < 1e-3);
        CHECK(std::abs(none.second - 0.1) < 1e-3);
    }
}

TEST_CASE("spatial audio: moving, focusing and switching do not click", "[audio][spatial]")
{
    // REJECTS: a delay or a gain stepped at a pull boundary, a crossfade
    // left out of the switch, and a receiver cut off where its wave happened
    // to be. A 300 Hz tone's own change of slope per frame is 0.2 (2 pi 300 /
    // 48000)^2, 3.1e-4; a step of even 0.005 would be sixteen times that.
    Rack rack;
    rack.lead = 0;
    rack.focus = 0;
    rack.spatial = false;
    rack.hear(0, kMid, chunk_of(kDevice, 96'000, [](std::size_t, std::uint16_t) { return 0.0; }));
    rack.hear(1, kLow, chunk_of(kDevice, 96'000, tone(300.0, kDevice, 0.2)));
    AudioMix mix(kDevice, 2);

    std::vector<float> all;
    std::vector<float> one;
    for (int i = 0; i < 140; ++i) {
        switch (i) {
            case 10: rack.spatial = true; break;
            case 30: rack.hz[1] = kHigh; break;
            case 50: rack.hz[1] = kMid - 200e3; break;
            case 60: rack.focus = 1; break;
            case 75: rack.focus = -1; break;
            case 85: rack.gains[1] = 0.3F; break;
            case 100: rack.spatial = false; break;
            case 101: rack.spatial = true; break;
            case 120: rack.unhear(1); break;
            default: break;
        }
        static_cast<void>(rack.pull(mix, one, 480));
        all.insert(all.end(), one.begin(), one.end());
    }

    // The unmoved tone, and the slope the 5 ms tail starts with after an
    // unhear, which is at most the tone's own slope and the tail's together.
    const double steady = 0.2 * std::pow(2.0 * kPi * 300.0 / kDevice, 2.0);
    const std::size_t gone = 120 * 480 * 2;
    const std::vector<float> moving(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(gone));
    const std::vector<float> leaving(all.begin() + static_cast<std::ptrdiff_t>(gone - 4),
                                     all.end());
    for (const std::size_t ear : {0U, 1U}) {
        INFO("ear " << ear << ": moving " << kink(moving, 2, ear) << ", leaving "
                    << kink(leaving, 2, ear) << ", steady " << steady);
        CHECK(kink(moving, 2, ear) < 3.0 * steady);
        CHECK(kink(leaving, 2, ear) < 0.2 * 2.0 * kPi * 300.0 / kDevice * 1.5);
        CHECK(std::abs(all[all.size() - 2 + ear]) < 1e-5F);
    }
}

TEST_CASE("spatial audio: a new receiver is in place from its first sample", "[audio][spatial]")
{
    // REJECTS: a placer that starts ahead and slides out, and one that slides
    // a slot's new receiver over from where the last one sat, which is what a
    // trunk follower reusing a slot between two pulls would do.
    Rack rack;
    rack.lead = 0;
    rack.hear(0, kMid, chunk_of(kDevice, 96'000, [](std::size_t, std::uint16_t) { return 0.0; }));
    AudioMix mix(kDevice, 2);
    static_cast<void>(rack.listen(mix, 0, 5));

    const auto first_tenth = [&](double at) {
        rack.hear(5, at, chunk_of(kVoice, 8'000, [](std::size_t n, std::uint16_t c) {
                      return tone(400.0, kVoice, 0.2)(n, c);
                  }),
                  true);
        // Two cycles of 400 Hz, 240 frames, straight after the 5 ms fade.
        std::vector<float> out;
        static_cast<void>(rack.pull(mix, out, 480));
        return sides_at(std::vector<float>(out.begin() + 2 * 240, out.end()), 2, 400.0);
    };
    const Sides low = first_tenth(kLow);
    INFO("first pull: right leads by " << low.lead_us << " us and " << low.level_db << " dB");
    CHECK(low.lead_us < -600.0);
    CHECK(low.level_db < -6.0);

    // Another receiver in the same slot, with no pull in between that saw the
    // slot empty.
    (*rack.rings)[5].reset();
    rack.streams[5] = 900;
    const Sides high = first_tenth(kHigh);
    INFO("reused: right leads by " << high.lead_us << " us and " << high.level_db << " dB");
    CHECK(high.lead_us > 600.0);
    CHECK(high.level_db > 6.0);
}

TEST_CASE("spatial audio: a stereo station is folded to one place", "[audio][spatial]")
{
    // REJECTS: placing the left channel and dropping the right. 400 Hz is in
    // the left alone and 500 Hz in the right alone; both go to one side.
    Rack rack;
    rack.hear(0, kHigh, chunk_of(kDevice, 48'000, [](std::size_t n, std::uint16_t c) {
                  return c == 0 ? tone(400.0, kDevice, 0.2)(n, c) : tone(500.0, kDevice, 0.2)(n, c);
              }, 2));
    AudioMix mix(kDevice, 2);
    const std::vector<float> out = rack.listen(mix);
    for (const double hz : {400.0, 500.0}) {
        const Sides sides = sides_at(out, 2, hz);
        CHECK(phasor(out, 2, 1, hz).size() > 0.08);
        CHECK(sides.lead_us > 600.0);
        CHECK(sides.level_db > 6.0);
    }
}

TEST_CASE("spatial audio: six channels get the front pair and one gets the plain mix",
          "[audio][spatial]")
{
    // REJECTS: a placed pair repeated into the surrounds, and a mono output
    // given the left ear.
    Rack rack;
    rack.hear(0, kLow, chunk_of(kDevice, 48'000, tone(500.0, kDevice, 0.2)));
    AudioMix surround(kDevice, 6);
    const std::vector<float> six = rack.listen(surround);
    CHECK(sides_at(six, 6, 500.0).lead_us < -600.0);
    double rest = 0.0;
    for (std::size_t n = 0; n < six.size(); n += 6) {
        for (std::size_t c = 2; c < 6; ++c) {
            rest = std::max(rest, std::abs(static_cast<double>(six[n + c])));
        }
    }
    CHECK(rest == 0.0);

    std::vector<std::vector<float>> mono;
    for (const bool on : {false, true}) {
        Rack one;
        one.spatial = on;
        one.focus = 1;
        one.hear(0, kLow, chunk_of(kDevice, 48'000, tone(500.0, kDevice, 0.2)));
        one.hear(1, kHigh, chunk_of(kVoice, 8'000, tone(700.0, kVoice, 0.2)), true);
        AudioMix mix(kDevice, 1);
        mono.push_back(one.listen(mix, 0, 20));
    }
    CHECK(mono[0] == mono[1]);
}

TEST_CASE("spatial audio: the limiter turns both ears down together", "[audio][spatial]")
{
    // REJECTS: a limiter per ear, which would pull a loud receiver back
    // toward the middle by turning down only the ear it is in.
    const auto play = [](double amplitude) {
        Rack rack;
        rack.hear(0, kLow, chunk_of(kDevice, 48'000, tone(500.0, kDevice, amplitude)));
        AudioMix mix(kDevice, 2);
        return rack.listen(mix);
    };
    const std::vector<float> loud = play(3.0);
    const Sides quiet_sides = sides_at(play(0.1), 2, 500.0);
    const Sides loud_sides = sides_at(loud, 2, 500.0);
    CHECK(std::ranges::all_of(loud, [](float v) {
        return std::abs(static_cast<double>(v)) <= SoftLimiter::kThreshold + 1e-6;
    }));
    INFO("quiet " << quiet_sides.level_db << " dB, limited " << loud_sides.level_db << " dB");
    CHECK(std::abs(loud_sides.level_db - quiet_sides.level_db) < 1.0);
}

TEST_CASE("spatial audio: what a pull of 64 receivers costs", "[.][audio][spatial][cost]")
{
    // Hidden, because it is a measurement and a busy machine would fail it.
    // Run by name; docs/ui-spectrum.md has the figures.
    //
    // Half the streams at 8000 S/s and half at 48000, both through the
    // resampler's kernel, since a real sink's clock trim keeps a 48000 S/s
    // stream off the copy: here the streams are at 47999 for the same path.
    for (const bool on : {false, true}) {
        Rack rack;
        rack.spatial = on;
        rack.focus = 0;
        for (std::size_t i = 0; i < kMaxReceivers; ++i) {
            const std::uint32_t rate = i % 2 == 0 ? kVoice : 47'999;
            rack.hear(i, kLow + (kHigh - kLow) * static_cast<double>(i) / 63.0,
                      chunk_of(rate, rate * 4, tone(300.0 + 10.0 * i, rate, 0.01)), i % 2 == 0);
        }
        AudioMix mix(kDevice, 2);
        std::vector<float> out;
        std::vector<double> took;
        for (int i = 0; i < 300; ++i) {
            const auto from = std::chrono::steady_clock::now();
            static_cast<void>(rack.pull(mix, out, 480));
            took.push_back(std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - from)
                               .count());
        }
        std::ranges::sort(took);
        WARN((on ? "spatial on" : "spatial off")
             << ": median " << took[took.size() / 2] << " ms, 99th percentile "
             << took[took.size() * 99 / 100] << " ms of a 10 ms pull");
        CHECK(took[took.size() / 2] < 10.0);
    }
}
