// An engine that is a set of values. A test sets what it answers, reads what it
// was asked, and calls back through the subscriptions it was given. Nothing here
// opens a device or a GPU.

#pragma once

#include <algorithm>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/rpc/client.h"

namespace revenant::gateway::test {

class FakeClient : public rpc::Client {
public:
    // Every call that changes something, as "name argument argument".
    std::vector<std::string> calls;
    // The next call of this name fails with this text, and all after it until it
    // is erased.
    std::map<std::string, std::string> failing;

    // ---- What it answers
    rpc::EngineInfo engine_info;
    std::optional<rpc::SourceDescriptor> descriptor;
    rpc::SourceStats stats;
    rpc::Calibration calibration_now;
    rpc::SourceTuning tuning;
    std::map<std::uint64_t, rpc::VrxStatus> receivers;
    std::map<std::uint64_t, rpc::VrxParams> params;
    std::uint64_t next_vrx = 100;
    rpc::DetectionList detection_list;
    rpc::TimeShiftExtent extent;
    std::map<std::uint64_t, rpc::RdsStation> stations;
    std::vector<rpc::DecoderInfo> decoder_list;
    rpc::VocoderPlugins vocoders;
    rpc::EnginePlugins plugins;
    rpc::SignalDecoderPlugins signal_plugins;
    std::map<std::uint64_t, rpc::SignalDecoderStatus> signal_statuses;
    rpc::TrunkStatusInfo trunk;
    rpc::TrunkRuleSet trunk_rules;
    rpc::CaptureCatalog catalog;
    rpc::CaptureSearchResult search_result;
    std::vector<rpc::CaptureBucket> buckets;
    std::optional<rpc::CaptureQuery> last_query;
    std::optional<rpc::CaptureOccupancyRequest> last_occupancy;
    rpc::TranscriptionStatus transcription;

    // ---- What it was given to call
    struct Decoding {
        DecodedCallback message;
        DecodedEndedCallback ended;
        DecodedImageCallback image;
    };
    std::map<std::pair<std::uint64_t, std::string>, Decoding> decoding;
    std::map<std::string, Decoding> wideband;  // by decoder
    std::uint64_t next_tap = 1;
    std::map<std::uint64_t, PassbandCallback> passbands;
    FrameCallback spectrum;
    std::uint32_t spectrum_nth = 0;
    TranscriptCallback on_transcript;
    TranscriptEndedCallback on_transcripts_ended;
    VrxEventCallback on_event;
    LeaseLostCallback on_lost;
    bool gone = false;

    [[nodiscard]] bool called(std::string_view text) const
    {
        return std::ranges::find(calls, text) != calls.end();
    }

    // ---- rpc::Client
    Expected<rpc::LeaseStatus> lease_status() override { return rpc::LeaseStatus{}; }
    void on_lease_lost(LeaseLostCallback callback) override { on_lost = std::move(callback); }
    bool disconnected() const override { return gone; }

    Expected<rpc::EngineInfo> info() override { return answer("info", engine_info); }
    Expected<bool> running() override { return descriptor.has_value(); }
    Expected<std::vector<rpc::SourceDescriptor>> list_sources() override
    {
        return std::vector<rpc::SourceDescriptor>{};
    }
    Expected<rpc::SourceStats> source_stats() override { return answer("source_stats", stats); }
    Expected<std::int64_t> set_source_center(std::int64_t hz) override
    {
        note("set_source_center", hz);
        engine_info.source_center = hz;
        return answer("set_source_center", hz);
    }
    Expected<rpc::SourceRetune> retune_source(std::int64_t hz) override
    {
        note("retune_source", hz);
        if (auto wrong = refusal("retune_source")) {
            return std::unexpected(*wrong);
        }
        engine_info.source_center = hz;
        rpc::SourceRetune out;
        out.granted_hz = hz;
        return out;
    }
    Expected<double> set_source_gain(std::string_view stage, double db) override
    {
        note("set_source_gain", stage, db);
        return answer("set_source_gain", db);
    }
    Status set_source_gain_auto(std::string_view stage, bool on) override
    {
        note("set_source_gain_auto", stage, on);
        return done("set_source_gain_auto");
    }
    Expected<double> set_source_pace(double pace) override
    {
        note("set_source_pace", pace);
        return answer("set_source_pace", pace);
    }
    Status set_source_loop(bool on) override
    {
        note("set_source_loop", on);
        return done("set_source_loop");
    }
    Expected<std::optional<rpc::SourceDescriptor>> source_descriptor() override
    {
        return answer("source_descriptor", descriptor);
    }
    Expected<rpc::Calibration> calibration() override
    {
        return answer("calibration", calibration_now);
    }
    Expected<rpc::Calibration> set_calibration(const rpc::CalibrationSettings& settings) override
    {
        note("set_calibration");
        calibration_asked = settings;
        return answer("set_calibration", calibration_now);
    }
    std::optional<rpc::CalibrationSettings> calibration_asked;
    Expected<rpc::SourceTuning> source_can_retune() override
    {
        return answer("source_can_retune", tuning);
    }
    Status open_source(std::string_view uri) override
    {
        note("open_source", uri);
        return done("open_source");
    }
    Status close_source() override
    {
        note("close_source");
        return done("close_source");
    }

    Expected<std::uint64_t> add_vrx(const rpc::VrxParams& p, rpc::VrxLifetime) override
    {
        const std::uint64_t id = next_vrx++;
        note("add_vrx", id);
        if (auto wrong = refusal("add_vrx")) {
            return std::unexpected(*wrong);
        }
        params[id] = p;
        receivers[id] = status_of(id, p);
        return id;
    }
    Status remove_vrx(std::uint64_t id) override
    {
        note("remove_vrx", id);
        if (receivers.erase(id) == 0) {
            return fail("no such receiver");
        }
        params.erase(id);
        return done("remove_vrx");
    }
    Status set_vrx_params(std::uint64_t id, const rpc::VrxParams& p) override
    {
        note("set_vrx_params", id);
        if (!receivers.contains(id)) {
            return fail("no such receiver");
        }
        if (auto wrong = refusal("set_vrx_params")) {
            return std::unexpected(*wrong);
        }
        params[id] = p;
        receivers[id] = status_of(id, p);
        return {};
    }
    Expected<rpc::VrxStatus> vrx_status(std::uint64_t id) override
    {
        const auto it = receivers.find(id);
        if (it == receivers.end()) {
            return fail("no such receiver");
        }
        return answer("vrx_status", it->second);
    }
    Expected<std::vector<std::uint64_t>> vrx_ids() override
    {
        std::vector<std::uint64_t> out;
        for (const auto& [id, status] : receivers) {
            out.push_back(id);
        }
        return out;
    }

    Expected<rpc::DetectionList> detections(double, double, bool) override
    {
        return answer("detections", detection_list);
    }
    Status set_detection_threshold(double db) override
    {
        note("set_detection_threshold", db);
        return done("set_detection_threshold");
    }
    Status set_impulse_excision(bool on) override
    {
        note("set_impulse_excision", on);
        return done("set_impulse_excision");
    }
    Status set_comb_cancel(bool on) override
    {
        note("set_comb_cancel", on);
        return done("set_comb_cancel");
    }
    Status set_spur_cancel(bool on) override
    {
        note("set_spur_cancel", on);
        return done("set_spur_cancel");
    }

    Expected<rpc::TimeShiftExtent> timeshift(std::optional<rpc::TimeShiftLimits> limits) override
    {
        if (limits) {
            note("timeshift", limits->seconds, limits->budget_bytes);
            if (auto wrong = refusal("timeshift")) {
                return std::unexpected(*wrong);
            }
            extent.limits = *limits;
        }
        return answer("timeshift", extent);
    }
    Expected<rpc::TimeShiftExtent> start_timeshift_replay(std::int64_t at_ns, double speed) override
    {
        note("start_timeshift_replay", at_ns, speed);
        if (auto wrong = refusal("start_timeshift_replay")) {
            return std::unexpected(*wrong);
        }
        extent.replaying = true;
        extent.replay_ns = at_ns;
        extent.replay_speed = speed;
        return extent;
    }
    Status stop_timeshift_replay() override
    {
        note("stop_timeshift_replay");
        extent.replaying = false;
        return done("stop_timeshift_replay");
    }

    Status set_plugin_receivers(bool allowed) override
    {
        note("set_plugin_receivers", allowed);
        return done("set_plugin_receivers");
    }

    Status subscribe_spectrum(std::uint32_t nth, FrameCallback callback) override
    {
        spectrum_nth = nth;
        spectrum = std::move(callback);
        return {};
    }
    void unsubscribe_spectrum() override { spectrum = nullptr; }
    Status subscribe_passband(std::uint64_t vrx, std::uint32_t, PassbandCallback callback) override
    {
        note("subscribe_passband", vrx);
        passbands[vrx] = std::move(callback);
        return done("subscribe_passband");
    }
    void unsubscribe_passband(std::uint64_t vrx) override
    {
        note("unsubscribe_passband", vrx);
        passbands.erase(vrx);
    }
    Expected<std::uint32_t> subscribe_audio(std::uint64_t vrx, std::uint32_t, AudioCallback,
                                            AudioEndedCallback) override
    {
        note("subscribe_audio", vrx);
        return 500U;  // milliseconds, the engine's default
    }
    void unsubscribe_audio(std::uint64_t vrx) override { note("unsubscribe_audio", vrx); }
    Expected<rpc::AudioStats> audio_stats(std::uint64_t) override { return rpc::AudioStats{}; }

    Expected<rpc::RdsStation> rds_station(std::uint64_t vrx) override
    {
        const auto it = stations.find(vrx);
        if (it == stations.end()) {
            return fail("this receiver has no RDS");
        }
        return answer("rds_station", it->second);
    }
    Status set_rds_region(std::uint64_t vrx, rpc::RdsRegion region) override
    {
        note("set_rds_region", vrx, static_cast<int>(region));
        return done("set_rds_region");
    }

    Expected<std::vector<rpc::DecoderInfo>> decoders() override
    {
        return answer("decoders", decoder_list);
    }
    Expected<rpc::VocoderPlugins> vocoder_plugins() override
    {
        return answer("vocoder_plugins", vocoders);
    }
    Expected<rpc::EnginePlugins> engine_plugins() override
    {
        return answer("engine_plugins", plugins);
    }
    Expected<rpc::SignalDecoderPlugins> signal_decoders() override
    {
        return answer("signal_decoders", signal_plugins);
    }
    Expected<rpc::SignalDecoderStatus> set_signal_decoder(std::uint64_t vrx, bool on,
                                                          const std::string& plugin) override
    {
        note("set_signal_decoder", vrx, on, plugin);
        if (!receivers.contains(vrx)) {
            return fail("no such receiver");
        }
        if (auto wrong = refusal("set_signal_decoder")) {
            return std::unexpected(*wrong);
        }
        rpc::SignalDecoderStatus status;
        status.on = on;
        if (on) {
            status.plugin = plugin;
        }
        signal_statuses[vrx] = status;
        return status;
    }
    Status select_signal_program(std::uint64_t vrx, std::uint32_t program) override
    {
        note("select_signal_program", vrx, program);
        const auto it = signal_statuses.find(vrx);
        if (it == signal_statuses.end() || !it->second.on) {
            return fail("this receiver has no signal decoder on");
        }
        if (auto wrong = refusal("select_signal_program")) {
            return std::unexpected(*wrong);
        }
        it->second.program = program;
        return {};
    }
    Expected<rpc::SignalDecoderStatus> signal_decoder_status(std::uint64_t vrx) override
    {
        if (!receivers.contains(vrx)) {
            return fail("no such receiver");
        }
        const auto it = signal_statuses.find(vrx);
        return answer("signal_decoder_status",
                      it == signal_statuses.end() ? rpc::SignalDecoderStatus{} : it->second);
    }

    Status set_trunk_follow(std::uint64_t vrx, bool on, std::uint32_t most) override
    {
        note("set_trunk_follow", vrx, on, most);
        return done("set_trunk_follow");
    }
    Expected<rpc::TrunkStatusInfo> trunk_status() override { return answer("trunk_status", trunk); }
    Status set_trunk_rules(const rpc::TrunkRuleSet& rules) override
    {
        note("set_trunk_rules");
        trunk_rules = rules;
        return done("set_trunk_rules");
    }

    Expected<rpc::CaptureCatalog> capture_catalog(std::optional<std::int64_t> from,
                                                  std::optional<std::int64_t> to) override
    {
        note("capture_catalog", from.value_or(-1), to.value_or(-1));
        return answer("capture_catalog", catalog);
    }
    Expected<rpc::CaptureSearchResult> capture_search(const rpc::CaptureQuery& query) override
    {
        note("capture_search");
        last_query = query;
        return answer("capture_search", search_result);
    }
    Expected<std::vector<rpc::CaptureBucket>> capture_occupancy(
        const rpc::CaptureOccupancyRequest& request) override
    {
        note("capture_occupancy");
        last_occupancy = request;
        return answer("capture_occupancy", buckets);
    }

    Expected<std::string> subscribe_decoded(std::uint64_t vrx, std::string_view decoder,
                                            DecodedCallback message, DecodedEndedCallback ended,
                                            DecodedImageCallback image) override
    {
        note("subscribe_decoded", vrx, decoder);
        if (auto wrong = refusal("subscribe_decoded")) {
            return std::unexpected(*wrong);
        }
        decoding[{vrx, std::string(decoder)}] = {std::move(message), std::move(ended),
                                                 std::move(image)};
        return std::string(decoder);
    }
    void unsubscribe_decoded(std::uint64_t vrx, std::string_view decoder) override
    {
        note("unsubscribe_decoded", vrx, decoder);
        decoding.erase({vrx, std::string(decoder)});
    }
    Expected<WidebandSubscription> subscribe_wideband_decoded(std::string_view decoder,
                                                              std::int64_t offset_hz,
                                                              DecodedCallback message,
                                                              DecodedEndedCallback ended,
                                                              DecodedImageCallback image) override
    {
        note("subscribe_wideband_decoded", decoder, offset_hz);
        if (auto wrong = refusal("subscribe_wideband_decoded")) {
            return std::unexpected(*wrong);
        }
        wideband[std::string(decoder)] = {std::move(message), std::move(ended), std::move(image)};
        const std::uint64_t tap = next_tap++;
        return WidebandSubscription{.key = tap, .rate = 2'400'000, .tap = tap};
    }
    Expected<rpc::DecodedStats> decoded_stats(std::uint64_t, std::string_view) override
    {
        return rpc::DecodedStats{};
    }

    Expected<rpc::TranscriptionStatus> set_transcription(bool on) override
    {
        note("set_transcription", on);
        return answer("set_transcription", transcription);
    }
    Expected<rpc::TranscriptionStatus> transcription_status() override
    {
        return answer("transcription_status", transcription);
    }
    Status set_vrx_transcribe(std::uint64_t vrx, rpc::TranscribeChoice choice) override
    {
        note("set_vrx_transcribe", vrx, static_cast<int>(choice));
        return done("set_vrx_transcribe");
    }
    Status subscribe_transcripts(TranscriptCallback callback, TranscriptEndedCallback ended) override
    {
        note("subscribe_transcripts");
        on_transcript = std::move(callback);
        on_transcripts_ended = std::move(ended);
        return done("subscribe_transcripts");
    }
    void unsubscribe_transcripts() override
    {
        note("unsubscribe_transcripts");
        on_transcript = nullptr;
        on_transcripts_ended = nullptr;
    }

    Status subscribe_vrx_events(VrxEventCallback callback, VrxEventEndedCallback) override
    {
        on_event = std::move(callback);
        return {};
    }
    void unsubscribe_vrx_events() override { on_event = nullptr; }
    std::uint64_t frames_received() const override { return 0; }
    std::uint64_t frames_dropped() const override { return 0; }

private:
    [[nodiscard]] static rpc::VrxStatus status_of(std::uint64_t id, const rpc::VrxParams& p)
    {
        rpc::VrxStatus s;
        s.id = id;
        s.params = p;
        return s;
    }

    template <class... Arguments>
    void note(std::string_view name, const Arguments&... arguments)
    {
        std::string text(name);
        ((text += std::format(" {}", arguments)), ...);
        calls.push_back(std::move(text));
    }

    [[nodiscard]] std::optional<Error> refusal(const std::string& name) const
    {
        const auto it = failing.find(name);
        return it == failing.end() ? std::nullopt : std::optional(fail(it->second).error());
    }
    [[nodiscard]] Status done(const std::string& name) const
    {
        if (auto wrong = refusal(name)) {
            return std::unexpected(*wrong);
        }
        return {};
    }
    template <class T>
    [[nodiscard]] Expected<T> answer(const std::string& name, const T& value) const
    {
        if (auto wrong = refusal(name)) {
            return std::unexpected(*wrong);
        }
        return value;
    }
};

}  // namespace revenant::gateway::test
