// tools/gateway/base/voice_gain.h: the phone hearing decoded voice at the level the
// desktop plays it. Each case names the wrong implementation it rejects.

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/base/voice_gain.h"

namespace {

using revenant::gateway::base::is_digital_voice;
using revenant::gateway::base::parse_voice_gain_db;
using revenant::gateway::base::VoiceGainSource;
namespace rpc = revenant::rpc;
namespace ui = revenant::ui;

}  // namespace

TEST_CASE("voiceGainDb parses by the desktop's rules", "[gateway][voicegain]")
{
    CHECK(parse_voice_gain_db("30") == 30.0);
    CHECK(parse_voice_gain_db("12") == 12.0);
    // Whole decibels: the control steps in them, and the desktop rounds.
    CHECK(parse_voice_gain_db("12.4") == 12.0);
    CHECK(parse_voice_gain_db("12.6") == 13.0);
    // Clamped to the travel, not wrapped or refused.
    CHECK(parse_voice_gain_db("99") == ui::kVoiceGainMaxDb);
    CHECK(parse_voice_gain_db("-5") == 0.0);
    // Not a number is zero, never silence and never the maximum.
    CHECK(parse_voice_gain_db("nan") == 0.0);
    CHECK(parse_voice_gain_db("loud") == 0.0);
    CHECK(parse_voice_gain_db("") == 0.0);
    CHECK(parse_voice_gain_db("12 dB") == 0.0);
    // Missing is the stream as the engine sent it.
    CHECK(parse_voice_gain_db(std::nullopt) == 0.0);
}

TEST_CASE("the boost is read from audio/voiceGainDb and cached", "[gateway][voicegain]")
{
    using Clock = VoiceGainSource::Clock;
    std::map<std::string, std::string> values{{"voiceGainDb", "20"}};
    int reads = 0;
    Clock::time_point now = Clock::now();
    VoiceGainSource source(
        [&](std::string_view name) -> std::optional<std::string> {
            ++reads;
            const auto at = values.find(std::string(name));
            return at == values.end() ? std::nullopt : std::optional(at->second);
        },
        [&] { return now; }, std::chrono::seconds(2));

    CHECK(source.current() == 20.0);
    values["voiceGainDb"] = "6";
    now += std::chrono::milliseconds(1900);
    // Inside the interval the registry is not touched again.
    CHECK(source.current() == 20.0);
    CHECK(reads == 1);
    now += std::chrono::milliseconds(200);
    CHECK(source.current() == 6.0);

    values.clear();
    now += std::chrono::seconds(3);
    CHECK(source.current() == 0.0);
}

TEST_CASE("only decoded voice modes are digital voice", "[gateway][voicegain]")
{
    CHECK(is_digital_voice(rpc::Demod::P25p1));
    CHECK(is_digital_voice(rpc::Demod::Dmr));
    CHECK(is_digital_voice(rpc::Demod::Dstar));
    CHECK(is_digital_voice(rpc::Demod::Tetra));
    CHECK_FALSE(is_digital_voice(rpc::Demod::Nfm));
    CHECK_FALSE(is_digital_voice(rpc::Demod::Wfm));
    CHECK_FALSE(is_digital_voice(rpc::Demod::Am));
    CHECK_FALSE(is_digital_voice(rpc::Demod::Usb));
    CHECK_FALSE(is_digital_voice(rpc::Demod::Raw));
}
