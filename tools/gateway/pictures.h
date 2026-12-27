// The two spectrum views of one client: rows cut from the engine's frames at the
// width the client draws, and the rows before them for `history`.
//
// Levels go out as measured. Colour, contrast, smoothing and scale are the
// client's work, so nothing here knows about any of them.
//
// During a replay the engine sends the frames of both, the band now and the band
// then. The views show the replay alone, and what is live is only kept, so that
// `history` can fill the picture again afterwards.
//
// Belongs to the gateway's loop.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "tools/gateway/frames.h"
#include "tools/gateway/out_queue.h"
#include "tools/webgate/spectrum_reducer.h"

namespace revenant::gateway {

// What is kept for `history` at most, whatever the size of a row. A thousand
// rows of 16384 bins fit in half of it.
inline constexpr std::size_t kHistoryBytes = 32 * 1024 * 1024;

inline constexpr std::uint8_t kMainView = 0;
inline constexpr std::uint8_t kLensView = 1;
[[nodiscard]] std::optional<std::uint8_t> view_from(std::string_view name);

// The engine's bins begin half a channel below the band and end half a channel
// short of its top. What it measures below the band is the band's own top, seen
// one sample rate lower. How many bins that is, which belong after the last one.
[[nodiscard]] std::size_t bins_below_band(const rpc::SpectrumGeometry& geometry,
                                          std::size_t bins);

// The same for the detector, which reads those bins: a signal found below the
// band gets the frequency it is received at.
void place_in_band(rpc::DetectionList& list, std::int64_t source_center_hz,
                   std::int64_t source_rate_hz);

// One row of a view: the greatest bin under each pixel, and in the trace the
// mean power. 0 is a pixel outside the bins; the rest use 1 to 255.
[[nodiscard]] SpectrumRow make_row(std::span<const float> power_db, double first_bin_hz,
                                   double bin_hz, const webgate::View& view, bool with_trace);

// The receiver's frame as a row. source_center_hz is what the frame's bins are
// counted from.
[[nodiscard]] PassbandRow make_passband(std::uint32_t vrx, const rpc::PassbandFrame& frame,
                                        std::int64_t source_center_hz, bool raw, bool audio);

class Views {
public:
    using Clock = std::chrono::steady_clock;

    struct View {
        webgate::View at;
        double max_rate = 60.0;
    };

    void set(std::uint8_t view, const View& wanted);
    void off(std::uint8_t view);
    void all_off();
    [[nodiscard]] const std::optional<View>& view(std::uint8_t view) const
    {
        return views_[view].wanted;
    }
    [[nodiscard]] bool any() const;

    // One engine frame: kept for history, and a row for each view that is due.
    // rate is the most rows a second the line carries now.
    void take(const rpc::SpectrumFrame& frame, std::int64_t source_center_hz, std::int64_t time_ns,
              Clock::time_point now, double rate, OutQueue& out);

    // The last rows again at this view's place and width, oldest last: of the
    // replay while one is shown, else of what was live. Returns how many there
    // were.
    std::uint32_t history(std::uint8_t view, std::uint32_t rows, OutQueue& out);
    // For a new source, whose past is not this one's.
    void forget_history();

private:
    struct Shown {
        std::optional<View> wanted;
        std::uint32_t sequence = 0;
        // When the next row is due.
        Clock::time_point due{};
    };
    struct Past {
        std::int64_t time_ns = 0;
        double first_bin_hz = 0.0;
        double bin_hz = 0.0;
        float zero_db = 0.0F;
        float step_db = 1.0F;
        std::vector<std::uint8_t> bins;
    };
    // One stream of frames, live or replay.
    struct Stream {
        std::deque<Past> past;
        Clock::time_point due{};
    };

    // Whether the frame is of the stream the views show.
    [[nodiscard]] bool follow(bool replay, Clock::time_point now);
    void drop_oldest(Stream& stream);

    std::array<Shown, 2> views_;
    std::array<Stream, 2> streams_;  // live, then replay
    std::size_t past_bytes_ = 0;
    bool replaying_ = false;
    // Live frames since the last one of the replay, and when that was.
    int live_since_ = 0;
    Clock::time_point replay_at_{};
};

}  // namespace revenant::gateway
