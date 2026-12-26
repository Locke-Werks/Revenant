// The mix as a client hears it: what goes in as engine audio comes out of the
// Opus packets, at the pitch and level it should have.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <numbers>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/client/test_client.h"
#include "tools/gateway/sound.h"

using namespace revenant;
using namespace revenant::gateway;
using Catch::Approx;

namespace {

// A receiver whose audio is one tone, fed 25 ms at a time by a clock the test
// moves.
struct Source {
    std::shared_ptr<ui::AudioRing> ring;
    double hz = 1000.0;
    float amplitude = 0.25F;
    std::uint64_t index = 0;
    // A broadcast station instead: its multiplex, `hz` on the left and
    // `right_hz` on the right, or `hz` on both without a pilot.
    bool station = false;
    double right_hz = 1700.0;
    bool pilot = true;

    void feed(std::int64_t now_ns)
    {
        rpc::AudioChunk chunk;
        chunk.sample_rate = station ? kMultiplexAudioRate : kSoundRate;
        chunk.sample_index = index;
        chunk.squelch_open = true;
        const auto rate = static_cast<double>(chunk.sample_rate);
        const auto sine = [&](double at) {
            return std::sin(2.0 * std::numbers::pi * at * static_cast<double>(index) / rate);
        };
        for (std::uint32_t i = 0; i < chunk.sample_rate / 40; ++i, ++index) {
            double value = sine(hz);
            if (station && pilot) {
                const double right = sine(right_hz);
                value = (value + right) / 2.0 + (value - right) / 2.0 * sine(38'000.0);
            }
            value *= amplitude;
            if (station && pilot) {
                value += 0.09 * sine(19'000.0);
            }
            chunk.samples.push_back(static_cast<float>(value));
        }
        ring->write(chunk, now_ns);
    }
};

// Two seconds of it, as the client decodes it. The first half second is left
// out: the mix fills its reserve in it.
[[nodiscard]] test::Pcm listen(SoundMix& mix, std::vector<Source*> sources)
{
    auto encoder = SoundEncoder::create(mix.channels());
    REQUIRE(encoder.has_value());
    std::vector<test::Timed<SoundPacket>> packets;
    std::int64_t fed = 0;
    for (std::int64_t ms = 0; ms < 2500; ms += 5) {
        const std::int64_t now = 1'000'000'000 + ms * 1'000'000;
        if (ms >= fed) {
            fed += 25;
            for (Source* source : sources) {
                source->feed(now);
            }
        }
        if (ms % 20 == 0) {
            auto packet = (*encoder)->encode(mix.pull(now).data());
            REQUIRE(packet.has_value());
            if (ms >= 500) {
                packets.push_back({{},
                                   {.sequence = static_cast<std::uint32_t>(packets.size()),
                                    .channels = static_cast<std::uint8_t>(mix.channels()),
                                    .opus = std::move(*packet)}});
            }
        }
    }
    auto pcm = test::decode_opus(packets);
    REQUIRE(pcm.has_value());
    return *pcm;
}

[[nodiscard]] SoundMix::Strip strip(Mix mix = {}, std::int64_t hz = 0)
{
    return {.mix = mix, .mode = rpc::Demod::Nfm, .hz = hz};
}

constexpr double kLow = -1e6;
constexpr double kHigh = 1e6;

}  // namespace

TEST_CASE("a tone comes out as it went in", "[sound]")
{
    SoundMix mix(1);
    Source source{.ring = mix.add(1)};
    REQUIRE(source.ring != nullptr);
    mix.set_strips({{1, strip()}}, 1, 0.0, kLow, kHigh);
    const auto heard = test::measure_tone(listen(mix, {&source}).channel(0));
    CHECK(heard.hz == Approx(1000.0).margin(3.0));
    CHECK(heard.rms == Approx(0.25 / std::numbers::sqrt2).epsilon(0.1));
    CHECK(mix.late_frames() == 0);
}

TEST_CASE("gain, mute and solo are the client's", "[sound]")
{
    SoundMix mix(1);
    Source one{.ring = mix.add(1), .hz = 600.0};
    Source two{.ring = mix.add(2), .hz = 1700.0};

    SECTION("quieter by the decibels asked for")
    {
        mix.set_strips({{1, strip({.gain_db = -12.0})}, {2, strip({.muted = true})}}, 1, 0.0,
                       kLow, kHigh);
        const auto heard = test::measure_tone(listen(mix, {&one, &two}).channel(0));
        CHECK(heard.hz == Approx(600.0).margin(3.0));
        CHECK(heard.rms == Approx(0.25 / std::numbers::sqrt2 / 3.98).epsilon(0.1));
    }
    SECTION("solo leaves the others out")
    {
        mix.set_strips({{1, strip()}, {2, strip({.solo = true})}}, 1, 0.0, kLow, kHigh);
        CHECK(test::measure_tone(listen(mix, {&one, &two}).channel(0)).hz ==
              Approx(1700.0).margin(3.0));
    }
    SECTION("mute wins over solo")
    {
        mix.set_strips({{1, strip()}, {2, strip({.muted = true, .solo = true})}}, 1, 0.0, kLow,
                       kHigh);
        CHECK(test::measure_tone(listen(mix, {&one, &two}).channel(0)).rms < 0.001);
    }
    SECTION("one with no strip is silent")
    {
        mix.set_strips({}, 1, 0.0, kLow, kHigh);
        CHECK(test::measure_tone(listen(mix, {&one, &two}).channel(0)).rms < 0.001);
    }
}

TEST_CASE("a placed receiver is on its side", "[sound]")
{
    SoundMix mix(2);
    Source source{.ring = mix.add(1)};
    mix.set_strips({{1, strip({.spatial = true}, 900'000)}}, 1, 0.0, kLow, kHigh);
    const auto pcm = listen(mix, {&source});
    CHECK(pcm.channels == 2);
    CHECK(test::measure_tone(pcm.channel(1)).rms > 1.2 * test::measure_tone(pcm.channel(0)).rms);
}

TEST_CASE("a stereo station keeps its left and right, and mono is in the middle", "[sound]")
{
    const SoundMix::Strip wfm{.mix = {}, .mode = rpc::Demod::Wfm, .hz = 0};
    SECTION("the station")
    {
        SoundMix mix(2);
        Source station{.ring = mix.add(1), .station = true};
        mix.set_strips({{1, wfm}}, 1, 0.0, kLow, kHigh);
        const auto pcm = listen(mix, {&station});
        const auto left = pcm.channel(0);
        const auto right = pcm.channel(1);
        CHECK(test::measure_tone(left).hz == Approx(1000.0).margin(3.0));
        CHECK(test::measure_tone(right).hz == Approx(1700.0).margin(3.0));
        CHECK(test::amplitude_at(left, 1000.0) > 0.18);
        CHECK(test::amplitude_at(right, 1700.0) > 0.14);
        // 26 dB apart, which leaves room for what Opus adds at 64 kbit/s.
        CHECK(test::amplitude_at(left, 1700.0) < 0.05 * test::amplitude_at(right, 1700.0));
        CHECK(test::amplitude_at(right, 1000.0) < 0.05 * test::amplitude_at(left, 1000.0));
    }
    SECTION("the station without its pilot")
    {
        SoundMix mix(2);
        Source station{.ring = mix.add(1), .station = true, .pilot = false};
        mix.set_strips({{1, wfm}}, 1, 0.0, kLow, kHigh);
        const auto pcm = listen(mix, {&station});
        CHECK(test::amplitude_at(pcm.channel(0), 1000.0) ==
              Approx(test::amplitude_at(pcm.channel(1), 1000.0)).epsilon(0.02));
    }
    SECTION("a mono receiver beside it")
    {
        SoundMix mix(2);
        Source station{.ring = mix.add(1), .station = true};
        Source voice{.ring = mix.add(2), .hz = 600.0};
        mix.set_strips({{1, wfm}, {2, strip()}}, 1, 0.0, kLow, kHigh);
        const auto pcm = listen(mix, {&station, &voice});
        const double left = test::amplitude_at(pcm.channel(0), 600.0);
        CHECK(left == Approx(0.25).epsilon(0.1));
        CHECK(test::amplitude_at(pcm.channel(1), 600.0) == Approx(left).epsilon(0.03));
        CHECK(test::amplitude_at(pcm.channel(0), 1700.0) <
              0.05 * test::amplitude_at(pcm.channel(1), 1700.0));
    }
}

TEST_CASE("the voice gain is for digital voice", "[sound]")
{
    SoundMix mix(1);
    Source source{.ring = mix.add(1), .amplitude = 0.05F};
    auto digital = strip();
    SECTION("analogue is left alone")
    {
        mix.set_strips({{1, digital}}, 1, 12.0, kLow, kHigh);
        CHECK(test::measure_tone(listen(mix, {&source}).channel(0)).rms ==
              Approx(0.05 / std::numbers::sqrt2).epsilon(0.1));
    }
    SECTION("P25 is raised")
    {
        digital.mode = rpc::Demod::P25p1;
        mix.set_strips({{1, digital}}, 1, 12.0, kLow, kHigh);
        CHECK(test::measure_tone(listen(mix, {&source}).channel(0)).rms ==
              Approx(0.05 * 3.98 / std::numbers::sqrt2).epsilon(0.1));
    }
}

TEST_CASE("the slots run out and come back", "[sound]")
{
    SoundMix mix(1);
    std::uint32_t vrx = 1;
    while (mix.add(vrx) != nullptr) {
        ++vrx;
        REQUIRE(vrx < 1000);
    }
    CHECK(vrx > 2);
    mix.remove(1);
    CHECK(mix.add(vrx) != nullptr);
}
