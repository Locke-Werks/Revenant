// What becomes a burst, and what is pinned to one: detections, receivers,
// transcripts and decoded messages turned into models/burst_timeline.h's
// observations and attachments.
//
// Qt-free, because two programs keep the list: models/burst_timeline_model.cpp
// for the desktop's window and tools/gateway/parts/bursts for a paired client.
// The caller owns the clock and says when; nothing here reads one.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/rpc/types.h"
#include "models/burst_timeline.h"
#include "models/decoded_log.h"

namespace revenant::ui {

// Receivers share the observation key space with detector tracks, so they are
// kept in the top half where no detector id will reach.
inline constexpr std::uint64_t kBurstReceiverSource = 1ULL << 63;

// The decoded fields a burst is labelled with: who and on what, never the
// payload. Every key here is one a decoder in core/rpc/decoders.h publishes.
inline constexpr std::array<std::string_view, 15> kBurstIdKeys{
    "talkgroup", "source",   "source_address", "destination", "destination_address",
    "callsign",  "my",       "ur",             "rpt1",        "rpt2",
    "mmsi",      "address",  "nac",            "pi",          "unit",
};

// As "key=value".
[[nodiscard]] inline std::vector<std::string> burst_ids_of(const std::vector<rpc::DecodedField>& fields)
{
    std::vector<std::string> out;
    for (const rpc::DecodedField& field : fields) {
        if (std::find(kBurstIdKeys.begin(), kBurstIdKeys.end(), field.key) == kBurstIdKeys.end()) {
            continue;
        }
        out.push_back(field.key + "=" + field_value_text(field.key, field.value));
    }
    return out;
}

// A receiver somebody else opened, a plugin's for a voice call say, which is a
// transmission for as long as it is open.
struct BurstReceiver {
    std::uint64_t key = 0;
    std::int64_t hz = 0;
    std::int64_t bandwidth_hz = 0;
    std::string mode;
};

class BurstFeed {
public:
    explicit BurstFeed(BurstConfig config = {}) : timeline_(config) {}

    [[nodiscard]] const BurstTimeline& timeline() const { return timeline_; }

    // Empties the list. What is on the air comes back with its next detection,
    // from there on.
    void clear() { timeline_.clear(); }

    // A new engine, source or centre starts the detector and its sample count
    // again, so the per-track marks from the last one would hold every track
    // back. The list stays.
    void forget_tracks() { track_seen_.clear(); }

    // Closes what is on the air, for a caller that knows the next detections
    // are a new detector's, whose ids start again at the ones in use.
    void close_open() { timeline_.close_open(); }

    // The source was at `sample` at `now_ns`; what the sample indices of
    // detections and transcripts are timed against until the next call.
    void anchor(std::uint64_t sample, double rate, std::int64_t now_ns)
    {
        anchor_sample_ = sample;
        rate_ = rate;
        anchor_ns_ = now_ns;
    }

    void detections(const std::vector<rpc::Detection>& list)
    {
        if (rate_ <= 0.0) {
            return;
        }
        for (const rpc::Detection& d : list) {
            if (d.last_detected == 0) {
                continue;
            }
            auto [it, fresh] = track_seen_.try_emplace(d.id, d.first_seen);
            if (!fresh && it->second >= d.last_detected) {
                continue;
            }
            BurstObservation obs;
            obs.source = d.id;
            obs.center_hz = d.center_hz;
            obs.bandwidth_hz = d.bandwidth_hz;
            obs.start_ns = sample_to_ns(std::max(d.first_seen, it->second));
            obs.end_ns = sample_to_ns(d.last_detected);
            obs.snr_db = d.snr_2500_db;
            if (d.label.kind != rpc::LabelKind::Unknown) {
                obs.mode = d.label.name;
            }
            it->second = d.last_detected;
            timeline_.observe(obs);
        }
        // Ids are never reused by one detector, so a long session would
        // otherwise keep every one.
        if (track_seen_.size() > 8192) {
            track_seen_.clear();
        }
    }

    // One that is open now and was `since_ns`, the caller's last look.
    void receiver(const BurstReceiver& r, std::int64_t since_ns, std::int64_t now_ns)
    {
        BurstObservation obs;
        obs.source = kBurstReceiverSource | r.key;
        obs.center_hz = r.hz;
        obs.bandwidth_hz = r.bandwidth_hz;
        obs.start_ns = since_ns;
        obs.end_ns = now_ns;
        obs.mode = r.mode;
        obs.snr_db = 0.0;
        timeline_.observe(obs);
    }

    void transcript(const rpc::Transcript& t, std::int64_t now_ns)
    {
        vrx_hz_[t.vrx] = t.center_hz;
        BurstAttachment att;
        att.kind = BurstAttachmentKind::Transcript;
        att.hz = t.center_hz;
        if (rate_ > 0.0 && t.source_end > 0) {
            att.start_ns = sample_to_ns(t.source_start);
            att.end_ns = sample_to_ns(t.source_end);
        } else {
            att.start_ns = now_ns - static_cast<std::int64_t>(t.latency_ms * 1e6);
            att.end_ns = att.start_ns;
        }
        att.origin = t.mode;
        att.text = t.text;
        att.ids = burst_ids_of(t.fields);
        timeline_.attach(std::move(att), now_ns);
    }

    // `hz` is where the message's receiver is, 0 when it has gone: then it is
    // where a transcript last had it, and with none the message is left out.
    void decoded(const rpc::DecodedMessage& m, std::int64_t hz, std::int64_t arrived_ns,
                 std::int64_t now_ns)
    {
        if (hz == 0) {
            const auto known = vrx_hz_.find(m.vrx);
            if (known == vrx_hz_.end()) {
                return;
            }
            hz = known->second;
        }
        BurstAttachment att;
        att.kind = BurstAttachmentKind::Decoded;
        att.hz = hz;
        // Stamped when it completed; its own span says how long it took.
        att.end_ns = arrived_ns;
        att.start_ns = att.end_ns;
        if (m.sample_rate > 0 && m.end_sample > m.start_sample) {
            att.start_ns -= static_cast<std::int64_t>(static_cast<double>(m.end_sample - m.start_sample) /
                                                      static_cast<double>(m.sample_rate) * 1e9);
        }
        att.origin = m.decoder;
        att.text = m.text.empty() ? m.decoder + " " + m.kind : m.decoder + ": " + m.text;
        att.ids = burst_ids_of(m.fields);
        timeline_.attach(std::move(att), now_ns);
    }

    void tick(std::int64_t now_ns) { timeline_.tick(now_ns); }

private:
    [[nodiscard]] std::int64_t sample_to_ns(std::uint64_t sample) const
    {
        const double back = (static_cast<double>(anchor_sample_) - static_cast<double>(sample)) / rate_;
        return anchor_ns_ - static_cast<std::int64_t>(back * 1e9);
    }

    BurstTimeline timeline_;

    std::uint64_t anchor_sample_ = 0;
    std::int64_t anchor_ns_ = 0;
    double rate_ = 0.0;

    // Per detector track, the last_detected sample already folded in.
    std::unordered_map<std::uint64_t, std::uint64_t> track_seen_;

    // Receiver ids to where they were last heard, from transcripts, for a
    // decoded message whose receiver has gone.
    std::unordered_map<std::uint64_t, std::int64_t> vrx_hz_;
};

}  // namespace revenant::ui
