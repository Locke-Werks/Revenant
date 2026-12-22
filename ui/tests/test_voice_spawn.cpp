// Which analog voice detections get a receiver of their own. Each case names
// the wrong implementation it rejects.

#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <string>
#include <vector>

#include "models/label_tune.h"
#include "models/voice_spawn.h"

namespace rpc = revenant::rpc;
using revenant::ui::plan_voice_spawns;

namespace {

// Named, and heard: everything the rule asks for.
[[nodiscard]] rpc::Detection voice(std::int64_t hz, const std::string& mode = "NFM",
                                   double snr = 20.0)
{
    rpc::Detection d;
    d.center_hz = hz;
    d.bandwidth_hz = mode == "USB" || mode == "LSB" ? 2'400 : 9'000;
    d.snr_2500_db = snr;
    d.state = rpc::TrackState::Live;
    d.label.kind = rpc::LabelKind::AnalogModulation;
    d.label.name = mode;
    d.label.confidence = 0.8;
    d.label.may_drive = true;
    d.label.confirmed_depth = 1;
    d.label.path = {{mode, 0.8, true}};
    d.speech_confidence = 0.8;
    d.speech_looks = 2;
    return d;
}

[[nodiscard]] std::size_t opened(const rpc::Detection& d)
{
    return plan_voice_spawns(std::vector<rpc::Detection>{d}, {}, 64).open.size();
}

}  // namespace

TEST_CASE("speech on each analog voice mode gets a receiver in the mode a click sets")
{
    for (const std::string mode : {"AM", "NFM", "USB", "LSB"}) {
        const rpc::Detection d = voice(146'520'000, mode);
        const auto plan = plan_voice_spawns(std::vector<rpc::Detection>{d}, {}, 64);
        INFO(mode);
        REQUIRE(plan.open.size() == 1);
        const auto tune = revenant::ui::label_tune(d.label, 9'000.0);
        CHECK(revenant::ui::kDemodNames[static_cast<std::size_t>(plan.open.front().demod)] ==
              tune.mode);
    }
}

TEST_CASE("signal ID alone opens nothing, however sure it is")
{
    rpc::Detection d = voice(146'520'000);
    d.confidence = 1.0;
    d.margin_confidence = 1.0;
    d.label.confidence = 1.0;
    d.speech_confidence = 0.0;
    d.speech_looks = 0;
    CHECK(opened(d) == 0);

    // Listened to and not heard, and one look that heard, which is all a
    // single look can say.
    d.speech_looks = 6;
    CHECK(opened(d) == 0);
    d.speech_confidence = 0.667;
    d.speech_looks = 1;
    CHECK(opened(d) == 0);

    // An engine from before the field, or a broken one.
    d.speech_confidence = std::numeric_limits<double>::quiet_NaN();
    CHECK(opened(d) == 0);
    d.speech_confidence = 1.0;
    d.speech_looks = 0;
    CHECK(opened(d) == 0);
}

TEST_CASE("speech alone opens nothing, however clearly it is heard")
{
    rpc::Detection d = voice(146'520'000);
    d.speech_confidence = 1.0;
    d.speech_looks = 40;
    REQUIRE(opened(d) == 1);

    SECTION("no name yet") { d.label = {}; }
    SECTION("a name signal ID is not sure of") { d.label.confidence = 0.59; }
    SECTION("a name with no confidence") {
        d.label.confidence = std::numeric_limits<double>::quiet_NaN();
    }
    SECTION("a name nothing has confirmed") {
        d.label.confirmed_depth = 0;
        d.label.path.front().confirmed = false;
    }
    SECTION("a label that may not drive a receiver") { d.label.may_drive = false; }
    SECTION("broadcast FM") { d.label.name = "WFM"; }
    SECTION("a station with HD sidebands") { d.label.name = "FM + HD hybrid"; }
    SECTION("CW") { d.label.name = "CW"; }
    SECTION("digital voice, which is the other switch's") {
        d.label.kind = rpc::LabelKind::Protocol;
        d.label.name = "P25";
    }
    SECTION("a digital family") {
        d.label.kind = rpc::LabelKind::DigitalFamily;
        d.label.name = "4FSK";
    }
    SECTION("NFM leaning to a digital child") { d.label.path.push_back({"4FSK", 0.45, false}); }
    SECTION("a track folded into another") { d.state = rpc::TrackState::Merged; }
    CHECK(opened(d) == 0);
}

TEST_CASE("one stray reading under NFM is not a lean, and a held track still counts")
{
    rpc::Detection d = voice(146'520'000);
    d.label.path.push_back({"4FSK", 0.2, false});
    d.state = rpc::TrackState::Held;
    CHECK(opened(d) == 1);
}

TEST_CASE("a sideband receiver goes on the suppressed carrier, not the middle of the voice")
{
    // Rejects tuning USB to the detection's centre, which puts half the voice
    // under the carrier and outside the filter.
    const std::vector<rpc::Detection> seen{voice(14'201'500, "USB"), voice(7'198'500, "LSB")};
    const auto plan = plan_voice_spawns(seen, {}, 64);
    REQUIRE(plan.open.size() == 2);
    CHECK(plan.open[0].centre_hz == 14'200'000.0);
    CHECK(plan.open[1].centre_hz == 7'200'000.0);
}

TEST_CASE("a frequency a receiver already covers is left alone, and the next channel is not")
{
    const std::vector<rpc::Detection> nfm{voice(146'520'400)};
    CHECK(plan_voice_spawns(nfm, std::vector<double>{146'520'000.0}, 64).open.empty());
    CHECK(plan_voice_spawns(nfm, std::vector<double>{146'533'000.0}, 64).open.size() == 1);

    // On a sideband, one tuned to the carrier and one clicked onto the signal.
    const std::vector<rpc::Detection> usb{voice(14'201'500, "USB")};
    CHECK(plan_voice_spawns(usb, std::vector<double>{14'200'000.0}, 64).open.empty());
    CHECK(plan_voice_spawns(usb, std::vector<double>{14'201'600.0}, 64).open.empty());
    CHECK(plan_voice_spawns(usb, std::vector<double>{14'204'000.0}, 64).open.size() == 1);

    // Rejects the detector re-measuring the band and opening a second one: a
    // spawned receiver covers the same talker drawn a few hundred hertz over.
    const auto first = plan_voice_spawns(usb, {}, 64).open.front().centre_hz;
    rpc::Detection again = voice(14'201'900, "USB");
    again.bandwidth_hz = 1'900;
    CHECK(plan_voice_spawns(std::vector<rpc::Detection>{again}, std::vector<double>{first}, 64)
              .open.empty());
}

TEST_CASE("two detections of one talker get one receiver, on the stronger")
{
    const std::vector<rpc::Detection> seen{voice(146'520'000, "NFM", 10.0),
                                           voice(146'521'000, "NFM", 25.0)};
    const auto plan = plan_voice_spawns(seen, {}, 64);
    REQUIRE(plan.open.size() == 1);
    CHECK(plan.open.front().centre_hz == 146'521'000.0);
}

TEST_CASE("a full rack takes the strongest and reports the rest")
{
    const std::vector<rpc::Detection> seen{voice(118'100'000, "AM", 12.0),
                                           voice(118'300'000, "AM", 30.0),
                                           voice(118'500'000, "AM", 20.0)};
    const auto plan = plan_voice_spawns(seen, {}, 1);
    REQUIRE(plan.open.size() == 1);
    CHECK(plan.open.front().centre_hz == 118'300'000.0);
    REQUIRE(plan.no_room.size() == 2);
    CHECK(plan.no_room.front().centre_hz == 118'500'000.0);
    CHECK(plan.no_room.front().mode == "AM");
}
