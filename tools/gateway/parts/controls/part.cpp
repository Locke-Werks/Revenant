#include "tools/gateway/parts/controls/part.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/source/frequency_correction.h"
#include "models/detector_scope.h"
#include "models/detector_settings.h"
#include "tools/gateway/commands.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;
using ui::DetectorField;
using ui::SettingScope;

// The measured values move all the time, and nobody watches them closer.
constexpr auto kPollEvery = 2s;

// Slower than this a file seems to stand still, and faster than any disk reads
// is what 0 is for.
constexpr double kLeastPace = 0.1;
constexpr double kMostPace = 100.0;

// The largest value below 1, which the engine refuses: no track ever has it.
constexpr double kMostBar = 1.0 - std::numeric_limits<double>::epsilon() / 2.0;

// What is kept of one client's thresholds, the last used radios first.
constexpr std::size_t kMostRadios = 32;
constexpr std::size_t kMostRadioId = 128;

constexpr std::string_view kKeptNoise = "controls:radioNoise";
constexpr std::string_view kKeptDetection = "controls:detection";

constexpr double kPpb = static_cast<double>(source::kMaxCorrectionPpb);

constexpr Argument kSetPace[] = {{"pace", Kind::Number, true, 0, kMostPace}};
constexpr Argument kSetLoop[] = {kOn};
constexpr Argument kSetCalibration[] = {{"correctionPpb", Kind::Whole, kOptional, -kPpb, kPpb},
                                        {"dcRemoval", Kind::Flag, kOptional},
                                        {"iqCorrection", Kind::Flag, kOptional}};
constexpr Argument kSetRadioNoise[] = {{"impulse", Kind::Flag, kOptional},
                                       {"comb", Kind::Flag, kOptional},
                                       {"spur", Kind::Flag, kOptional}};
constexpr Argument kSetDetection[] = {
    {"minConfidence", Kind::Number, kOptional, 0, kMostBar},
    {"minMargin", Kind::Number, kOptional, 0, kMostBar},
    {"thresholdDb", Kind::Number, kOptional, ui::kDetectionThresholdFloorDb,
     ui::kDetectionThresholdCeilingDb},
    {"scope", Kind::Text, kOptional, 0, 16},
    {"reset", Kind::List, kOptional, 0, 3}};
constexpr Argument kSetNoise[] = {kVrx};

[[nodiscard]] std::optional<Refusal> check_pace(const Command& command)
{
    const double pace = *command.get_double("pace");
    if (pace != 0.0 && pace < kLeastPace) {
        return bad("pace must be 0, or from 0.1 to 100.");
    }
    return std::nullopt;
}

// The argument each field of the detector goes by, in the order of
// ui::kDetectorFields.
constexpr std::array<std::string_view, 3> kDetectionArguments{"thresholdDb", "minConfidence",
                                                              "minMargin"};

[[nodiscard]] std::optional<Refusal> check_detection(const Command& command)
{
    const auto reset = given(command, "reset") ? texts_arg(command, "reset")
                                               : std::optional(std::vector<std::string>());
    if (!reset) {
        return bad("reset must be a list of names.");
    }
    for (const std::string& name : *reset) {
        if (std::ranges::find(kDetectionArguments, name) == kDetectionArguments.end()) {
            return bad("reset takes minConfidence, minMargin and thresholdDb.");
        }
        if (given(command, name)) {
            return bad("A value cannot be set and reset at once.");
        }
    }
    if (!given(command, "scope")) {
        return std::nullopt;
    }
    const std::string scope = *command.get_string("scope");
    if (scope != "radio" && scope != "all") {
        return bad("scope must be radio or all.");
    }
    if (reset->empty() &&
        std::ranges::none_of(kDetectionArguments,
                             [&](std::string_view name) { return given(command, name); })) {
        return bad("scope says where a value is kept, and there is none.");
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_noise(const Command& command)
{
    rpc::VrxParams scratch;
    return apply_noise(command, scratch);
}

constexpr Operation kOperations[] = {
    {"setPace", kSetPace, false, check_pace},
    {"setLoop", kSetLoop},
    {"getCalibration", {}},
    {"setCalibration", kSetCalibration},
    {"setRadioNoise", kSetRadioNoise},
    {"setDetection", kSetDetection, false, check_detection},
    {"setNoise", kSetNoise, false, check_noise},
};

// ---- Calibration

// A number JSON has: a perfect rejection is an infinite one.
[[nodiscard]] double tame(double value)
{
    return std::isnan(value) ? 0.0 : std::clamp(value, -300.0, 300.0);
}

// Whether `now` says something that `told` did not. The count of blocks goes up
// with every one of them and says nothing by itself, and a measured value has to
// move further than it wanders.
[[nodiscard]] bool is_news(const rpc::Calibration& now, const rpc::Calibration& told)
{
    const auto moved = [](double a, double b, double step) {
        return std::abs(tame(a) - tame(b)) >= step;
    };
    return now.open != told.open || now.key != told.key || now.settings != told.settings ||
           now.correction_applied != told.correction_applied ||
           now.persisted != told.persisted || now.note != told.note ||
           now.device_center_hz != told.device_center_hz || now.measured != told.measured ||
           now.iq_plausible != told.iq_plausible || moved(now.dc_dbfs, told.dc_dbfs, 1.0) ||
           moved(now.gain_error_db, told.gain_error_db, 0.05) ||
           moved(now.phase_error_deg, told.phase_error_deg, 0.25) ||
           moved(now.image_rejection_db, told.image_rejection_db, 1.0);
}

// ---- Noise on the whole radio

struct Switch {
    std::string_view name;
    std::optional<bool> webgate::DesktopSettings::*desktop;
    Status (rpc::Client::*set)(bool);
};
constexpr std::array<Switch, 3> kSwitches{{
    {"impulse", &webgate::DesktopSettings::impulse_excision, &rpc::Client::set_impulse_excision},
    {"comb", &webgate::DesktopSettings::comb_cancel, &rpc::Client::set_comb_cancel},
    {"spur", &webgate::DesktopSettings::spur_cancel, &rpc::Client::set_spur_cancel},
}};
constexpr std::size_t kSpur = 2;
// The engine's own setting for each of them.
constexpr bool kSwitchDefault = true;

// ---- Detection

using FieldValues = std::array<std::optional<double>, ui::kDetectorFields.size()>;

// One client's thresholds for a radio, or for all of them with an empty id.
struct KeptDetection {
    std::string radio;
    FieldValues values;
};

[[nodiscard]] constexpr std::size_t slot(DetectorField field)
{
    return static_cast<std::size_t>(field);
}
static_assert(slot(ui::kDetectorFields[0]) == 0 && slot(ui::kDetectorFields[1]) == 1 &&
              slot(ui::kDetectorFields[2]) == 2);

// A stored value as the desktop takes one up. One that cannot be used is none,
// so that it does not hide the value for all radios.
[[nodiscard]] std::optional<double> restored(DetectorField field, std::optional<double> stored)
{
    if (field == DetectorField::Threshold) {
        return ui::restore_detection_threshold(stored);
    }
    if (!stored || !std::isfinite(*stored)) {
        return std::nullopt;
    }
    return ui::restore_detection_bar(stored, kMostBar);
}

[[nodiscard]] std::optional<double> desktop_value(const webgate::DesktopValueReader& read,
                                                  DetectorField field, std::string_view radio)
{
    if (!read) {
        return std::nullopt;
    }
    const std::string key = ui::detector_key(field, radio);
    const std::size_t leaf = key.rfind('/');
    const auto text = read(std::string_view(key).substr(0, leaf),
                           std::string_view(key).substr(leaf + 1));
    if (!text) {
        return std::nullopt;
    }
    double value = 0.0;
    const char* const end = text->data() + text->size();
    const auto [at, error] = std::from_chars(text->data(), end, value);
    return error == std::errc() && at == end ? restored(field, value) : std::nullopt;
}

// ---- Files

[[nodiscard]] std::string_view path_of(std::string_view uri)
{
    return uri.substr(0, uri.find('?'));
}

[[nodiscard]] std::optional<Refusal> not_a_file(const SourceState& radio)
{
    if (!radio.open) {
        return Refusal{code::kNoSource, "Nothing is open."};
    }
    if (radio.live) {
        return Refusal{code::kRefused, "A radio plays at its own speed. This is for a recording."};
    }
    return std::nullopt;
}

// ---- The part

class Controls final : public Part {
public:
    std::string_view name() const override { return "controls"; }
    std::span<const Operation> operations() const override { return controls_operations(); }

    Answer<Outcome> run(const Command& command, Bench& bench) override
    {
        if (command.op == "setPace") {
            return set_pace(command, bench);
        }
        if (command.op == "setLoop") {
            return set_loop(command, bench);
        }
        if (command.op == "getCalibration") {
            return get_calibration(bench);
        }
        if (command.op == "setCalibration") {
            return set_calibration(command, bench);
        }
        if (command.op == "setRadioNoise") {
            return set_radio_noise(command, bench);
        }
        if (command.op == "setDetection") {
            return set_detection(command, bench);
        }
        if (command.op == "setNoise") {
            return set_noise(command, bench);
        }
        return refuse(code::kUnknownOp, "This gateway does not know that command.");
    }

    void started(Bench& bench) override
    {
        load(bench);
        epoch_ = bench.radio().epoch;
        apply_switches(bench);
        resume_file(bench);
        meet_radio(bench);
    }

    // The next holder starts from what the desktop has, and so does an engine
    // nobody holds. The pace stays: the engine reports it to whoever comes.
    void leaving(Bench& bench) override
    {
        rpc::Client& client = *bench.client();
        const auto desktop = webgate::read_desktop_settings(bench.desktop().settings);
        for (std::size_t i = 0; i < kSwitches.size(); ++i) {
            if (switches_[i]) {
                const bool back = (desktop.*kSwitches[i].desktop).value_or(kSwitchDefault);
                if ((client.*kSwitches[i].set)(back) && i == kSpur) {
                    bench.remember(back, std::nullopt);
                }
            }
        }
        if (mine(DetectorField::Threshold).value) {
            static_cast<void>(client.set_detection_threshold(
                desktops(bench, DetectorField::Threshold)
                    .value.value_or(ui::kEngineDefaultThresholdDb)));
        }
        if (file_ && file_->loop && is_open_file(bench)) {
            const bool back = asks_for_loop(bench.radio().uri);
            if (client.set_source_loop(back)) {
                bench.remember(std::nullopt, back);
            }
        }
    }

    void stopped() override
    {
        told_.reset();
        threshold_sent_ = false;
        again_ = false;
        next_ = {};
    }

    void reset() override
    {
        loaded_ = false;
        switches_ = {};
        kept_.clear();
        file_.reset();
        radio_id_.clear();
        epoch_ = 0;
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (now < next_) {
            return;
        }
        next_ = now + kPollEvery;
        if (std::exchange(again_, false)) {
            apply_switches(bench);
            apply_detection(bench);
        }
        if ((bench.radio().open || unread_) && read_calibration(bench)) {
            apply_detection(bench);
        }
    }

    void source_changed(Bench& bench) override
    {
        const SourceState& radio = bench.radio();
        if (radio.open && radio.epoch != epoch_) {
            epoch_ = radio.epoch;
            file_.reset();
            bench.remember(std::nullopt, asks_for_loop(radio.uri));
            bench.refresh_source();
            apply_switches(bench);
            meet_radio(bench);
            return;
        }
        if (read_calibration(bench)) {
            apply_detection(bench);
        }
    }

private:
    // What the client chose for the recording that is open.
    struct File {
        std::string path;
        std::optional<double> pace;
        std::optional<bool> loop;
    };

    // ---- Pace and loop

    [[nodiscard]] static bool is_open_file(const Bench& bench)
    {
        return !not_a_file(bench.radio());
    }

    [[nodiscard]] File& file_now(const Bench& bench)
    {
        const std::string_view path = path_of(bench.radio().uri);
        if (!file_ || file_->path != path) {
            file_ = File{std::string(path), {}, {}};
        }
        return *file_;
    }

    [[nodiscard]] Answer<Outcome> set_pace(const Command& command, Bench& bench)
    {
        if (auto refusal = not_a_file(bench.radio())) {
            return std::unexpected(std::move(*refusal));
        }
        const auto pace = bench.client()->set_source_pace(*command.get_double("pace"));
        if (!pace) {
            return std::unexpected(engine_refusal(pace.error()));
        }
        file_now(bench).pace = *pace;
        bench.refresh_source();
        return Outcome{.json = pace_json(*pace)};
    }

    [[nodiscard]] Answer<Outcome> set_loop(const Command& command, Bench& bench)
    {
        if (auto refusal = not_a_file(bench.radio())) {
            return std::unexpected(std::move(*refusal));
        }
        const bool on = *command.get_bool("on");
        if (const auto set = bench.client()->set_source_loop(on); !set) {
            return std::unexpected(engine_refusal(set.error()));
        }
        file_now(bench).loop = on;
        bench.remember(std::nullopt, on);
        bench.refresh_source();
        return Outcome{.json = loop_json(on)};
    }

    // An engine that started again has the file open as its address says, and
    // not as the client had set it since.
    void resume_file(Bench& bench)
    {
        const SourceState& radio = bench.radio();
        const bool same = is_open_file(bench) && file_ && file_->path == path_of(radio.uri);
        if (!same) {
            file_.reset();
        }
        bool loop = radio.open && asks_for_loop(radio.uri);
        if (same && file_->pace) {
            static_cast<void>(bench.client()->set_source_pace(*file_->pace));
        }
        if (same && file_->loop && bench.client()->set_source_loop(*file_->loop)) {
            loop = *file_->loop;
        }
        bench.remember(std::nullopt, loop);
        if (radio.open) {
            bench.refresh_source();
        }
    }

    // ---- Calibration

    // The radio's name comes with its calibration, so this is also where a radio
    // is recognised. True when it is another than before.
    [[nodiscard]] bool read_calibration(Bench& bench)
    {
        const auto calibration = bench.client()->calibration();
        unread_ = !calibration;
        return calibration && note_calibration(bench, *calibration);
    }

    [[nodiscard]] bool note_calibration(Bench& bench, const rpc::Calibration& calibration)
    {
        if (!told_ || is_news(calibration, *told_)) {
            told_ = calibration;
            bench.tell("calibration", calibration_event(calibration));
        }
        // A closed radio has no name, which is not a radio without one.
        if (!calibration.open) {
            return false;
        }
        std::string id = ui::radio_settings_id(calibration.key).substr(0, kMostRadioId);
        if (id == radio_id_) {
            return false;
        }
        radio_id_ = std::move(id);
        return true;
    }

    [[nodiscard]] Answer<Outcome> get_calibration(Bench& bench)
    {
        const auto calibration = bench.client()->calibration();
        if (!calibration) {
            return std::unexpected(engine_refusal(calibration.error()));
        }
        if (note_calibration(bench, *calibration)) {
            apply_detection(bench);
        }
        return Outcome{.json = calibration_fields(*calibration).str()};
    }

    [[nodiscard]] Answer<Outcome> set_calibration(const Command& command, Bench& bench)
    {
        if (!bench.radio().open) {
            return refuse(code::kNoSource, "No radio is open.");
        }
        const auto before = bench.client()->calibration();
        if (!before) {
            return std::unexpected(engine_refusal(before.error()));
        }
        rpc::CalibrationSettings settings = before->settings;
        settings.correction_ppb =
            command.get_i64("correctionPpb").value_or(settings.correction_ppb);
        settings.dc_removal = command.get_bool("dcRemoval").value_or(settings.dc_removal);
        settings.iq_correction =
            command.get_bool("iqCorrection").value_or(settings.iq_correction);
        if (settings == before->settings) {
            return Outcome{.json = calibration_fields(*before).str()};
        }
        const auto after = bench.client()->set_calibration(settings);
        if (!after) {
            return std::unexpected(engine_refusal(after.error()));
        }
        if (note_calibration(bench, *after)) {
            apply_detection(bench);
        }
        if (settings.correction_ppb != before->settings.correction_ppb) {
            // Every frequency has another name now, the receivers' too.
            bench.refresh_source();
            for (const Bench::Placed& placed : bench.all()) {
                bench.refresh(placed.receiver->vrx);
            }
        }
        return Outcome{.json = calibration_fields(*after).str()};
    }

    // ---- Noise

    [[nodiscard]] Answer<Outcome> set_noise(const Command& command, Bench& bench)
    {
        auto changed =
            bench.change(static_cast<std::uint32_t>(*command.get_i64("vrx")),
                         [&](rpc::VrxParams& params) {
                             // Refused already where it could be.
                             static_cast<void>(apply_noise(command, params));
                         });
        if (!changed) {
            return std::unexpected(changed.error());
        }
        return Outcome{.receiver = std::move(*changed)};
    }

    [[nodiscard]] Answer<Outcome> set_radio_noise(const Command& command, Bench& bench)
    {
        std::optional<Refusal> refusal;
        bool any = false;
        for (std::size_t i = 0; i < kSwitches.size() && !refusal; ++i) {
            const auto on = command.get_bool(kSwitches[i].name);
            if (!on) {
                continue;
            }
            if (const auto set = (bench.client()->*kSwitches[i].set)(*on); !set) {
                refusal = engine_refusal(set.error());
                continue;
            }
            any = true;
            switches_[i] = *on;
            if (i == kSpur) {
                bench.remember(*on, std::nullopt);
            }
        }
        // Those before the refused one are in force, so they are kept.
        if (any) {
            JsonObject json;
            for (std::size_t i = 0; i < kSwitches.size(); ++i) {
                if (switches_[i]) {
                    json.add_bool(kSwitches[i].name, *switches_[i]);
                }
            }
            if (const auto done = bench.keep(kKeptNoise, json.str()); !done && !refusal) {
                refusal = Refusal{code::kRefused, done.error().message};
            }
        }
        if (refusal) {
            return std::unexpected(std::move(*refusal));
        }

        const auto wanted = wanted_switches(bench);
        RadioNoise now;
        now.spur = wanted[kSpur].value_or(kSwitchDefault);
        if (wanted[0] && wanted[1]) {
            now.impulse = *wanted[0];
            now.comb = *wanted[1];
        } else {
            const auto stats = bench.client()->source_stats();
            now.impulse = wanted[0].value_or(stats ? stats->impulse_excision : kSwitchDefault);
            now.comb = wanted[1].value_or(stats ? stats->comb_cancel : kSwitchDefault);
        }
        return Outcome{.json = radio_noise_json(now)};
    }

    // The client's own, else the desktop's, else none, and then nothing is sent.
    [[nodiscard]] std::array<std::optional<bool>, 3> wanted_switches(const Bench& bench) const
    {
        const auto desktop = webgate::read_desktop_settings(bench.desktop().settings);
        std::array<std::optional<bool>, 3> out;
        for (std::size_t i = 0; i < kSwitches.size(); ++i) {
            out[i] = switches_[i] ? switches_[i] : desktop.*kSwitches[i].desktop;
        }
        return out;
    }

    // An engine that refuses is older than the switch and has nothing to turn
    // off, which is no fault. One that was slow is asked again.
    void apply_switches(Bench& bench)
    {
        const auto wanted = wanted_switches(bench);
        for (std::size_t i = 0; i < kSwitches.size(); ++i) {
            if (wanted[i]) {
                const auto set = (bench.client()->*kSwitches[i].set)(*wanted[i]);
                again_ = again_ || (!set && rpc::timed_out(set.error()));
            }
        }
        bench.remember(wanted[kSpur].value_or(kSwitchDefault), std::nullopt);
    }

    // ---- Detection

    [[nodiscard]] std::optional<double> kept_value(DetectorField field,
                                                   std::string_view radio) const
    {
        const auto it = std::ranges::find(kept_, radio, &KeptDetection::radio);
        return it == kept_.end() ? std::nullopt : it->values[slot(field)];
    }

    [[nodiscard]] ui::ResolvedSetting mine(DetectorField field) const
    {
        return ui::resolve_detector_setting(
            radio_id_.empty() ? std::nullopt : kept_value(field, radio_id_),
            kept_value(field, {}));
    }

    [[nodiscard]] ui::ResolvedSetting desktops(const Bench& bench, DetectorField field) const
    {
        const auto& read = bench.desktop().settings;
        return ui::resolve_detector_setting(
            radio_id_.empty() ? std::nullopt : desktop_value(read, field, radio_id_),
            desktop_value(read, field, {}));
    }

    [[nodiscard]] ui::ResolvedSetting in_force(const Bench& bench, DetectorField field) const
    {
        const auto own = mine(field);
        return own.value ? own : desktops(bench, field);
    }

    void show(Bench& bench) const
    {
        bench.show_detections(in_force(bench, DetectorField::ConfidenceBar).value.value_or(0.0),
                              in_force(bench, DetectorField::MarginBar).value.value_or(0.0));
    }

    void apply_detection(Bench& bench)
    {
        show(bench);
        if (!bench.radio().open) {
            return;
        }
        const auto threshold = in_force(bench, DetectorField::Threshold);
        const auto send = ui::threshold_on_radio_change(threshold, threshold_sent_);
        if (!send) {
            return;
        }
        if (const auto set = bench.client()->set_detection_threshold(*send)) {
            threshold_sent_ = threshold.value.has_value();
        } else {
            again_ = again_ || rpc::timed_out(set.error());
        }
    }

    // A radio that has just been opened, or found open.
    void meet_radio(Bench& bench)
    {
        static_cast<void>(read_calibration(bench));
        apply_detection(bench);
    }

    void put(std::string_view radio, DetectorField field, std::optional<double> value)
    {
        auto it = std::ranges::find(kept_, radio, &KeptDetection::radio);
        if (it == kept_.end()) {
            if (!value) {
                return;
            }
            it = kept_.insert(kept_.begin(), KeptDetection{std::string(radio), {}});
        }
        it->values[slot(field)] = value;
        std::rotate(kept_.begin(), it, it + 1);
        std::erase_if(kept_, [](const KeptDetection& one) {
            return std::ranges::none_of(one.values, [](const auto& v) { return v.has_value(); });
        });
        // The value for all radios is not one of the radios.
        std::size_t radios = 0;
        std::erase_if(kept_, [&](const KeptDetection& one) {
            return !one.radio.empty() && ++radios > kMostRadios;
        });
    }

    [[nodiscard]] Answer<Outcome> set_detection(const Command& command, Bench& bench)
    {
        if (given(command, "thresholdDb") && bench.radio().open) {
            const auto set =
                bench.client()->set_detection_threshold(*command.get_double("thresholdDb"));
            if (!set) {
                return std::unexpected(engine_refusal(set.error()));
            }
            threshold_sent_ = true;
        }
        const bool all = command.get_string("scope").value_or("radio") == "all" ||
                         ui::write_scope(radio_id_) == SettingScope::AllRadios;
        const std::vector<std::string> reset =
            texts_arg(command, "reset").value_or(std::vector<std::string>());
        bool any = false;
        for (std::size_t i = 0; i < ui::kDetectorFields.size(); ++i) {
            const DetectorField field = ui::kDetectorFields[i];
            if (std::ranges::find(reset, kDetectionArguments[i]) != reset.end()) {
                any = true;
                put(radio_id_, field, std::nullopt);
                if (all) {
                    put({}, field, std::nullopt);
                }
                if (field == DetectorField::Threshold) {
                    apply_detection(bench);
                }
                continue;
            }
            const auto value = command.get_double(kDetectionArguments[i]);
            if (!value) {
                continue;
            }
            any = true;
            if (all && !radio_id_.empty()) {
                put(radio_id_, field, std::nullopt);  // it would hide the other
            }
            put(all ? std::string_view() : std::string_view(radio_id_), field, *value);
        }
        if (any) {
            show(bench);
            if (const auto done = bench.keep(kKeptDetection, kept_json()); !done) {
                return refuse(code::kRefused, done.error().message);
            }
        }

        const auto confidence = in_force(bench, DetectorField::ConfidenceBar);
        const auto margin = in_force(bench, DetectorField::MarginBar);
        const auto threshold = in_force(bench, DetectorField::Threshold);
        DetectionBars now;
        now.min_confidence = confidence.value.value_or(0.0);
        now.min_margin = margin.value.value_or(0.0);
        now.of_radio = confidence.scope == SettingScope::ThisRadio ||
                       margin.scope == SettingScope::ThisRadio ||
                       threshold.scope == SettingScope::ThisRadio;
        for (std::size_t i = 0; i < ui::kDetectorFields.size(); ++i) {
            now.scopes[i] = in_force(bench, ui::kDetectorFields[i]).scope;
            now.own[i] = mine(ui::kDetectorFields[i]).value.has_value();
        }
        if (threshold.value) {
            now.threshold_db = *threshold.value;
        } else {
            // Nobody here chose one, so the engine says what it uses. The bars
            // are only there to have it send few tracks.
            const auto list = bench.radio().open
                                  ? bench.client()->detections(kMostBar, kMostBar)
                                  : Expected<rpc::DetectionList>(fail("nothing is open"));
            now.threshold_db = list && list->decisions > 0 ? list->detection_threshold_db
                                                           : ui::kEngineDefaultThresholdDb;
        }
        return Outcome{.json = detection_json(now)};
    }

    // ---- What is kept

    [[nodiscard]] std::string kept_json() const
    {
        std::vector<std::string> items;
        for (const KeptDetection& one : kept_) {
            JsonObject json;
            json.add_string("radio", one.radio);
            for (std::size_t i = 0; i < one.values.size(); ++i) {
                if (one.values[i]) {
                    json.add_double(kDetectionArguments[i], *one.values[i]);
                }
            }
            items.push_back(json.str());
        }
        return JsonObject().add_raw("items", json_list(items)).str();
    }

    void load(Bench& bench)
    {
        if (std::exchange(loaded_, true)) {
            return;
        }
        if (const auto text = bench.kept(kKeptNoise)) {
            if (const auto json = as_args(*text)) {
                for (std::size_t i = 0; i < kSwitches.size(); ++i) {
                    if (const auto on = json->get_bool(kSwitches[i].name)) {
                        switches_[i] = *on;
                    }
                }
            }
        }
        const auto text = bench.kept(kKeptDetection);
        const auto json = text ? as_args(*text) : std::nullopt;
        const auto items = json ? objects_arg(*json, "items") : std::nullopt;
        if (!items) {
            return;
        }
        // put() places each first, so the first is read last.
        for (auto item = items->rbegin(); item != items->rend(); ++item) {
            const auto radio = item->get_string("radio");
            if (!radio || radio->size() > kMostRadioId) {
                continue;
            }
            for (std::size_t i = 0; i < kDetectionArguments.size(); ++i) {
                if (const auto value = item->get_double(kDetectionArguments[i])) {
                    const DetectorField field = ui::kDetectorFields[i];
                    put(*radio, field, restored(field, *value));
                }
            }
        }
    }

    // ---- The client's own choices
    bool loaded_ = false;
    std::array<std::optional<bool>, 3> switches_;
    std::vector<KeptDetection> kept_;
    std::optional<File> file_;

    // ---- What the engine has
    std::string radio_id_;
    std::uint64_t epoch_ = 0;
    std::optional<rpc::Calibration> told_;
    bool threshold_sent_ = false;
    bool unread_ = false;  // the last read of the calibration failed
    bool again_ = false;   // something was not taken in time
    Clock::time_point next_{};
};

}  // namespace

std::span<const Operation> controls_operations() { return kOperations; }

std::unique_ptr<Part> make_controls() { return std::make_unique<Controls>(); }

std::string pace_json(double pace) { return JsonObject().add_double("pace", pace).str(); }

std::string loop_json(bool on) { return JsonObject().add_bool("on", on).str(); }

JsonObject calibration_fields(const rpc::Calibration& c)
{
    JsonObject json;
    json.add_bool("open", c.open)
        .add_string("key", c.key)
        .add_i64("correctionPpb", c.settings.correction_ppb)
        .add_bool("dcRemoval", c.settings.dc_removal)
        .add_bool("iqCorrection", c.settings.iq_correction)
        .add_bool("correctionApplied", c.correction_applied)
        .add_bool("persisted", c.persisted)
        .add_string("note", c.note)
        .add_i64("deviceCenterHz", c.device_center_hz)
        .add_bool("measured", c.measured)
        .add_u64("blocksMeasured", c.blocks_measured)
        .add_raw("dcDbfs", level(tame(c.dc_dbfs)))
        .add_raw("gainErrorDb", level(tame(c.gain_error_db)))
        .add_raw("phaseErrorDeg", level(tame(c.phase_error_deg)))
        .add_raw("imageRejectionDb", level(tame(c.image_rejection_db)))
        .add_bool("iqPlausible", c.iq_plausible);
    return json;
}

std::string calibration_event(const rpc::Calibration& calibration)
{
    return event("calibration", calibration_fields(calibration));
}

std::string radio_noise_json(const RadioNoise& noise)
{
    return JsonObject()
        .add_bool("impulse", noise.impulse)
        .add_bool("comb", noise.comb)
        .add_bool("spur", noise.spur)
        .str();
}

std::string detection_json(const DetectionBars& bars)
{
    JsonObject scopes;
    std::vector<std::string> own;
    for (std::size_t i = 0; i < kDetectionArguments.size(); ++i) {
        scopes.add_string(kDetectionArguments[i],
                          bars.scopes[i] == SettingScope::ThisRadio   ? "radio"
                          : bars.scopes[i] == SettingScope::AllRadios ? "all"
                                                                      : "default");
        if (bars.own[i]) {
            own.push_back(json_string(kDetectionArguments[i]));
        }
    }
    return JsonObject()
        .add_double("minConfidence", bars.min_confidence)
        .add_double("minMargin", bars.min_margin)
        .add_double("thresholdDb", bars.threshold_db)
        .add_string("scope", bars.of_radio ? "radio" : "all")
        .add_raw("scopes", scopes.str())
        .add_raw("own", json_list(own))
        .str();
}

}  // namespace revenant::gateway
