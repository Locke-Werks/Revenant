#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/controls/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

// The part on its bench, with a radio that has a name and a desktop to read.
struct Desk {
    std::unique_ptr<Part> part = make_controls();
    test::FakeBench bench{*part};
    std::map<std::string, std::string> desktop;  // by "group/name"
    Part::Clock::time_point now{1h};

    Desk()
    {
        bench.readers.settings = [this](std::string_view group, std::string_view name) {
            const auto it = desktop.find(std::format("{}/{}", group, name));
            return it == desktop.end() ? std::nullopt : std::optional(it->second);
        };
        bench.engine.calibration_now.open = true;
        bench.engine.calibration_now.key = "rtlsdr:00000001";
    }

    void start() { part->started(bench); }
    void restart()
    {
        part->stopped();
        bench.engine.calls.clear();
        part->started(bench);
    }
    void other_radio(const std::string& key)
    {
        ++bench.source_now.epoch;
        bench.engine.calibration_now.key = key;
        bench.engine.calls.clear();
        part->source_changed(bench);
    }
    void play(const std::string& uri)
    {
        bench.source_now.uri = uri;
        bench.source_now.backend = "file";
        bench.source_now.live = false;
        ++bench.source_now.epoch;
        bench.engine.calibration_now.key.clear();
    }
    void tick(std::chrono::milliseconds later)
    {
        now += later;
        part->tick(bench, now);
    }
    // The JSON of a command that has to work.
    std::string ask(std::string_view op, std::string_view args = "{}")
    {
        const auto outcome = bench.send(op, args);
        INFO(op << " " << args << ": " << (outcome ? "" : outcome.error().message));
        REQUIRE(outcome.has_value());
        return outcome->json;
    }
    std::string_view refused(std::string_view op, std::string_view args)
    {
        const auto outcome = bench.send(op, args);
        REQUIRE_FALSE(outcome.has_value());
        CHECK_FALSE(outcome.error().message.empty());
        return outcome.error().code;
    }
    [[nodiscard]] bool called(std::string_view text) const { return bench.engine.called(text); }
    [[nodiscard]] bool called_any(std::string_view name) const
    {
        return std::ranges::any_of(bench.engine.calls,
                                   [&](const std::string& c) { return c.starts_with(name); });
    }
    [[nodiscard]] std::size_t told() const { return bench.told.size(); }
};

}  // namespace

TEST_CASE("The published controls examples are accepted or refused as they say", "[gateway][controls]")
{
    fixtures::Cases cases;
    fixtures::add_controls(cases);
    fixtures::check_cases(cases, controls_operations());
}

// ---- Pace and loop

TEST_CASE("Pace and loop are for a recording", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    CHECK(desk.refused("setPace", R"({"pace":2})") == code::kRefused);
    CHECK(desk.refused("setLoop", R"({"on":true})") == code::kRefused);
    CHECK_FALSE(desk.called_any("set_source_pace"));
    CHECK_FALSE(desk.called_any("set_source_loop"));

    desk.bench.source_now.open = false;
    CHECK(desk.refused("setPace", R"({"pace":2})") == code::kNoSource);
    CHECK(desk.refused("setLoop", R"({"on":true})") == code::kNoSource);

    desk.bench.source_now.open = true;
    desk.play("file:C:/Recordings/example.cs16");
    desk.part->source_changed(desk.bench);
    const int before = desk.bench.source_refreshes;
    CHECK(desk.ask("setPace", R"({"pace":2})") == R"({"pace":2})");
    CHECK(desk.ask("setLoop", R"({"on":true})") == R"({"on":true})");
    CHECK(desk.called("set_source_pace 2"));
    CHECK(desk.called("set_source_loop true"));
    CHECK(desk.bench.loop == true);
    CHECK(desk.bench.source_refreshes == before + 2);

    desk.bench.engine.failing["set_source_loop"] = "its length is not known";
    CHECK(desk.refused("setLoop", R"({"on":false})") == code::kRefused);
    CHECK(desk.bench.loop == true);
}

TEST_CASE("Another recording starts as its address says", "[gateway][controls]")
{
    Desk desk;
    desk.play("file:C:/Recordings/one.cs16");
    desk.start();
    CHECK(desk.bench.loop == false);
    desk.ask("setLoop", R"({"on":true})");

    desk.play("file:C:/Recordings/two.cs16?pace=1");
    desk.part->source_changed(desk.bench);
    CHECK(desk.bench.loop == false);

    desk.play("file:C:/Recordings/two.cs16?pace=1&loop=Yes");
    desk.part->source_changed(desk.bench);
    CHECK(desk.bench.loop == true);

    desk.play("file:C:/Recordings/loop=1.cs16?loop=0");
    desk.part->source_changed(desk.bench);
    CHECK(desk.bench.loop == false);
}

TEST_CASE("A restarted engine plays the same recording as before", "[gateway][controls]")
{
    Desk desk;
    desk.play("file:C:/Recordings/one.cs16?pace=1");
    desk.start();
    desk.ask("setPace", R"({"pace":4})");
    desk.ask("setLoop", R"({"on":true})");

    desk.bench.source_now.uri = "file:C:/Recordings/one.cs16?pace=1&rate=2400000";
    desk.restart();
    CHECK(desk.called("set_source_pace 4"));
    CHECK(desk.called("set_source_loop true"));
    CHECK(desk.bench.loop == true);

    // Not another one, and not for the next client.
    desk.bench.source_now.uri = "file:C:/Recordings/two.cs16";
    desk.restart();
    CHECK_FALSE(desk.called_any("set_source_"));
    CHECK(desk.bench.loop == false);

    desk.ask("setLoop", R"({"on":true})");
    desk.part->leaving(desk.bench);
    CHECK(desk.called("set_source_loop false"));
    CHECK(desk.bench.loop == false);
    desk.part->stopped();
    desk.part->reset();
    desk.bench.engine.calls.clear();
    desk.start();
    CHECK_FALSE(desk.called_any("set_source_"));
}

// ---- Calibration

TEST_CASE("The calibration is told when it changes and not when it wanders", "[gateway][controls]")
{
    Desk desk;
    rpc::Calibration& now = desk.bench.engine.calibration_now;
    now.measured = true;
    now.dc_dbfs = -48.0;
    now.image_rejection_db = std::numeric_limits<double>::infinity();
    desk.start();
    REQUIRE(desk.told() == 1);
    CHECK(desk.bench.states.at("calibration") == calibration_event(now));
    CHECK(as_args(desk.bench.states.at("calibration")).has_value());

    now.blocks_measured += 100;
    now.dc_dbfs = -48.6;
    now.gain_error_db = 0.02;
    desk.tick(3s);
    CHECK(desk.told() == 1);

    now.dc_dbfs = -49.2;
    desk.tick(500ms);  // not yet its turn
    CHECK(desk.told() == 1);
    desk.tick(2s);
    CHECK(desk.told() == 2);

    now = {};
    desk.bench.source_now.open = false;
    desk.part->source_changed(desk.bench);
    CHECK(desk.told() == 3);
    CHECK(as_args(desk.bench.states.at("calibration"))->get_bool("open") == false);
}

TEST_CASE("A calibration that could not be read is read again", "[gateway][controls]")
{
    Desk desk;
    desk.bench.source_now.open = false;
    desk.bench.engine.calibration_now = {};
    desk.bench.engine.failing["calibration"] = "busy";
    desk.start();
    CHECK(desk.told() == 0);
    CHECK(desk.refused("getCalibration", "{}") == code::kRefused);
    desk.bench.engine.failing.clear();
    desk.tick(3s);
    CHECK(desk.told() == 1);
}

TEST_CASE("A calibration changes only what is named", "[gateway][controls]")
{
    Desk desk;
    rpc::Calibration& now = desk.bench.engine.calibration_now;
    now.settings = {500, true, false};
    desk.start();
    const std::uint32_t vrx = desk.bench.add(100'100'000, rpc::Demod::Nfm);
    const int before = desk.bench.source_refreshes;

    CHECK(desk.ask("getCalibration") == calibration_fields(now).str());
    CHECK(desk.ask("setCalibration") == calibration_fields(now).str());
    CHECK_FALSE(desk.called("set_calibration"));

    desk.ask("setCalibration", R"({"iqCorrection":true})");
    REQUIRE(desk.bench.engine.calibration_asked.has_value());
    CHECK(*desk.bench.engine.calibration_asked == rpc::CalibrationSettings{500, true, true});
    CHECK(desk.bench.source_refreshes == before);

    // The receivers' frequencies are read again with the new correction.
    desk.bench.engine.receivers.begin()->second.params.cw_pitch = 123;
    desk.ask("setCalibration", R"({"correctionPpb":-1200})");
    CHECK(*desk.bench.engine.calibration_asked == rpc::CalibrationSettings{-1200, true, false});
    CHECK(desk.bench.source_refreshes == before + 1);
    CHECK(desk.bench.held.at(vrx).params.cw_pitch == 123);

    desk.bench.engine.failing["set_calibration"] = "the file is read-only";
    CHECK(desk.refused("setCalibration", R"({"dcRemoval":false})") == code::kRefused);
    desk.bench.source_now.open = false;
    CHECK(desk.refused("setCalibration", R"({"dcRemoval":false})") == code::kNoSource);
}

// ---- Noise on the whole radio

TEST_CASE("The radio's noise switches start as the desktop's", "[gateway][controls]")
{
    Desk desk;
    SECTION("with nothing set, nothing is sent")
    {
        desk.start();
        CHECK_FALSE(desk.called_any("set_impulse_excision"));
        CHECK_FALSE(desk.called_any("set_comb_cancel"));
        CHECK_FALSE(desk.called_any("set_spur_cancel"));
        CHECK(desk.bench.spur == true);
        desk.bench.engine.stats.impulse_excision = true;
        desk.bench.engine.stats.comb_cancel = false;
        CHECK(desk.ask("setRadioNoise") == R"({"impulse":true,"comb":false,"spur":true})");
        CHECK(desk.bench.stored.empty());
    }
    SECTION("without a reader either")
    {
        desk.bench.readers.settings = nullptr;
        desk.start();
        CHECK(desk.bench.spur == true);
        CHECK(desk.ask("setDetection") ==
              R"({"minConfidence":0,"minMargin":0,"thresholdDb":6,"scope":"all",)"
              R"("scopes":{"thresholdDb":"default","minConfidence":"default","minMargin":"default"},)"
              R"("own":[]})");
    }
    SECTION("with some set, those are")
    {
        desk.desktop["radio/spurCancel"] = "false";
        desk.desktop["radio/combCancel"] = "true";
        desk.start();
        CHECK_FALSE(desk.called_any("set_impulse_excision"));
        CHECK(desk.called("set_comb_cancel true"));
        CHECK(desk.called("set_spur_cancel false"));
        CHECK(desk.bench.spur == false);
    }
}

TEST_CASE("The client's own noise switches are kept and sent again", "[gateway][controls]")
{
    Desk desk;
    desk.desktop["radio/spurCancel"] = "true";
    desk.start();
    CHECK(desk.ask("setRadioNoise", R"({"spur":false,"impulse":false,"comb":true})") ==
          R"({"impulse":false,"comb":true,"spur":false})");
    CHECK(desk.bench.spur == false);

    desk.restart();
    CHECK(desk.called("set_impulse_excision false"));
    CHECK(desk.called("set_spur_cancel false"));
    desk.other_radio("rtlsdr:00000002");
    CHECK(desk.called("set_spur_cancel false"));

    // A centre is not another source.
    desk.bench.engine.calls.clear();
    desk.bench.source_now.center_hz += 1'000'000;
    desk.part->source_changed(desk.bench);
    CHECK_FALSE(desk.called_any("set_"));

    // The next one gets the desktop's, or the engine's own.
    desk.part->leaving(desk.bench);
    CHECK(desk.called("set_impulse_excision true"));
    CHECK(desk.called("set_spur_cancel true"));
    CHECK(desk.bench.spur == true);

    // And this one its own again, from what was kept.
    desk.part->stopped();
    desk.part->reset();
    desk.bench.engine.calls.clear();
    desk.start();
    CHECK(desk.called("set_impulse_excision false"));

    // Another has nothing kept.
    desk.part->stopped();
    desk.part->reset();
    desk.bench.stored.clear();
    desk.bench.engine.calls.clear();
    desk.start();
    CHECK_FALSE(desk.called_any("set_impulse_excision"));
}

TEST_CASE("A noise switch the engine refuses is not kept", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    desk.bench.engine.failing["set_spur_cancel"] = "no such call";
    CHECK(desk.refused("setRadioNoise", R"({"impulse":false,"spur":false})") == code::kRefused);
    CHECK(desk.bench.spur == true);
    CHECK(desk.bench.stored.at("controls:radioNoise") == R"({"impulse":false})");
}

// ---- Detection

TEST_CASE("Thresholds start as the desktop's for this radio", "[gateway][controls]")
{
    Desk desk;
    desk.desktop["detections/thresholdDb"] = "8";
    desk.desktop["detections/confidenceBar"] = "0.5";
    desk.desktop["detections/marginBar"] = "nonsense";
    desk.desktop["detections/radios/rtlsdr:00000001/thresholdDb"] = "14.5";
    desk.desktop["detections/radios/rtlsdr:00000001/confidenceBar"] = "nan";
    desk.start();
    CHECK(desk.called("set_detection_threshold 14.5"));
    CHECK(desk.bench.shown_confidence == 0.5);
    CHECK(desk.bench.shown_margin == 0.0);
    CHECK(desk.ask("setDetection") ==
          R"({"minConfidence":0.5,"minMargin":0,"thresholdDb":14.5,"scope":"radio",)"
          R"("scopes":{"thresholdDb":"radio","minConfidence":"all","minMargin":"default"},)"
          R"("own":[]})");

    desk.other_radio("rtlsdr:00000002");
    CHECK(desk.called("set_detection_threshold 8"));
}

TEST_CASE("Thresholds are kept for a radio or for all", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    CHECK_FALSE(desk.called_any("set_detection_threshold"));

    CHECK(desk.ask("setDetection", R"({"thresholdDb":12,"minMargin":0.25})") ==
          R"({"minConfidence":0,"minMargin":0.25,"thresholdDb":12,"scope":"radio",)"
          R"("scopes":{"thresholdDb":"radio","minConfidence":"default","minMargin":"radio"},)"
          R"("own":["thresholdDb","minMargin"]})");
    CHECK(desk.bench.shown_margin == 0.25);

    // The other radio has none, and must not go on with the first one's.
    desk.other_radio("rtlsdr:00000002");
    CHECK(desk.called("set_detection_threshold 6"));
    CHECK(desk.bench.shown_margin == 0.0);

    CHECK(desk.ask("setDetection", R"({"minConfidence":0.75,"scope":"all"})") ==
          R"({"minConfidence":0.75,"minMargin":0,"thresholdDb":6,"scope":"all",)"
          R"("scopes":{"thresholdDb":"default","minConfidence":"all","minMargin":"default"},)"
          R"("own":["minConfidence"]})");
    desk.other_radio("rtlsdr:00000001");
    CHECK(desk.called("set_detection_threshold 12"));
    CHECK(desk.bench.shown_confidence == 0.75);
    CHECK(desk.bench.shown_margin == 0.25);

    // For all takes the place of this radio's own.
    desk.ask("setDetection", R"({"minMargin":0.5,"scope":"all"})");
    CHECK(desk.bench.shown_margin == 0.5);

    // Through a restart, and a turn of somebody else.
    desk.restart();
    CHECK(desk.called("set_detection_threshold 12"));
    desk.part->leaving(desk.bench);
    CHECK(desk.called("set_detection_threshold 6"));
    desk.part->stopped();
    desk.part->reset();
    desk.bench.engine.calls.clear();
    desk.start();
    CHECK(desk.called("set_detection_threshold 12"));
    CHECK(desk.bench.shown_margin == 0.5);
}

TEST_CASE("A source without a name keeps its thresholds for all", "[gateway][controls]")
{
    Desk desk;
    desk.play("file:C:/Recordings/one.cs16");
    desk.start();
    CHECK(desk.ask("setDetection", R"({"thresholdDb":-10,"scope":"radio"})") ==
          R"({"minConfidence":0,"minMargin":0,"thresholdDb":-10,"scope":"all",)"
          R"("scopes":{"thresholdDb":"all","minConfidence":"default","minMargin":"default"},)"
          R"("own":["thresholdDb"]})");
}

TEST_CASE("A threshold put back is the next one's that there is", "[gateway][controls]")
{
    Desk desk;
    desk.desktop["detections/marginBar"] = "0.125";
    desk.start();
    desk.ask("setDetection", R"({"thresholdDb":10,"minMargin":0.5,"scope":"all"})");
    desk.ask("setDetection", R"({"thresholdDb":12,"minMargin":0.25})");

    // This radio's own goes, and the client's for all radios is under it.
    desk.bench.engine.calls.clear();
    CHECK(desk.ask("setDetection", R"({"reset":["thresholdDb"]})")
              .starts_with(R"({"minConfidence":0,"minMargin":0.25,"thresholdDb":10,)"));
    CHECK(desk.called("set_detection_threshold 10"));

    // For all radios takes both of the client's, and leaves the desktop's.
    CHECK(desk.ask("setDetection", R"({"reset":["thresholdDb","minMargin"],"scope":"all"})") ==
          R"({"minConfidence":0,"minMargin":0.125,"thresholdDb":6,"scope":"all",)"
          R"("scopes":{"thresholdDb":"default","minConfidence":"default","minMargin":"all"},)"
          R"("own":[]})");
    CHECK(desk.called("set_detection_threshold 6"));
    CHECK(desk.bench.shown_margin == 0.125);

    // One set and another put back, and it stays so.
    desk.ask("setDetection", R"({"minMargin":0.5,"minConfidence":0.5})");
    desk.ask("setDetection", R"({"minMargin":0.75,"reset":["minConfidence"]})");
    desk.restart();
    CHECK(desk.bench.shown_margin == 0.75);
    CHECK(desk.bench.shown_confidence == 0.0);
}

TEST_CASE("A threshold the engine refuses changes nothing", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    desk.bench.engine.failing["set_detection_threshold"] = "no spectrum";
    CHECK(desk.refused("setDetection", R"({"thresholdDb":9,"minMargin":0.5})") == code::kRefused);
    CHECK(desk.bench.shown_margin == 0.0);
    CHECK(desk.bench.stored.empty());
}

TEST_CASE("The engine says which threshold it uses when nobody chose one", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    desk.bench.engine.detection_list.detection_threshold_db = 7.5;
    desk.bench.engine.detection_list.decisions = 3;
    CHECK(as_args(desk.ask("setDetection"))->get_double("thresholdDb") == 7.5);
}

TEST_CASE("Thresholds of a bounded number of radios are kept", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    desk.ask("setDetection", R"({"minConfidence":0.125,"scope":"all"})");
    for (int i = 0; i < 100; ++i) {
        desk.other_radio(std::format("rtlsdr:{}{}", i, std::string(1000, 'x')));
        desk.ask("setDetection", R"({"minMargin":0.5})");
    }
    const auto kept = as_args(desk.bench.stored.at("controls:detection"));
    REQUIRE(kept.has_value());
    CHECK(objects_arg(*kept, "items")->size() == 33);
    CHECK(desk.bench.stored.at("controls:detection").size() < 8192);
    CHECK(desk.bench.shown_confidence == 0.125);
}

TEST_CASE("What was kept and makes no sense is left out", "[gateway][controls]")
{
    Desk desk;
    desk.bench.stored["controls:radioNoise"] = "[";
    desk.bench.stored["controls:detection"] =
        R"({"items":[{"radio":"","thresholdDb":900,"minMargin":"x","minConfidence":0.5},{"radio":7}]})";
    desk.start();
    CHECK_FALSE(desk.called_any("set_"));
    CHECK(desk.bench.shown_confidence == 0.5);
}

// ---- Noise of one receiver

TEST_CASE("A receiver's noise changes where it is named", "[gateway][controls]")
{
    Desk desk;
    desk.start();
    const std::uint32_t vrx = desk.bench.add(100'100'000, rpc::Demod::Usb);
    const auto params = [&]() -> const rpc::VrxParams& { return desk.bench.held.at(vrx).params; };

    const auto outcome = desk.bench.send(
        "setNoise",
        std::format(R"({{"vrx":{},"blanker":true,"notches":[{{"offsetHz":1000,"widthHz":50,)"
                    R"("depthDb":30,"on":true}}],"profile":true,"profileLearn":true}})",
                    vrx));
    REQUIRE(outcome.has_value());
    REQUIRE(outcome->receiver.has_value());
    CHECK(outcome->receiver->vrx == vrx);
    CHECK(params().nb_enabled);
    CHECK(params().notch_hz == 1000);
    CHECK(params().profile_learn_count == 1);
    CHECK(params().profile_reset_count == 0);

    // Each press counts, and one that is false is none.
    desk.ask("setNoise",
             std::format(R"({{"vrx":{},"profileLearn":true,"profileReset":true}})", vrx));
    desk.ask("setNoise", std::format(R"({{"vrx":{},"profileLearn":false}})", vrx));
    CHECK(params().profile_learn_count == 2);
    CHECK(params().profile_reset_count == 1);
    CHECK(params().nb_enabled);

    desk.bench.engine.failing["set_vrx_params"] = "not on this mode";
    CHECK(desk.refused("setNoise", std::format(R"({{"vrx":{},"autoNotch":true}})", vrx)) ==
          code::kRefused);
    CHECK_FALSE(params().auto_notch_enabled);

    // What the engine says of it is worded for a person.
    desk.bench.engine.failing["set_vrx_params"] =
        "set_vrx_params: remote exception: Engine::set_vrx_params: place: a notch at +0 Hz from "
        "the carrier lands on no audio frequency in nfm: 0 to 0 Hz";
    const auto notch = desk.bench.send(
        "setNoise",
        std::format(R"({{"vrx":{},"notches":[{{"offsetHz":0,"widthHz":50,"depthDb":30,"on":true}}]}})",
                    vrx));
    REQUIRE_FALSE(notch.has_value());
    CHECK(notch.error().message ==
          "A notch cannot be set at 0 Hz from the carrier: nothing there can be heard in NFM.");
    desk.bench.engine.failing.clear();

    desk.bench.remove(vrx);
    CHECK(desk.refused("setNoise", std::format(R"({{"vrx":{},"blanker":true}})", vrx)) ==
          code::kGone);
}
