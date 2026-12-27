#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/controls/part.h"

namespace revenant::gateway::fixtures {

namespace {

[[nodiscard]] rpc::Calibration example_calibration()
{
    rpc::Calibration c;
    c.open = true;
    c.key = "rtlsdr:00000001";
    c.settings = {1'250, true, true};
    c.persisted = true;
    c.device_center_hz = 100'000'125;
    c.measured = true;
    c.blocks_measured = 4'096;
    c.dc_dbfs = -48.317;
    c.gain_error_db = 0.124;
    c.phase_error_deg = -0.518;
    c.image_rejection_db = 41.96;
    c.iq_plausible = true;
    return c;
}

}  // namespace

void add_controls(Cases& cases)
{
    const rpc::Calibration calibration = example_calibration();
    Receiver receiver = example_receiver();
    receiver.params.nb_enabled = true;
    receiver.params.nb_threshold_db = 15.0;
    receiver.params.profile_enabled = true;

    cases.valid("setPace", R"({"pace":2})", pace_json(2.0));
    cases.valid("setPace", R"({"pace":0})", pace_json(0.0));
    cases.valid("setLoop", R"({"on":true})", loop_json(true));
    cases.valid("getCalibration", "", calibration_fields(calibration).str());
    cases.valid("setCalibration", R"({"correctionPpb":1250,"dcRemoval":true,"iqCorrection":true})",
                calibration_fields(calibration).str());
    cases.valid("setRadioNoise", R"({"comb":false})", radio_noise_json({true, false, true}));
    cases.valid("setDetection", R"({"minConfidence":0.9,"thresholdDb":9.5,"scope":"radio"})",
                detection_json({0.9, 0.0, 9.5, true,
                                {ui::SettingScope::ThisRadio, ui::SettingScope::ThisRadio,
                                 ui::SettingScope::EngineDefault},
                                {true, true, false}}));
    cases.valid("setDetection", R"({"minMargin":0.5,"scope":"all"})",
                detection_json({0.0, 0.5, 6.0, false,
                                {ui::SettingScope::EngineDefault, ui::SettingScope::EngineDefault,
                                 ui::SettingScope::AllRadios},
                                {false, false, true}}));
    cases.valid("setDetection", R"({"reset":["thresholdDb","minMargin"],"scope":"all"})",
                detection_json({0.0, 0.0, 6.0, false}));
    cases.valid("setNoise",
                R"({"vrx":3,"blanker":true,"blankerDb":15,"profile":true,"profileLearn":true})",
                receiver_fields(receiver).str());

    cases.invalid("a pace between 0 and 0.1", "setPace", R"({"pace":0.05})");
    cases.invalid("a negative pace", "setPace", R"({"pace":-1})");
    cases.invalid("a loop without on", "setLoop", "");
    cases.invalid("a correction past 1000 ppm", "setCalibration", R"({"correctionPpb":1000001})");
    cases.invalid("a switch as a number", "setRadioNoise", R"({"spur":1})");
    cases.invalid("a confidence of 1", "setDetection", R"({"minConfidence":1})");
    cases.invalid("a threshold above 120 dB", "setDetection", R"({"thresholdDb":121})");
    cases.invalid("a scope that does not exist", "setDetection",
                  R"({"minMargin":0.5,"scope":"engine"})");
    cases.invalid("a scope for nothing", "setDetection", R"({"scope":"all"})");
    cases.invalid("a reset of something else", "setDetection", R"({"reset":["scope"]})");
    cases.invalid("a value set and reset", "setDetection",
                  R"({"minMargin":0.5,"reset":["minMargin"]})");
    cases.invalid("noise without a receiver", "setNoise", R"({"blanker":true})");
    cases.invalid("a notch 5 Hz wide", "setNoise",
                  R"({"vrx":3,"notches":[{"offsetHz":1000,"widthHz":5,"depthDb":40,"on":true}]})");
    cases.invalid("a learn that is text", "setNoise", R"({"vrx":3,"profileLearn":"yes"})");

    cases.event("calibration", calibration_event(calibration));
}

}  // namespace revenant::gateway::fixtures
