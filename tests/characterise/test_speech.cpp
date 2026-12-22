// Whether the audio is somebody talking, core/characterise/speech.h.
//
// WHAT THIS FILE CAN AND CANNOT SAY. The tree holds no recordings
// (tests/corpus/README.md), so the talkers here are two synthetic ones:
// tools/siggen/speech.h's with accents on, which is the same on every machine,
// and Windows' own voice, which is a good deal closer to a person and is
// skipped where there is none. Neither is a real voice off the air. The rates
// against recorded readers and recorded music are in docs/detection.md,
// "Speech", with how they were measured; music here is a generated tune, and
// holding still for a generated tune is a weaker claim than that table's.
//
// Every signal goes through a modulator, noise at an SNR in 2500 Hz, and the
// demodulator the detector would use on it. A case that must stay shut says so
// at every seed; a case that must open is counted, because one look is allowed
// to miss.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <numbers>
#include <print>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "core/characterise/speech.h"
#include "core/dsp/synth/channel.h"
#include "core/dsp/synth/modulators.h"
#include "tests/characterise/signal_lab.h"
#include "tests/transcribe/spoken_clip.h"
#include "tools/siggen/speech.h"

using namespace revenant;
using characterise::SpeechDemod;

namespace {

constexpr double kTau = 2.0 * std::numbers::pi;

// The rate a listening probe collects NFM at, used for every mode.
constexpr dsp::SampleRate kRate = 48'000;
constexpr double kLookSeconds = 3.0;
constexpr auto kLook = static_cast<std::size_t>(kLookSeconds * static_cast<double>(kRate));

constexpr std::array<std::pair<SpeechDemod, const char*>, 4> kModes = {{
    {SpeechDemod::Am, "AM"},
    {SpeechDemod::Fm, "NFM"},
    {SpeechDemod::Usb, "USB"},
    {SpeechDemod::Lsb, "LSB"},
}};

using Audio = std::vector<float>;

// The audio on a signal of that kind, centred on the band it occupies as the
// detector would centre it, with noise at `snr_db` in 2500 Hz.
[[nodiscard]] std::vector<dsp::Complex32> on_air(const Audio& audio, SpeechDemod mode,
                                                 double snr_db, std::uint64_t seed) {
    siggen::ModulatorConfig common;
    common.rate = kRate;
    common.seed = seed;
    Expected<siggen::GeneratedSignal> made = fail("no mode");
    if (mode == SpeechDemod::Am) {
        siggen::AmParams am;
        am.modulation_index = 0.8;
        made = siggen::generate_am(common, am, audio.size(), audio);
    } else if (mode == SpeechDemod::Fm) {
        siggen::NfmParams nfm;
        nfm.deviation = 2'500;
        made = siggen::generate_nfm(common, nfm, audio.size(), audio);
    } else {
        const bool upper = mode == SpeechDemod::Usb;
        common.carrier_offset = upper ? -1'650 : 1'650;
        made = siggen::generate_ssb(common, siggen::SsbParams{}, upper, audio.size(), audio);
    }
    REQUIRE(made.has_value());
    auto added = siggen::add_awgn(dsp::ComplexSpan(made->samples),
                                  siggen::NoiseLevel::snr_in_2500_hz_db(snr_db), kRate, seed + 9);
    REQUIRE(added.has_value());
    return std::move(made->samples);
}

[[nodiscard]] double occupied(SpeechDemod mode) {
    switch (mode) {
        case SpeechDemod::Am: return 6'000.0;
        case SpeechDemod::Fm: return 11'000.0;
        default: return 2'700.0;
    }
}

[[nodiscard]] characterise::SpeechReading look(std::span<const dsp::Complex32> extract,
                                               SpeechDemod mode) {
    auto reading = characterise::measure_speech(dsp::ConstComplexSpan(extract.data(), extract.size()),
                                                kRate, mode, occupied(mode));
    REQUIRE(reading.has_value());
    return *reading;
}

[[nodiscard]] Audio talker(std::uint64_t seed) {
    siggen_speech::SpeechSpec spec;
    spec.rate = kRate;
    spec.samples = kLook;
    spec.seed = seed;
    spec.accent_semitones = 3.0;
    return siggen_speech::synthesise_speech(spec).audio;
}

// `f` of the time in seconds, sampled over one look.
[[nodiscard]] Audio render(const std::function<double(double)>& f) {
    Audio out(kLook);
    for (std::size_t n = 0; n < out.size(); ++n) {
        out[n] = static_cast<float>(f(static_cast<double>(n) / static_cast<double>(kRate)));
    }
    return out;
}

// Phase-continuous audio FSK: one of `tones` every 1/baud seconds.
[[nodiscard]] Audio tone_data(const std::vector<double>& tones, double baud, std::uint64_t seed) {
    std::mt19937_64 engine(seed);
    Audio out(kLook);
    double phase = 0.0;
    std::size_t symbol = static_cast<std::size_t>(-1);
    double hz = tones.front();
    for (std::size_t n = 0; n < out.size(); ++n) {
        const auto at = static_cast<std::size_t>(static_cast<double>(n) * baud /
                                                 static_cast<double>(kRate));
        if (at != symbol) {
            symbol = at;
            hz = tones[engine() % tones.size()];
        }
        phase = std::fmod(phase + kTau * hz / static_cast<double>(kRate), kTau);
        out[n] = static_cast<float>(0.5 * std::sin(phase));
    }
    return out;
}

// A tune: notes of a scale a quarter of a second to half a second long, five
// harmonics each, struck and decaying, over a held chord.
[[nodiscard]] Audio tune(std::uint64_t seed) {
    std::mt19937_64 engine(seed);
    constexpr std::array<int, 8> kScale = {0, 2, 4, 5, 7, 9, 11, 12};
    Audio out(kLook);
    std::size_t n = 0;
    while (n < out.size()) {
        const double hz = 220.0 * std::exp2(kScale[engine() % kScale.size()] / 12.0);
        const std::size_t length = kRate / 4 * (1 + engine() % 2);
        for (std::size_t k = 0; k < length && n < out.size(); ++k, ++n) {
            const double t = static_cast<double>(k) / static_cast<double>(kRate);
            const double at = static_cast<double>(n) / static_cast<double>(kRate);
            double sample = 0.0;
            for (int h = 1; h <= 5; ++h) {
                sample += std::sin(kTau * hz * h * t) / h;
            }
            sample *= 0.3 * std::exp(-3.0 * t) * std::min(1.0, t * 200.0);
            for (const double chord : {440.0, 554.4, 659.3}) {
                sample += 0.04 * std::sin(kTau * chord * at);
            }
            out[n] = static_cast<float>(sample);
        }
    }
    return out;
}

struct Impostor {
    std::string name;
    std::function<Audio(std::uint64_t)> make;
};

[[nodiscard]] std::vector<Impostor> impostors() {
    std::vector<Impostor> out;
    out.push_back({"no modulation at all", [](std::uint64_t) { return Audio(kLook, 0.0F); }});
    out.push_back({"a 1 kHz tone", [](std::uint64_t) {
                       return render([](double t) { return 0.5 * std::sin(kTau * 1000.0 * t); });
                   }});
    out.push_back({"two tones", [](std::uint64_t) {
                       return render([](double t) {
                           return 0.3 * std::sin(kTau * 700.0 * t) + 0.3 * std::sin(kTau * 1900.0 * t);
                       });
                   }});
    out.push_back({"mains hum", [](std::uint64_t) {
                       return render([](double t) {
                           double sum = 0.0;
                           for (int h = 1; h <= 25; ++h) {
                               sum += std::sin(kTau * 120.0 * h * t) / h;
                           }
                           return 0.3 * sum;
                       });
                   }});
    out.push_back({"a siren", [](std::uint64_t) {
                       return render([](double t) {
                           // 600 to 1400 Hz and back every four seconds.
                           const double phase =
                               1000.0 * t - 400.0 * 4.0 / kTau * std::cos(kTau * t / 4.0);
                           return 0.5 * std::sin(kTau * phase);
                       });
                   }});
    out.push_back({"tone CW", [](std::uint64_t seed) {
                       // Twenty words a minute of random marks and gaps.
                       std::mt19937_64 engine(seed);
                       std::vector<bool> keyed;
                       while (keyed.size() < 128) {
                           keyed.insert(keyed.end(), engine() % 2 == 0 ? 1 : 3, true);
                           keyed.insert(keyed.end(), engine() % 4 == 0 ? 3 : 1, false);
                       }
                       return render([&](double t) {
                           const auto dit = static_cast<std::size_t>(t / 0.06);
                           return keyed[dit % keyed.size()] ? 0.5 * std::sin(kTau * 700.0 * t) : 0.0;
                       });
                   }});
    out.push_back({"AFSK at 1200 baud", [](std::uint64_t seed) {
                       return tone_data({1200.0, 2200.0}, 1200.0, seed);
                   }});
    out.push_back({"RTTY", [](std::uint64_t seed) {
                       return tone_data({2125.0, 2295.0}, 45.45, seed);
                   }});
    out.push_back({"an eight-tone modem", [](std::uint64_t seed) {
                       return tone_data({750.0, 1000.0, 1250.0, 1500.0, 1750.0, 2000.0, 2250.0, 2500.0},
                                        125.0, seed);
                   }});
    out.push_back({"noise keyed at a syllable's rate", [](std::uint64_t seed) {
                       std::mt19937_64 engine(seed);
                       std::normal_distribution<double> draw(0.0, 0.2);
                       return render([&](double t) {
                           const double swell = std::sin(kTau * 2.0 * t);
                           return draw(engine) * std::max(0.0, swell);
                       });
                   }});
    out.push_back({"digital voice on a discriminator", [](std::uint64_t seed) {
                       // 4800 symbols a second of four levels: C4FM without
                       // its pulse shaping, as an NFM receiver hears it.
                       std::mt19937_64 engine(seed);
                       std::vector<double> levels(16'384);
                       for (double& level : levels) {
                           level = (static_cast<double>(engine() % 4) - 1.5) / 1.5 * 0.7;
                       }
                       return render([&](double t) {
                           return levels[static_cast<std::size_t>(t * 4800.0) % levels.size()];
                       });
                   }});
    out.push_back({"a tune", tune});
    return out;
}

}  // namespace

// REJECTS: a detector that never opens, and one that opens on a single mode.
// Two looks have to agree before a receiver opens (core/detect/refine.h), so a
// talker heard on most looks is heard soon.
TEST_CASE("a synthetic talker is heard on AM, NFM and both sidebands", "[characterise][speech]") {
    constexpr int kTalkers = 12;
    for (const auto& [mode, name] : kModes) {
        int heard = 0;
        for (int k = 0; k < kTalkers; ++k) {
            const auto seed = static_cast<std::uint64_t>(100 + k);
            const auto reading = look(on_air(talker(seed), mode, 25.0, seed), mode);
            heard += reading.measured && reading.confidence >= characterise::kSpeechHeard ? 1 : 0;
        }
        std::println("synthetic talker on {}: {} of {} looks heard", name, heard, kTalkers);
        CHECK(heard * 3 >= kTalkers * 2);
    }
}

TEST_CASE("Windows' voice is heard on AM, NFM and both sidebands", "[characterise][speech]") {
    const auto spoken = test::speak_16k(
        L"Tower, this is November three four five, ten miles to the south at two thousand feet, "
        L"inbound for landing with information kilo. The wind is two seven zero at eight knots. "
        L"Copy that, we will call you again when we have the runway in sight. Thank you very much, "
        L"and have a good afternoon.");
    if (!spoken) {
        SKIP(spoken.error().message);
    }
    // To the look's rate. Three to one with the original's own 8 kHz limit, so
    // what a straight line leaves above 13 kHz is outside every demodulator.
    Audio audio(spoken->size() * 3);
    for (std::size_t n = 0; n < audio.size(); ++n) {
        const std::size_t k = n / 3;
        const float next = k + 1 < spoken->size() ? (*spoken)[k + 1] : 0.0F;
        audio[n] = (*spoken)[k] + (next - (*spoken)[k]) * static_cast<float>(n % 3) / 3.0F;
    }
    float peak = 0.0F;
    for (const float sample : audio) {
        peak = std::max(peak, std::abs(sample));
    }
    REQUIRE(peak > 0.0F);
    for (float& sample : audio) {
        sample *= 0.9F / peak;
    }
    for (const auto& [mode, name] : kModes) {
        const auto extract = on_air(audio, mode, 25.0, 7);
        int heard = 0;
        int looks = 0;
        for (std::size_t at = 0; at + kLook <= extract.size(); at += kLook) {
            const auto reading = look(std::span(extract).subspan(at, kLook), mode);
            heard += reading.confidence >= characterise::kSpeechHeard ? 1 : 0;
            ++looks;
        }
        std::println("Windows' voice on {}: {} of {} looks heard", name, heard, looks);
        REQUIRE(looks >= 3);
        CHECK(heard * 3 >= looks * 2);
    }
}

// REJECTS: any rule on level, on activity or on pitch alone. Every one of
// these has at least one of the three.
TEST_CASE("what is not a voice stays shut in every mode", "[characterise][speech]") {
    for (const Impostor& impostor : impostors()) {
        double worst = 0.0;
        for (const auto& [mode, name] : kModes) {
            // An unmodulated sideband transmits nothing at all: that is the
            // open squelch below.
            if (impostor.name == "no modulation at all" &&
                (mode == SpeechDemod::Usb || mode == SpeechDemod::Lsb)) {
                continue;
            }
            for (const double snr : {30.0, 15.0}) {
                for (std::uint64_t seed = 1; seed <= 3; ++seed) {
                    const auto reading = look(on_air(impostor.make(seed), mode, snr, seed), mode);
                    INFO(impostor.name << " on " << name << " at " << snr << " dB, seed " << seed
                                       << ": " << reading.confidence);
                    CHECK(reading.confidence < characterise::kSpeechHeard);
                    worst = std::max(worst, reading.confidence);
                }
            }
        }
        std::println("{}: highest confidence {:.3f}", impostor.name, worst);
    }
}

// An open squelch: an empty channel, through each demodulator.
TEST_CASE("an open squelch stays shut in every mode", "[characterise][speech]") {
    for (const auto& [mode, name] : kModes) {
        for (std::uint64_t seed = 1; seed <= 10; ++seed) {
            const auto noise = characterise_test::gaussian_noise(kLook, 1.0, seed);
            const auto reading = look(noise, mode);
            INFO(name << ", seed " << seed << ": " << reading.confidence);
            CHECK(reading.confidence < characterise::kSpeechHeard);
        }
    }
}

TEST_CASE("a speech reading refuses what it cannot demodulate", "[characterise][speech]") {
    const std::vector<dsp::Complex32> silence(kLook);
    const dsp::ConstComplexSpan all(silence.data(), silence.size());
    CHECK_FALSE(characterise::measure_speech(all, kRate, SpeechDemod::None, 6'000.0).has_value());
    CHECK_FALSE(characterise::measure_speech(all, 6'000, SpeechDemod::Am, 6'000.0).has_value());

    // Nothing there, and too little of it: no reading rather than a low one.
    const auto dead = characterise::measure_speech(all, kRate, SpeechDemod::Am, 6'000.0);
    REQUIRE(dead.has_value());
    CHECK(dead->confidence == 0.0);
    const auto shorted = characterise::measure_speech(
        dsp::ConstComplexSpan(silence.data(), kRate / 2), kRate, SpeechDemod::Am, 6'000.0);
    REQUIRE(shorted.has_value());
    CHECK_FALSE(shorted->measured);
}
