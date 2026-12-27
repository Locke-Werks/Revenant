// The events and the larger replies, from plain values to JSON.
//
// Pure functions, so the published examples in tests/gateway/fixtures are made
// by the same code that answers a client and cannot drift from it.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway {

[[nodiscard]] std::string json_list(const std::vector<std::string>& items);
// The same of JSON strings.
[[nodiscard]] std::string strings(const std::vector<std::string>& values);
// A number with two decimals: levels and confidences, whose further digits are
// noise and would make every event look like a change.
[[nodiscard]] std::string level(double value);

// ---- Session ----------------------------------------------------------------------

[[nodiscard]] std::string bye_event(std::string_view reason);
[[nodiscard]] std::string ping_event();
// state: held, inUse, lost. holder and since are left out when empty.
[[nodiscard]] std::string lease_event(std::string_view state, std::string_view holder = {},
                                      std::string_view since = {});
// state: starting, up, down.
[[nodiscard]] std::string engine_event(std::string_view state, std::string_view detail = {},
                                       std::string_view exit_reason = {});

struct EngineSummary {
    bool running = false;
    bool started_by_gateway = false;
    bool startable = false;
    std::optional<rpc::EngineInfo> info;
};
[[nodiscard]] std::string engine_info_json(const EngineSummary& engine);

// ---- Radio --------------------------------------------------------------------------

struct ListedSource {
    rpc::SourceDescriptor source;
    std::uint32_t index = 0;
    std::string label;
    // What this radio was last left at, by this client or else the desktop.
    std::string saved_uri;
};
[[nodiscard]] std::string sources_json(const std::vector<ListedSource>& sources);

struct SourceState {
    bool open = false;
    std::string uri;
    std::string name;
    std::string backend;
    std::int64_t center_hz = 0;
    std::uint32_t rate_hz = 0;
    bool can_retune = false;
    std::int64_t low_hz = 0;
    std::int64_t high_hz = 0;
    bool live = false;
    bool running = false;
    std::uint64_t epoch = 0;
    double pace = 0.0;
    bool loop = false;
    double realtime_factor = 0.0;
    std::vector<rpc::GainStage> gains;
    std::string native_format;
    std::uint64_t length_samples = 0;
};
// Whether an address asks for the file to start over, by the words the engine
// takes for yes.
[[nodiscard]] bool asks_for_loop(std::string_view uri);
[[nodiscard]] JsonObject source_fields(const SourceState& source);
[[nodiscard]] std::string source_event(const SourceState& source);
// frames_dropped: spectrum frames the engine did not send because the gateway was
// behind. Nothing before a spectrum was watched.
[[nodiscard]] std::string source_stats_event(
    const rpc::SourceStats& stats, bool spur_on, std::optional<double> peak_dbfs,
    std::optional<std::uint64_t> frames_dropped = std::nullopt);

// ---- Receivers ------------------------------------------------------------------------

struct Mix {
    double gain_db = 0.0;
    bool muted = false;
    bool solo = false;
    bool spatial = false;
    friend bool operator==(const Mix&, const Mix&) = default;
};

struct Receiver {
    std::uint32_t vrx = 0;
    std::uint32_t n = 0;
    std::int64_t hz = 0;
    rpc::VrxParams params;
    rpc::VrxPlacement placement;
    std::uint32_t demod_rate = 0;
    std::uint32_t audio_rate = 0;
    rpc::TranscribeChoice transcribe = rpc::TranscribeChoice::Auto;
    bool transcribing = false;
    std::vector<std::string> decoders;
    bool aft = false;
    bool auto_filter = false;
    Mix mix;
    std::string opened_by = "client";
};

// The furthest either edge may be from the centre, in one channel of the
// engine's grid.
[[nodiscard]] std::int64_t edge_limit(const rpc::VrxPlacement& placement);
// The edges asked for, with a width alone spread the way the mode does it.
struct Edges {
    std::int64_t low = 0;
    std::int64_t high = 0;
};
[[nodiscard]] Edges asked_edges(const rpc::VrxParams& params, const rpc::VrxPlacement& placement);

[[nodiscard]] JsonObject receiver_fields(const Receiver& receiver);
[[nodiscard]] std::string receiver_event(const Receiver& receiver);
[[nodiscard]] std::string receiver_removed_event(std::uint32_t vrx, std::int64_t hz,
                                                 std::string_view cause, std::string_view reason);
// Each fault is left out when it is empty.
[[nodiscard]] std::string receiver_status_event(std::uint32_t vrx, std::string_view audio_error,
                                                std::string_view decoder = {},
                                                std::string_view decoder_error = {});

struct MeterItem {
    std::uint32_t vrx = 0;
    double level_dbfs = 0.0;
    bool squelch_open = false;
    std::uint64_t dropped = 0;
};
[[nodiscard]] std::string meter_event(const std::vector<MeterItem>& items);

struct MixItem {
    std::uint32_t vrx = 0;
    Mix mix;
};
[[nodiscard]] JsonObject mix_fields(const std::vector<MixItem>& items, double voice_gain_db);
[[nodiscard]] std::string mix_event(const std::vector<MixItem>& items, double voice_gain_db);

[[nodiscard]] std::string passband_info_event(std::uint32_t vrx, const rpc::PassbandFrame& frame,
                                              bool with_symbols = false);

// The strongest `most` tracks, `keep` deciding which are of interest. to_ns
// turns a sample index into Unix nanoseconds.
[[nodiscard]] std::string detections_event(const rpc::DetectionList& list, std::size_t most,
                                           const std::function<bool(const rpc::Detection&)>& keep,
                                           const std::function<std::int64_t(std::uint64_t)>& to_ns);
[[nodiscard]] std::string detections_error_event(std::string_view error);

// ---- Settings ----------------------------------------------------------------------------

struct SettingItem {
    std::string name;
    std::string value;  // JSON
    bool from_client = false;
    bool needs_restart = false;
};
[[nodiscard]] std::string settings_event(const std::vector<SettingItem>& items);
// The desktop's colour themes, 256 colours each as hexadecimal, or empty text
// when nothing asks for them.
[[nodiscard]] std::string themes_json(bool black);
[[nodiscard]] std::string setting_reply(const SettingItem& item);

}  // namespace revenant::gateway
