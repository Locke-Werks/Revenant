#include "tools/gateway/events.h"

#include <algorithm>
#include <cmath>

#include "render/colour_map.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/base/display_sync.h"

namespace revenant::gateway {

namespace {

[[nodiscard]] std::string numbers(const std::vector<double>& values)
{
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const double v : values) {
        out.push_back(json_number(v));
    }
    return json_list(out);
}


// More than the desktop's panel draws, and a bound on one event.
constexpr std::size_t kMostSymbolValues = 1'024;
constexpr std::size_t kMostEyeValues = 4'096;

[[nodiscard]] std::string thousandth(float value)
{
    if (!std::isfinite(value)) {
        return "0";
    }
    std::string text = std::format("{:.3f}", value);
    text.erase(text.find_last_not_of('0') + 1);
    if (text.back() == '.') {
        text.pop_back();
    }
    return text == "-0" ? "0" : text;
}

[[nodiscard]] std::string thousandths(const std::vector<float>& values, std::size_t most)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < std::min(values.size(), most); ++i) {
        out.push_back(thousandth(values[i]));
    }
    return json_list(out);
}

[[nodiscard]] std::string_view label_kind(rpc::LabelKind kind)
{
    switch (kind) {
    case rpc::LabelKind::AnalogModulation:
        return "analog";
    case rpc::LabelKind::DigitalFamily:
        return "digital";
    case rpc::LabelKind::Protocol:
        return "protocol";
    case rpc::LabelKind::Unknown:
        break;
    }
    return "unknown";
}

[[nodiscard]] std::string_view comb_lock(std::uint8_t lock)
{
    return lock == 0 ? "none" : lock == 1 ? "acquiring" : "locked";
}

[[nodiscard]] std::string noise_json(const rpc::VrxParams& p)
{
    std::vector<std::string> notches;
    const auto resolved = rpc::resolved_notches(p);
    // A notch that is off and at its default is one nobody set.
    std::size_t used = resolved.size();
    while (used > 0 && !resolved[used - 1].enabled) {
        --used;
    }
    for (std::size_t i = 0; i < used; ++i) {
        notches.push_back(JsonObject()
                              .add_i64("offsetHz", resolved[i].hz)
                              .add_i64("widthHz", resolved[i].width_hz)
                              .add_double("depthDb", resolved[i].depth_db)
                              .add_bool("on", resolved[i].enabled)
                              .str());
    }
    return JsonObject()
        .add_bool("blanker", p.nb_enabled)
        .add_double("blankerDb", p.nb_threshold_db)
        .add_raw("notches", json_list(notches))
        .add_bool("autoNotch", p.auto_notch_enabled)
        .add_bool("reduction", p.nr_enabled)
        .add_double("reductionStrength", p.nr_strength)
        .add_bool("profile", p.profile_enabled)
        .add_double("profileDb", p.profile_strength_db)
        .add_bool("profileAutoLearn", p.profile_auto_learn)
        .add_bool("split", p.display_split)
        .str();
}

[[nodiscard]] JsonObject mix_object(const Mix& mix)
{
    return JsonObject()
        .add_raw("gainDb", level(mix.gain_db))
        .add_bool("muted", mix.muted)
        .add_bool("solo", mix.solo)
        .add_bool("spatial", mix.spatial);
}

}  // namespace

std::string json_list(const std::vector<std::string>& items)
{
    std::string out = "[";
    for (const std::string& item : items) {
        if (out.size() > 1) {
            out += ',';
        }
        out += item;
    }
    return out + "]";
}

std::string strings(const std::vector<std::string>& values)
{
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const std::string& v : values) {
        out.push_back(json_string(v));
    }
    return json_list(out);
}

std::string level(double value)
{
    // Rounding in binary leaves 0.30000000000000004; printing hundredths as a
    // whole number and a divisor does not.
    const double hundredths = std::round(value * 100.0);
    if (!std::isfinite(hundredths) || std::fabs(hundredths) > 1e15) {
        return json_number(value);
    }
    const auto whole = static_cast<long long>(hundredths);
    std::string out = std::to_string(std::llabs(whole) / 100);
    if (const long long part = std::llabs(whole) % 100; part != 0) {
        out += part % 10 == 0 ? "." + std::to_string(part / 10)
                              : std::string(part < 10 ? ".0" : ".") + std::to_string(part);
    }
    return whole < 0 ? "-" + out : out;
}

// ---- Session ----------------------------------------------------------------------

std::string bye_event(std::string_view reason)
{
    return event("bye", JsonObject().add_string("reason", reason));
}

std::string ping_event() { return event("ping"); }

std::string lease_event(std::string_view state, std::string_view holder, std::string_view since)
{
    JsonObject o;
    o.add_string("state", state);
    if (!holder.empty()) {
        o.add_string("holder", holder);
    }
    if (!since.empty()) {
        o.add_string("since", since);
    }
    return event("lease", o);
}

std::string engine_event(std::string_view state, std::string_view detail,
                         std::string_view exit_reason)
{
    JsonObject o;
    o.add_string("state", state);
    if (!detail.empty()) {
        o.add_string("detail", detail);
    }
    if (!exit_reason.empty()) {
        o.add_string("exitReason", exit_reason);
    }
    return event("engine", o);
}

std::string engine_info_json(const EngineSummary& engine)
{
    JsonObject o;
    o.add_bool("running", engine.running)
        .add_bool("startedByGateway", engine.started_by_gateway)
        .add_bool("startable", engine.startable);
    if (!engine.info) {
        return o.str();
    }
    const rpc::EngineInfo& i = *engine.info;
    o.add_raw("device", JsonObject()
                            .add_string("name", i.device.name)
                            .add_u64("driverVersion", i.device.driver_version)
                            .add_string("vendor", i.device.vendor)
                            .str())
        .add_raw("grid", JsonObject()
                             .add_u64("channels", i.grid.channels)
                             .add_u64("tapsPerBranch", i.grid.taps_per_branch)
                             .add_u64("decimation", i.grid.decimation)
                             .str())
        .add_u64("sourceRateHz", i.source_rate)
        .add_u64("channelRateHz", i.channel_rate)
        .add_i64("channelSpacingHz", i.channel_spacing);
    if (i.spectrum.enabled()) {
        o.add_raw("spectrum", JsonObject()
                                  .add_u64("bins", i.spectrum.bins)
                                  .add_double("binWidthHz", i.spectrum.bin_width.hertz())
                                  .str());
    } else {
        o.add_null("spectrum");
    }
    return o.add_raw("realtimeFactor", level(i.realtime_factor))
        .add_double("pacedBy", i.source_paced_by)
        .add_raw("ringSeconds", level(i.ring_seconds))
        .str();
}

// ---- Radio --------------------------------------------------------------------------

std::string sources_json(const std::vector<ListedSource>& sources)
{
    std::vector<std::string> items;
    for (const ListedSource& listed : sources) {
        const rpc::SourceDescriptor& s = listed.source;
        std::int64_t low = 0;
        std::int64_t high = 0;
        for (const rpc::TuneRange& range : s.tune_ranges) {
            low = &range == &s.tune_ranges.front() ? range.low_hz : std::min(low, range.low_hz);
            high = std::max(high, range.high_hz);
        }
        std::vector<std::string> rates;
        for (const std::uint32_t rate : s.sample_rates) {
            rates.push_back(std::to_string(rate));
        }
        std::vector<std::string> stages;
        for (const rpc::GainStage& stage : s.gain_stages) {
            stages.push_back(JsonObject()
                                 .add_string("stage", stage.name)
                                 .add_double("minDb", stage.min_db)
                                 .add_double("maxDb", stage.max_db)
                                 .add_raw("stepsDb", numbers(stage.steps_db))
                                 .add_bool("hasAuto", stage.has_auto)
                                 .str());
        }
        JsonObject o;
        o.add_string("uri", s.uri)
            .add_string("name", s.display_name)
            .add_string("backend", s.backend)
            .add_string("serial", s.serial);
        if (!listed.label.empty()) {
            o.add_string("label", listed.label);
        }
        o.add_u64("index", listed.index)
            .add_i64("lowHz", low)
            .add_i64("highHz", high)
            .add_raw("rates", json_list(rates))
            .add_u64("minRateHz", s.min_rate)
            .add_u64("maxRateHz", s.max_rate)
            .add_raw("gainStages", json_list(stages))
            .add_bool("offsetTuning", s.offset_tuning_available)
            .add_bool("directSampling", s.direct_sampling_available)
            .add_bool("upconverter", s.upconverter)
            .add_raw("notes", strings(s.notes));
        if (!s.available()) {
            o.add_string("unavailable", s.unavailable);
        }
        if (!listed.saved_uri.empty()) {
            o.add_raw("saved", JsonObject().add_string("uri", listed.saved_uri).str());
        }
        items.push_back(o.str());
    }
    return JsonObject().add_raw("sources", json_list(items)).str();
}

bool asks_for_loop(std::string_view uri)
{
    const std::size_t mark = uri.find('?');
    std::string_view rest = mark == std::string_view::npos ? "" : uri.substr(mark + 1);
    while (!rest.empty()) {
        const std::size_t end = rest.find('&');
        const std::string_view one = rest.substr(0, end);
        if (one.starts_with("loop=")) {
            std::string value(one.substr(5));
            std::ranges::transform(value, value.begin(), [](char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            });
            return value == "1" || value == "true" || value == "on" || value == "yes";
        }
        rest = end == std::string_view::npos ? "" : rest.substr(end + 1);
    }
    return false;
}

JsonObject source_fields(const SourceState& s)
{
    JsonObject o;
    o.add_bool("open", s.open);
    if (!s.open) {
        return o;
    }
    std::vector<std::string> gains;
    for (const rpc::GainStage& stage : s.gains) {
        JsonObject g;
        g.add_string("stage", stage.name);
        if (stage.in_force_db) {
            g.add_double("inForceDb", *stage.in_force_db);
        } else {
            g.add_null("inForceDb");
        }
        gains.push_back(g.add_bool("auto", stage.in_force_auto).str());
    }
    o.add_string("uri", s.uri)
        .add_string("name", s.name)
        .add_string("backend", s.backend)
        .add_i64("centerHz", s.center_hz)
        .add_u64("rateHz", s.rate_hz)
        .add_i64("lowHz", s.low_hz)
        .add_i64("highHz", s.high_hz)
        .add_bool("canRetune", s.can_retune)
        .add_bool("live", s.live)
        .add_bool("running", s.running)
        .add_u64("epoch", s.epoch)
        .add_double("pace", s.pace)
        .add_bool("loop", s.loop)
        .add_raw("realtimeFactor", level(s.realtime_factor))
        .add_raw("gains", json_list(gains));
    if (!s.native_format.empty()) {
        o.add_string("nativeFormat", s.native_format);
    }
    if (s.length_samples != 0) {
        o.add_raw("lengthSamples", decimal_unsigned(s.length_samples));
    }
    return o;
}

std::string source_event(const SourceState& source)
{
    return event("source", source_fields(source));
}

std::string source_stats_event(const rpc::SourceStats& s, bool spur_on,
                               std::optional<double> peak_dbfs,
                               std::optional<std::uint64_t> frames_dropped)
{
    JsonObject o;
    o.add_raw("samplesDelivered", decimal_unsigned(s.samples_delivered))
        .add_raw("samplesLost", decimal_unsigned(s.samples_lost))
        .add_u64("overrunEvents", s.overrun_events)
        .add_string("directSampling", rpc::direct_sampling_mode_name(s.direct_sampling))
        .add_raw("frontEnd", JsonObject()
                                 .add_string("state", rpc::front_end_state_name(s.front_end))
                                 .add_raw("slope", level(s.front_end_slope))
                                 .add_raw("floorLiftDb", level(s.front_end_floor_lift_db))
                                 .str())
        .add_raw("impulse", JsonObject()
                                .add_bool("on", s.impulse_excision)
                                .add_raw("excised", decimal_unsigned(s.excised_samples))
                                .str())
        .add_raw("comb", JsonObject()
                             .add_bool("on", s.comb_cancel)
                             .add_string("lock", comb_lock(s.comb_lock))
                             .add_u64("lines", s.comb_lines)
                             .add_raw("suppressionDb",
                                      level(static_cast<double>(s.comb_suppression_db)))
                             .str())
        .add_raw("spur", JsonObject().add_bool("on", spur_on).str());
    if (peak_dbfs) {
        o.add_raw("peakDbfs", level(*peak_dbfs));
    }
    if (frames_dropped) {
        o.add_u64("spectrumFramesDropped", *frames_dropped);
    }
    o.add_raw("capture",JsonObject()
                             .add_bool("on", s.capture_on)
                             .add_u64("segmentsWritten", s.capture_segments_written)
                             .add_raw("bytesWritten", decimal_unsigned(s.capture_bytes_written))
                             .add_u64("blocksDropped", s.capture_blocks_dropped)
                             .add_raw("retainedBytes", decimal_unsigned(s.capture_retained_bytes))
                             .add_string("lastError", s.capture_last_error)
                             .str());
    return event("sourceStats", o);
}

// ---- Receivers ------------------------------------------------------------------------

std::int64_t edge_limit(const rpc::VrxPlacement& placement)
{
    const double limit =
        0.5 * static_cast<double>(placement.channel_rate) - std::fabs(placement.residual.hertz());
    return limit > 0.0 ? static_cast<std::int64_t>(limit) : 0;
}

Edges asked_edges(const rpc::VrxParams& p, const rpc::VrxPlacement& placement)
{
    if (p.passband_low != 0 || p.passband_high != 0) {
        return {p.passband_low, p.passband_high};
    }
    if (p.bandwidth == 0) {
        // The mode's own, which only the engine has: what it granted is what
        // was asked unless it says it clamped.
        return {placement.granted_low, placement.granted_high};
    }
    switch (p.demod) {
    case rpc::Demod::Usb:
        return {0, p.bandwidth};
    case rpc::Demod::Lsb:
        return {-p.bandwidth, 0};
    default:
        return {-(p.bandwidth / 2), p.bandwidth / 2};
    }
}

JsonObject receiver_fields(const Receiver& r)
{
    const Edges asked = asked_edges(r.params, r.placement);
    JsonObject o;
    o.add_u64("vrx", r.vrx)
        .add_u64("n", r.n)
        .add_i64("hz", r.hz)
        .add_string("mode", mode_name(r.params.demod))
        .add_i64("bandwidthHz", asked.high - asked.low)
        .add_i64("lowHz", asked.low)
        .add_i64("highHz", asked.high)
        .add_i64("grantedLowHz", r.placement.granted_low)
        .add_i64("grantedHighHz", r.placement.granted_high)
        .add_i64("edgeLimitHz", edge_limit(r.placement))
        .add_bool("clamped", r.placement.bandwidth_clamped);
    if (!r.placement.clamp_reason.empty()) {
        o.add_string("clampReason", r.placement.clamp_reason);
    }
    return o.add_double("squelchDbfs", r.params.squelch_dbfs)
        .add_bool("agcEnabled", r.params.agc_enabled)
        .add_u64("demodRateHz", r.demod_rate)
        .add_u64("audioRateHz", r.audio_rate)
        .add_string("transcribe", r.transcribe == rpc::TranscribeChoice::On    ? "on"
                                  : r.transcribe == rpc::TranscribeChoice::Off ? "off"
                                                                               : "auto")
        .add_bool("transcribing", r.transcribing)
        .add_raw("decoders", strings(r.decoders))
        .add_raw("mix", mix_object(r.mix).str())
        .add_raw("noise", noise_json(r.params))
        .add_bool("aft", r.aft)
        .add_bool("autoFilter", r.auto_filter)
        .add_bool("replay", r.params.timeshift_replay)
        .add_string("openedBy", r.opened_by);
}

std::string receiver_event(const Receiver& receiver)
{
    return event("vrx", receiver_fields(receiver));
}

std::string receiver_removed_event(std::uint32_t vrx, std::int64_t hz, std::string_view cause,
                                   std::string_view reason)
{
    return event("vrxRemoved", JsonObject()
                                   .add_u64("vrx", vrx)
                                   .add_i64("hz", hz)
                                   .add_string("cause", cause)
                                   .add_string("reason", reason));
}

std::string receiver_status_event(std::uint32_t vrx, std::string_view audio_error,
                                  std::string_view decoder, std::string_view decoder_error)
{
    JsonObject o;
    o.add_u64("vrx", vrx);
    if (!audio_error.empty()) {
        o.add_string("audioError", audio_error);
    }
    if (!decoder_error.empty()) {
        o.add_string("decoder", decoder).add_string("decoderError", decoder_error);
    }
    return event("vrxStatus", o);
}

std::string meter_event(const std::vector<MeterItem>& items)
{
    std::vector<std::string> out;
    for (const MeterItem& m : items) {
        out.push_back(JsonObject()
                          .add_u64("vrx", m.vrx)
                          .add_raw("levelDbfs", level(m.level_dbfs))
                          .add_bool("squelchOpen", m.squelch_open)
                          .add_u64("dropped", m.dropped)
                          .str());
    }
    return event("meter", JsonObject().add_raw("items", json_list(out)));
}

JsonObject mix_fields(const std::vector<MixItem>& items, double voice_gain_db)
{
    std::vector<std::string> out;
    for (const MixItem& m : items) {
        out.push_back(JsonObject()
                          .add_u64("vrx", m.vrx)
                          .add_raw("gainDb", level(m.mix.gain_db))
                          .add_bool("muted", m.mix.muted)
                          .add_bool("solo", m.mix.solo)
                          .add_bool("spatial", m.mix.spatial)
                          .str());
    }
    return JsonObject()
        .add_raw("items", json_list(out))
        .add_raw("voiceGainDb", level(voice_gain_db));
}

std::string mix_event(const std::vector<MixItem>& items, double voice_gain_db)
{
    return event("mix", mix_fields(items, voice_gain_db));
}

std::string passband_info_event(std::uint32_t vrx, const rpc::PassbandFrame& frame,
                                bool with_symbols)
{
    std::vector<std::string> notches;
    for (const rpc::PassbandNotchMark& n : frame.notch_marks) {
        notches.push_back(JsonObject()
                              .add_double("offsetHz", n.offset_hz)
                              .add_double("widthHz", n.width_hz)
                              .add_double("depthDb", n.depth_db)
                              .str());
    }
    std::vector<std::string> carriers;
    for (const rpc::PassbandCarrier& c : frame.carriers) {
        carriers.push_back(JsonObject()
                               .add_double("offsetHz", c.offset_hz)
                               .add_double("widthHz", c.width_hz)
                               .add_raw("levelDb", level(static_cast<double>(c.level_db)))
                               .add_raw("ageSeconds", level(static_cast<double>(c.age_seconds)))
                               .str());
    }
    JsonObject o;
    o.add_u64("vrx", vrx)
        .add_raw("notches", json_list(notches))
        .add_bool("notchAudioOnly", frame.notch_audio_only)
        .add_raw("carriers", json_list(carriers));
    if (!frame.audio_power_db.empty()) {
        o.add_double("audioBinHz", frame.audio_bin_hz);
    }
    if (with_symbols && frame.symbols && frame.symbols->kind != rpc::SymbolKind::None) {
        const rpc::SymbolScope& s = *frame.symbols;
        o.add_raw("symbols",
                  JsonObject()
                      .add_string("kind", s.kind == rpc::SymbolKind::Levels ? "levels"
                                                                            : "constellation")
                      .add_double("rateHz", s.symbol_rate_hz)
                      .add_raw("points", thousandths(s.points, kMostSymbolValues))
                      .add_raw("ideal", thousandths(s.ideal, kMostSymbolValues))
                      .add_raw("errorRms", thousandth(s.error_rms))
                      .add_raw("timingOffset", thousandth(s.timing_offset))
                      .add_raw("rateErrorPpm", level(static_cast<double>(s.rate_error_ppm)))
                      .str());
        if (s.eye_trace_length != 0) {
            const std::size_t whole =
                kMostEyeValues / s.eye_trace_length * std::size_t{s.eye_trace_length};
            o.add_raw("eye", JsonObject()
                                 .add_u64("traceLength", s.eye_trace_length)
                                 .add_raw("values", thousandths(s.eye, whole))
                                 .str());
        }
    }
    return event("passbandInfo", o);
}

std::string detections_event(const rpc::DetectionList& list, std::size_t most,
                             const std::function<bool(const rpc::Detection&)>& keep,
                             const std::function<std::int64_t(std::uint64_t)>& to_ns)
{
    std::vector<const rpc::Detection*> kept;
    for (const rpc::Detection& d : list.detections) {
        if (d.state != rpc::TrackState::Merged && keep(d)) {
            kept.push_back(&d);
        }
    }
    const std::size_t total = kept.size();
    if (kept.size() > most) {
        std::ranges::nth_element(kept, kept.begin() + static_cast<std::ptrdiff_t>(most),
                                 std::ranges::greater{}, &rpc::Detection::snr_2500_db);
        kept.resize(most);
    }
    std::ranges::sort(kept, {}, &rpc::Detection::center_hz);

    std::vector<std::string> items;
    for (const rpc::Detection* d : kept) {
        JsonObject o;
        o.add_raw("id", decimal_unsigned(d->id))
            .add_i64("centerHz", d->center_hz)
            .add_i64("bandwidthHz", d->bandwidth_hz)
            .add_raw("snrDb", level(d->snr_2500_db))
            .add_raw("confidence", level(d->confidence))
            .add_raw("marginConfidence", level(d->margin_confidence))
            .add_raw("concentration", level(d->concentration))
            .add_string("state", rpc::track_state_name(d->state))
            .add_string("label", d->label.name)
            .add_string("labelKind", label_kind(d->label.kind))
            .add_raw("labelConfidence", level(d->label.confidence))
            .add_bool("mayDrive", d->label.may_drive);
        if (d->label.symbol_rate_hz > 0.0) {
            o.add_raw("symbolRateHz", level(d->label.symbol_rate_hz));
        }
        if (d->label.hd_hybrid) {
            o.add_bool("hd", true);
        }
        o.add_raw("firstSeenNs", decimal(to_ns(d->first_seen)))
            .add_raw("lastSeenNs", decimal(to_ns(d->last_seen)));
        items.push_back(o.str());
    }
    return event("detections",
                 JsonObject()
                     .add_raw("items", json_list(items))
                     .add_raw("thresholdDb", level(list.detection_threshold_db))
                     .add_raw("noiseFloorDbfs", level(list.noise_floor_dbfs))
                     .add_u64("total", std::max<std::uint64_t>(total, list.total))
                     .add_u64("decisions", list.decisions));
}

std::string detections_error_event(std::string_view error)
{
    return event("detections", JsonObject().add_raw("items", "[]").add_string("error", error));
}

// ---- Settings ----------------------------------------------------------------------------

namespace {

[[nodiscard]] JsonObject setting_fields(const SettingItem& item)
{
    return JsonObject()
        .add_string("name", item.name)
        .add_raw("value", item.value)
        .add_string("source", item.from_client ? "client" : "desktop");
}

}  // namespace

std::string settings_event(const std::vector<SettingItem>& items)
{
    std::vector<std::string> out;
    bool black = false;
    for (const SettingItem& item : items) {
        out.push_back(setting_fields(item)
                          .add_string("scope", "all")
                          .add_bool("settable", true)
                          .add_bool("needsRestart", item.needs_restart)
                          .str());
        black = black || (item.name == "oledBlack" && item.value == "true");
    }
    return event("settings", JsonObject()
                                 .add_raw("items", json_list(out))
                                 .add_raw("themes", themes_json(black)));
}

std::string themes_json(bool black)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < ui::colour_map::kThemes.size(); ++i) {
        constexpr char kHex[] = "0123456789abcdef";
        std::string colours;
        colours.reserve(256 * 6);
        for (const auto& c : base::spectrum_palette(i, black)) {
            for (const std::uint8_t part : {c.r, c.g, c.b}) {
                colours += kHex[part >> 4];
                colours += kHex[part & 15];
            }
        }
        out.push_back(JsonObject()
                          .add_string("id", ui::colour_map::kThemes[i].id)
                          .add_string("name", ui::colour_map::kThemes[i].name)
                          .add_string("colours", colours)
                          .str());
    }
    return json_list(out);
}

std::string setting_reply(const SettingItem& item)
{
    return setting_fields(item).add_bool("needsRestart", item.needs_restart).str();
}

}  // namespace revenant::gateway
