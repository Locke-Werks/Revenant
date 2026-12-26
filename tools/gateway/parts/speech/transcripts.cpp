#include "tools/gateway/parts/speech/transcripts.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "models/call_log.h"
#include "models/transcription.h"
#include "tools/gateway/events.h"
#include "tools/gateway/parts/decoders/part.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

// Longer ago than this is an index of some other stream, not an utterance.
constexpr double kMostSecondsAgo = 86'400.0;

[[nodiscard]] std::string_view state_name(rpc::TranscriptionModelState state)
{
    switch (state) {
    case rpc::TranscriptionModelState::Downloading:
        return "downloading";
    case rpc::TranscriptionModelState::Verifying:
        return "verifying";
    case rpc::TranscriptionModelState::Loading:
        return "loading";
    case rpc::TranscriptionModelState::Ready:
        return "ready";
    case rpc::TranscriptionModelState::Failed:
        return "failed";
    case rpc::TranscriptionModelState::Absent:
        break;
    }
    return "absent";
}

[[nodiscard]] double seconds_of(double value)
{
    return std::isfinite(value) ? std::clamp(value, 0.0, kMostSecondsAgo) : 0.0;
}

// Its length on the receiver's own clock, for an end that is known.
[[nodiscard]] SpokenAt ending(const rpc::Transcript& t, std::int64_t end_ns)
{
    const double length =
        t.sample_rate == 0 || t.end_sample < t.start_sample
            ? 0.0
            : seconds_of(static_cast<double>(t.end_sample - t.start_sample) / t.sample_rate);
    return {end_ns - static_cast<std::int64_t>(length * 1e9), end_ns};
}

// More than a call's protocol says about itself.
constexpr std::size_t kMostFieldBytes = 16 * 1024;

[[nodiscard]] std::string fields_json(const std::vector<rpc::DecodedField>& fields)
{
    std::size_t room = kMostFieldBytes;
    bool cut = false;
    return decoded_fields_json(fields, room, cut);
}

}  // namespace

JsonObject transcription_fields(const rpc::TranscriptionStatus& status, const std::string& fault)
{
    JsonObject o;
    o.add_bool("enabled", status.enabled)
        .add_string("state", state_name(status.model_state))
        .add_string("model", plain_text(status.model_name, kMostPlainName));
    if (status.model_state == rpc::TranscriptionModelState::Downloading &&
        status.bytes_total != 0) {
        // Whole hundredths: a step finer than that is an event for nothing.
        o.add_raw("downloadFraction",
                  level(ui::download_percent(status.bytes_done, status.bytes_total) / 100.0));
    }
    o.add_u64("queued", status.queued)
        .add_u64("rejected", status.rejected)
        .add_double("lastLatencyMs", std::round(status.last_latency_ms));
    if (const std::string& why = fault.empty() ? status.detail : fault; !why.empty()) {
        o.add_string("fault", plain_text(why, kMostPlainSentence));
    }
    return o;
}

std::string transcription_status_event(const rpc::TranscriptionStatus& status,
                                       const std::string& fault)
{
    return event("transcriptionStatus", transcription_fields(status, fault));
}

SpokenAt spoken_at(const rpc::Transcript& t, std::int64_t now_ns,
                   const std::optional<SourceNow>& source)
{
    if (source && source->rate_hz != 0 && t.source_start <= t.source_end &&
        t.source_end <= source->index) {
        const auto ago = [&](std::uint64_t index) {
            return static_cast<double>(source->index - index) / source->rate_hz;
        };
        if (ago(t.source_start) <= kMostSecondsAgo) {
            return {now_ns - static_cast<std::int64_t>(ago(t.source_start) * 1e9),
                    now_ns - static_cast<std::int64_t>(ago(t.source_end) * 1e9)};
        }
    }
    return ending(t, now_ns - static_cast<std::int64_t>(seconds_of(t.latency_ms / 1e3) * 1e9));
}

SpokenAt spoken_in_replay(const rpc::Transcript& t, std::int64_t replay_ns, double speed)
{
    const double since = seconds_of(t.latency_ms / 1e3 * speed);
    return ending(t, replay_ns - static_cast<std::int64_t>(since * 1e9));
}

std::string system_of(const rpc::Transcript& t)
{
    // As a message that opens a call, so that the call list's own naming is used.
    rpc::DecodedMessage opening;
    opening.decoder = t.mode;
    opening.kind = "ldu1";
    opening.fields = t.fields;
    const auto frames = ui::call_frames(opening, 0, t.center_hz, {});
    return frames.empty() ? std::string() : frames.front().system;
}

std::optional<std::uint32_t> talkgroup_of(const rpc::Transcript& t)
{
    for (const rpc::DecodedField& field : t.fields) {
        if (field.key == "talkgroup") {
            const std::int64_t* value = field.integer();
            if (value != nullptr && *value >= 0 &&
                *value <= std::numeric_limits<std::uint32_t>::max()) {
                return static_cast<std::uint32_t>(*value);
            }
        }
    }
    return std::nullopt;
}

std::string transcript_event(std::uint32_t vrx, const rpc::Transcript& t, const SpokenAt& at,
                             const std::optional<std::string>& alias)
{
    JsonObject o;
    if (vrx != 0) {
        o.add_u64("vrx", vrx);
    }
    o.add_u64("sequence", t.sequence)
        .add_string("text", plain_text(t.text, kMostPlainSpeech))
        .add_i64("centerHz", t.center_hz)
        .add_i64("lowHz", t.low_hz)
        .add_i64("highHz", t.high_hz)
        .add_string("mode", plain_text(t.mode, kMostPlainName))
        .add_raw("confidence", level(t.confidence))
        .add_raw("noSpeechProb", level(t.no_speech_prob));
    if (const auto talkgroup = talkgroup_of(t)) {
        o.add_u64("talkgroup", *talkgroup);
    }
    if (alias) {
        o.add_string("alias", *alias);
    }
    o.add_raw("startNs", decimal(at.start_ns))
        .add_raw("endNs", decimal(at.end_ns))
        .add_u64("droppedBefore", t.dropped_before);
    if (!t.fields.empty()) {
        o.add_raw("fields", fields_json(t.fields));
    }
    return event("transcript", o);
}

}  // namespace revenant::gateway
