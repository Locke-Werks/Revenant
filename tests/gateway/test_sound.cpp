// The mix as a client hears it: what goes in as engine audio comes out of the
// Opus packets, at the pitch and level it should have.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <numbers>
#include <span>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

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
    // `right_hz` on the right, which a receiver cannot tell apart without the
    // pilot.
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
            if (station) {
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

// What a client hears of a stream that changes while it plays. A mono part is
// on both sides, as a client plays it.
struct Played {
    struct Run {
        int channels = 0;
        std::size_t start = 0;  // in samples
    };
    std::vector<Run> runs;
    std::vector<float> left;
    std::vector<float> right;
    std::vector<Bytes> packets;

    [[nodiscard]] static std::span<const float> part(const std::vector<float>& side, int from_ms,
                                                     int to_ms)
    {
        return std::span(side).subspan(static_cast<std::size_t>(from_ms) * 48,
                                       static_cast<std::size_t>(to_ms - from_ms) * 48);
    }

    // How sharply the curve bends at its sharpest: a click stands far out of
    // what the tones do by themselves.
    [[nodiscard]] double bend(int from_ms, int to_ms) const
    {
        double most = 0.0;
        for (const auto* side : {&left, &right}) {
            const auto x = part(*side, from_ms, to_ms);
            for (std::size_t i = 2; i < x.size(); ++i) {
                most = std::max(most, std::abs(static_cast<double>(x[i]) - 2.0 * x[i - 1] +
                                               x[i - 2]));
            }
        }
        return most;
    }

    // The longest time under a tenth of `amplitude`, in milliseconds.
    [[nodiscard]] double gap(int from_ms, int to_ms, double amplitude) const
    {
        const auto x = part(left, from_ms, to_ms);
        std::size_t most = 0;
        std::size_t quiet = 0;
        for (const float s : x) {
            quiet = std::abs(static_cast<double>(s)) < 0.1 * amplitude ? quiet + 1 : 0;
            most = std::max(most, quiet);
        }
        return static_cast<double>(most) / 48.0;
    }
};

// `at` is called every 20 ms with the time, before the packet of that time. The
// receivers have filled their reserves by 200 ms.
[[nodiscard]] Played play(SoundStream& stream, const std::vector<Source*>& sources, int until_ms,
                          const std::function<void(int)>& at = {})
{
    std::vector<std::vector<test::Timed<SoundPacket>>> runs;
    Played out;
    std::int64_t fed = 0;
    for (int ms = 0; ms < until_ms; ms += 5) {
        const std::int64_t now = 1'000'000'000 + std::int64_t{ms} * 1'000'000;
        if (ms >= fed) {
            fed += 25;
            for (Source* source : sources) {
                source->feed(now);
            }
        }
        if (ms % 20 != 0) {
            continue;
        }
        if (at) {
            at(ms);
        }
        auto packet = stream.next(now);
        REQUIRE(packet.has_value());
        out.packets.push_back(packet->opus);
        // What makes a client start another decoder.
        if (runs.empty() || packet->sequence == 0) {
            runs.emplace_back();
        }
        REQUIRE(packet->sequence == runs.back().size());
        runs.back().push_back({{}, std::move(*packet)});
    }
    for (const auto& run : runs) {
        const auto pcm = test::decode_opus(run);
        REQUIRE(pcm.has_value());
        out.runs.push_back({pcm->channels, out.left.size()});
        const auto left = pcm->channel(0);
        const auto right = pcm->channel(pcm->channels - 1);
        out.left.insert(out.left.end(), left.begin(), left.end());
        out.right.insert(out.right.end(), right.begin(), right.end());
    }
    REQUIRE(out.left.size() == static_cast<std::size_t>(until_ms) * 48);
    return out;
}

[[nodiscard]] std::unique_ptr<SoundStream> stream_of(int channels)
{
    auto stream = SoundStream::create(channels);
    REQUIRE(stream.has_value());
    return std::move(*stream);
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

TEST_CASE("what a receiver lost is told by its cause", "[sound]")
{
    SoundMix mix(1);
    Source source{.ring = mix.add(1)};
    mix.set_strips({{1, strip()}}, 1, 0.0, kLow, kHigh);
    source.feed(0);
    CHECK(mix.losses().gaps == 0);
    CHECK(mix.losses().missing_ms == 0.0);

    source.index += kSoundRate / 10;
    source.feed(125'000'000);
    CHECK(mix.losses().gaps == 1);
    CHECK(mix.losses().missing_ms == 100.0);
    CHECK(mix.losses().overran_ms == 0.0);
    CHECK(mix.losses().skipped_ms == 0.0);

    // 150 ms are there, half a second fits, and nobody plays any.
    for (int i = 0; i < 20; ++i) {
        source.feed(150'000'000 + i * 25'000'000);
    }
    CHECK(mix.losses().overran_ms == Approx(150.0).margin(1.0));

    // Only of those heard.
    mix.set_strips({{1, strip({.muted = true})}}, 1, 0.0, kLow, kHigh);
    CHECK(mix.losses().gaps == 0);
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

TEST_CASE("a mono stream is the mono mix and nothing else", "[sound]")
{
    const std::map<std::uint32_t, SoundMix::Strip> strips{
        {1, {.mix = {.spatial = true}, .mode = rpc::Demod::Wfm, .hz = 900'000}},
        {2, strip({.gain_db = -3.0}, -900'000)}};
    const auto stream = stream_of(1);
    Source station{.ring = stream->mix().add(1), .station = true};
    Source voice{.ring = stream->mix().add(2), .hz = 600.0};
    stream->mix().set_strips(strips, 1, 0.0, kLow, kHigh);
    const Played got = play(*stream, {&station, &voice}, 1000);
    REQUIRE(got.runs.size() == 1);
    CHECK(got.runs[0].channels == 1);

    // Not placed, not turned down, and byte for byte what the mix gives.
    SoundMix plain(1);
    Source other_station{.ring = plain.add(1), .station = true};
    Source other_voice{.ring = plain.add(2), .hz = 600.0};
    auto unplaced = strips;
    unplaced[1].mix.spatial = false;
    plain.set_strips(unplaced, 1, 0.0, kLow, kHigh);
    auto encoder = SoundEncoder::create(1);
    REQUIRE(encoder.has_value());
    std::vector<Bytes> packets;
    for (int ms = 0; ms < 1000; ms += 5) {
        const std::int64_t now = 1'000'000'000 + std::int64_t{ms} * 1'000'000;
        if (ms % 25 == 0) {
            other_station.feed(now);
            other_voice.feed(now);
        }
        if (ms % 20 == 0) {
            auto packet = (*encoder)->encode(plain.pull(now).data());
            REQUIRE(packet.has_value());
            packets.push_back(std::move(*packet));
        }
    }
    CHECK(got.packets == packets);
}

TEST_CASE("mono and stereo change over while they play", "[sound]")
{
    const bool placed = GENERATE(false, true);
    CAPTURE(placed);
    const auto stream = stream_of(1);
    Source source{.ring = stream->mix().add(1)};
    stream->mix().set_strips({{1, strip({.spatial = placed}, 900'000)}}, 1, 0.0, kLow, kHigh);
    const Played got = play(*stream, {&source}, 2000, [&](int ms) {
        if (ms == 1000) {
            stream->set_channels(2);
        } else if (ms == 1500) {
            stream->set_channels(1);
        }
    });
    // Every 20 ms has its packet, and each stream begins right after the last.
    REQUIRE(got.runs.size() == 3);
    CHECK(got.runs[0].channels == 1);
    CHECK(got.runs[1].channels == 2);
    CHECK(got.runs[2].channels == 1);
    CHECK(got.runs[1].start == 1020 * 48);
    CHECK(got.runs[2].start == 1520 * 48);

    const double steady = got.bend(500, 980);
    CHECK(got.bend(980, 1100) < 1.5 * steady);
    CHECK(got.bend(1480, 1600) < 1.5 * steady);
    CHECK(got.gap(980, 1100, 0.25) <= 20.0);
    CHECK(got.gap(1480, 1600, 0.25) <= 20.0);

    const auto level = [&](const std::vector<float>& side, int from, int to) {
        return test::amplitude_at(Played::part(side, from, to), 1000.0);
    };
    CHECK(level(got.left, 500, 980) == Approx(0.25).epsilon(0.1));
    CHECK(level(got.left, 1600, 1980) == Approx(0.25).epsilon(0.1));
    if (placed) {
        CHECK(level(got.right, 1100, 1480) > 1.2 * level(got.left, 1100, 1480));
    } else {
        CHECK(level(got.left, 1100, 1480) == Approx(0.25).epsilon(0.1));
        CHECK(level(got.right, 1100, 1480) == Approx(0.25).epsilon(0.1));
    }
    CHECK(stream->mix().late_frames() == 0);
    CHECK(stream->mix().realigned() == 0);
}

TEST_CASE("receivers are placed by where they are in the span", "[sound]")
{
    struct Place {
        std::int64_t hz;
        int side;  // -1 left, 0 middle, 1 right
    };
    const Place place = GENERATE(Place{-1'000'000, -1}, Place{0, 0}, Place{1'000'000, 1});
    CAPTURE(place.hz);
    const auto stream = stream_of(2);
    Source source{.ring = stream->mix().add(1)};
    stream->mix().set_strips({{1, strip({.spatial = true}, place.hz)}}, 1, 0.0, kLow, kHigh);
    const Played got = play(*stream, {&source}, 1000);
    const double left = test::amplitude_at(Played::part(got.left, 500, 1000), 1000.0);
    const double right = test::amplitude_at(Played::part(got.right, 500, 1000), 1000.0);
    if (place.side == 0) {
        CHECK(left == Approx(right).epsilon(0.02));
        CHECK(left == Approx(0.25).epsilon(0.1));
    } else {
        CHECK((place.side < 0 ? left / right : right / left) > 1.2);
    }
}

TEST_CASE("the receiver listened to turns the others down", "[sound]")
{
    // How loud the second one is, in decibels against itself alone.
    const auto second = [](int channels, bool spatial, bool first_muted) {
        const auto stream = stream_of(channels);
        Source first{.ring = stream->mix().add(1), .hz = 600.0};
        Source other{.ring = stream->mix().add(2), .hz = 1700.0};
        stream->mix().set_strips({{1, strip({.muted = first_muted, .spatial = spatial})},
                                  {2, strip({.spatial = spatial})}},
                                 1, 0.0, kLow, kHigh);
        const Played got = play(*stream, {&first, &other}, 1000);
        return 20.0 * std::log10(
                          test::amplitude_at(Played::part(got.left, 500, 1000), 1700.0) / 0.25);
    };
    CHECK(second(2, true, false) == Approx(-6.0).margin(0.7));
    CHECK(second(2, true, true) == Approx(0.0).margin(0.7));
    CHECK(second(2, false, false) == Approx(0.0).margin(0.7));
    CHECK(second(1, true, false) == Approx(0.0).margin(0.7));
}

TEST_CASE("the others stay down while the one listened to catches its breath", "[sound]")
{
    const auto stream = stream_of(2);
    Source first{.ring = stream->mix().add(1), .hz = 600.0, .amplitude = 0.0F};
    Source other{.ring = stream->mix().add(2), .hz = 1700.0};
    stream->mix().set_strips({{1, strip({.spatial = true})}, {2, strip({.spatial = true})}}, 1,
                             0.0, kLow, kHigh);
    // Nothing of the first arrives for a while, as over a retune.
    const auto ring = first.ring;
    const auto spare = stream_of(2);
    const Played got = play(*stream, {&first, &other}, 1500, [&](int ms) {
        if (ms == 800) {
            first.ring = spare->mix().add(1);
        } else if (ms == 1100) {
            first.ring = ring;
        }
    });
    CHECK(stream->mix().late_frames() > 0);
    for (int ms = 960; ms < 1100; ms += 20) {
        INFO(ms);
        CHECK(test::amplitude_at(Played::part(got.left, ms, ms + 20), 1700.0) < 0.16);
    }
}

TEST_CASE("placing and retuning glide", "[sound]")
{
    const auto stream = stream_of(2);
    Source source{.ring = stream->mix().add(1)};
    const auto put = [&](bool spatial, std::int64_t hz) {
        stream->mix().set_strips({{1, strip({.spatial = spatial}, hz)}}, 1, 0.0, kLow, kHigh);
    };
    put(false, 1'000'000);
    const Played got = play(*stream, {&source}, 2500, [&](int ms) {
        if (ms == 1000) {
            put(true, 1'000'000);
        } else if (ms == 1500) {
            put(true, -1'000'000);
        } else if (ms == 2000) {
            put(false, -1'000'000);
        }
    });
    CHECK(got.runs.size() == 1);
    const double steady = got.bend(500, 980);
    const auto side = [&](int from) {
        return test::amplitude_at(Played::part(got.right, from, from + 380), 1000.0) /
               test::amplitude_at(Played::part(got.left, from, from + 380), 1000.0);
    };
    CHECK(side(600) == Approx(1.0).epsilon(0.02));
    CHECK(side(1120) > 1.2);
    CHECK(side(1620) < 1.0 / 1.2);
    CHECK(side(2120) == Approx(1.0).epsilon(0.02));
    for (const int at : {1000, 1500, 2000}) {
        INFO(at);
        CHECK(got.bend(at - 20, at + 200) < 2.0 * steady);
        CHECK(got.gap(at - 20, at + 200, 0.25) < 3.0);
    }
}

TEST_CASE("a pilot lost and found again makes no jump", "[sound]")
{
    const auto stream = stream_of(2);
    Source station{.ring = stream->mix().add(1), .station = true};
    stream->mix().set_strips({{1, {.mix = {}, .mode = rpc::Demod::Wfm, .hz = 0}}}, 1, 0.0, kLow,
                             kHigh);
    const Played got = play(*stream, {&station}, 3500, [&](int ms) {
        if (ms == 1000) {
            station.pilot = false;
        } else if (ms == 2000) {
            station.pilot = true;
        }
    });
    CHECK(got.runs.size() == 1);
    const auto apart = [&](int from) {
        return test::amplitude_at(Played::part(got.left, from, from + 400), 1700.0) /
               test::amplitude_at(Played::part(got.right, from, from + 400), 1700.0);
    };
    CHECK(apart(600) < 0.05);
    CHECK(apart(1550) == Approx(1.0).epsilon(0.03));
    CHECK(apart(3000) < 0.05);
    CHECK(got.bend(1000, 3500) < 1.5 * got.bend(500, 1000));

    // Both sides together carry the same all the way through.
    for (int ms = 600; ms < 3400; ms += 100) {
        INFO(ms);
        const double sum = test::amplitude_at(Played::part(got.left, ms, ms + 100), 1000.0) +
                           test::amplitude_at(Played::part(got.right, ms, ms + 100), 1000.0);
        CHECK(sum == Approx(0.25 * 0.88).epsilon(0.15));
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
