// A bare carrier's name against where it falls between two bins of the
// characteriser's own spectrum.
//
// WHAT THIS FILE IS THE RECORD OF
//
// On 2026-12-27 the engine named 4 of 17 bare carriers 2FSK, at 0.98 to 0.99,
// and the other 13 CW. The place in the coarse channel looked like the cause
// and is not: through the probe pool, a carrier with the wrong name got the
// right one when the probe was asked for its exact frequency, and carriers with
// the right name got the wrong one when asked for 5 Hz off. What decides is how
// far the carrier sits from the centre the probe was given, which is the
// detector's estimate and a few hertz out.
//
// At the probe pool's 12000 S/s floor bucket and two second dwell the spectrum's
// bins are 11.72 Hz. With the carrier about half way between two of them, the
// window's own skirt four bins away reads as a second line, and the measured
// spacing was 46.9 Hz, four bins, in every wrong call. No receiver is needed to
// show it, so these extracts are a carrier and noise and nothing else.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "core/characterise/catalogue.h"
#include "core/characterise/characterise.h"
#include "core/dsp/synth/channel.h"
#include "core/dsp/types.h"
#include "tests/characterise/signal_lab.h"

using namespace revenant;
using characterise::ModulationFamily;

namespace {

constexpr std::uint64_t kSeed = 20261227;
constexpr dsp::SampleRate kRate = 12000;

// Two seconds, the probe pool's dwell at this bucket.
constexpr std::size_t kSamples = 24000;

[[nodiscard]] characterise::Characterisation carrier_at(dsp::Hertz offset, double snr_2500_db)
{
    auto samples = characterise_test::pure_tone(kSamples, kRate, offset, 1.0);
    const auto added = siggen::add_awgn(
        dsp::ComplexSpan(samples), siggen::NoiseLevel::snr_in_2500_hz_db(snr_2500_db), kRate,
        kSeed + static_cast<std::uint64_t>(offset + 1000));
    REQUIRE(added.has_value());

    characterise::CharacteriseConfig config;
    config.rate = kRate;
    // The width the detector gave the engine's carriers.
    config.detection_bandwidth_hz = 732.0;
    auto result = characterise::characterise(dsp::ConstComplexSpan(samples), config);
    REQUIRE(result.has_value());
    return *result;
}

[[nodiscard]] std::string describe(dsp::Hertz offset, double level,
                                   const characterise::Characterisation& result)
{
    return std::format("{:+} Hz at {} dB: {} at {:.3f}, pair share {:.3f}, third {:.3f}, "
                       "spacing {:.1f} Hz",
                       offset, level, characterise::modulation_family_name(result.family),
                       result.family_confidence, result.tone_pair_share, result.tone_pair_third,
                       result.tone_pair_spacing_hz);
}

}  // namespace

// REJECTS: a tone pair whose second tone is the first one's own skirt. The
// offsets are the carrier's distance from the probe's centre on the engine's
// run, so the wrong names of that run are among the right ones.
TEST_CASE("the engine's bare carriers are carriers at every offset it probed them with",
          "[characterise][carrier_name]")
{
    // -870, +130, +280 and +730 kHz were the wrong ones: -29 and -5 Hz.
    const dsp::Hertz offsets[] = {-49, -29, -20, -15, -10, -5, 0, 10, 20, 25, 49};
    for (const dsp::Hertz offset : offsets) {
        const auto result = carrier_at(offset, 30.0);
        INFO(describe(offset, 30.0, result));
        CHECK(result.family == ModulationFamily::Unmodulated);
        CHECK_FALSE(result.fsk_tone_pair);
    }
}

// REJECTS: a fix that moves the wrong name to another offset or another level.
// Every hertz across two bins, from a weak carrier to one whose skirt stands
// far clear of the noise.
TEST_CASE("a bare carrier is a carrier wherever it falls between two bins",
          "[characterise][carrier_name]")
{
    for (const double level : {10.0, 20.0, 30.0, 40.0, 60.0}) {
        std::string wrong;
        for (dsp::Hertz offset = -12; offset <= 12; ++offset) {
            const auto result = carrier_at(offset, level);
            if (result.family != ModulationFamily::Unmodulated) {
                wrong += describe(offset, level, result) + "\n";
            }
        }
        INFO(wrong);
        CHECK(wrong.empty());
    }
}
