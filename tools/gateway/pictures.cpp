#include "tools/gateway/pictures.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "tools/gateway/commands.h"

namespace revenant::gateway {

namespace {

constexpr float kNothing = -std::numeric_limits<float>::infinity();
// Rows kept a second. The client asks for at most this many of them.
constexpr double kHistoryRate = 60.0;
// A replay is over after this many live frames without one of its own, or this
// long. Both streams come at the same rate, and a short stall is not the end.
constexpr int kLiveAgain = 8;
constexpr auto kReplayGone = std::chrono::milliseconds(500);
// A replay that goes back further than this was moved. Less is the engine's own
// inexactness, which is about a block.
constexpr std::int64_t kMovedBackNs = 1'000'000'000;

struct Range {
    float low = std::numeric_limits<float>::infinity();
    float high = kNothing;

    void widen(std::span<const float> values)
    {
        for (const float v : values) {
            if (std::isfinite(v)) {
                low = std::min(low, v);
                high = std::max(high, v);
            }
        }
    }
    [[nodiscard]] bool any() const { return high >= low; }
};

// `least` is the byte the lowest level gets: 1 where 0 means no signal.
void quantise(std::span<const float> db, const Range& range, std::uint8_t least, float& zero,
              float& step, std::span<std::uint8_t> out)
{
    zero = range.any() ? range.low : 0.0F;
    step = 1.0F;
    if (range.any() && range.high > range.low) {
        step = (range.high - range.low) / static_cast<float>(255 - least);
    }
    for (std::size_t i = 0; i < db.size(); ++i) {
        const float at = std::isfinite(db[i]) ? std::round((db[i] - zero) / step) : 0.0F;
        out[i] = static_cast<std::uint8_t>(
            std::clamp(at + static_cast<float>(least), static_cast<float>(least), 255.0F));
    }
    zero -= static_cast<float>(least) * step;
}

// The mean power under each pixel, over the bins the reducer took the peak of.
// A pixel narrower than a bin has one bin, whose mean is its peak.
[[nodiscard]] std::vector<float> mean_columns(std::span<const float> power_db, double first_bin_hz,
                                              double bin_hz, const webgate::ReducedColumns& peaks)
{
    std::vector<float> out = peaks.db;
    const webgate::View& view = peaks.view;
    const double px_bins = view.span_hz / static_cast<double>(view.width_px) / bin_hz;
    if (px_bins <= 1.0) {
        return out;
    }
    std::vector<float> power(peaks.bin_count);
    for (std::size_t i = 0; i < power.size(); ++i) {
        const float db = power_db[peaks.first_bin + i];
        power[i] = std::isfinite(db) ? std::exp(db * 0.230258509F) : 0.0F;
    }
    const double base = (view.center_hz - first_bin_hz - view.span_hz / 2.0) / bin_hz + 0.5 -
                        static_cast<double>(peaks.first_bin);
    const auto last = static_cast<double>(power.size());
    for (std::uint32_t i = peaks.first_valid; i < peaks.end_valid; ++i) {
        const double from = std::clamp(base + px_bins * i, 0.0, last);
        const double to = std::clamp(base + px_bins * (i + 1.0), 0.0, last);
        const auto low = static_cast<std::size_t>(from + 1e-9);
        const auto high = std::min(static_cast<std::size_t>(std::ceil(to - 1e-9)), power.size());
        double sum = 0.0;
        for (std::size_t b = low; b < high; ++b) {
            sum += static_cast<double>(power[b]);
        }
        if (high > low && sum > 0.0) {
            out[i] =
                static_cast<float>(10.0 * std::log10(sum / static_cast<double>(high - low)));
        }
    }
    return out;
}

}  // namespace

std::optional<std::uint8_t> view_from(std::string_view name)
{
    return name == "main"   ? std::optional(kMainView)
           : name == "lens" ? std::optional(kLensView)
                            : std::nullopt;
}

std::size_t bins_below_band(const rpc::SpectrumGeometry& geometry, std::size_t bins)
{
    // The bins cover the sample rate exactly.
    const double below = -geometry.bin_zero.hertz() / geometry.bin_width.hertz() -
                         static_cast<double>(bins) / 2.0;
    // More than half would be another layout than the engine's.
    if (!(below >= 0.5) || below > static_cast<double>(bins) / 2.0) {
        return 0;
    }
    return static_cast<std::size_t>(std::llround(below));
}

void place_in_band(rpc::DetectionList& list, std::int64_t source_center_hz,
                   std::int64_t source_rate_hz)
{
    const std::int64_t bottom = source_center_hz - source_rate_hz / 2;
    for (rpc::Detection& d : list.detections) {
        if (d.center_hz < bottom) {
            d.center_hz += source_rate_hz;
        }
    }
    std::ranges::stable_sort(list.detections, {}, &rpc::Detection::center_hz);
}

SpectrumRow make_row(std::span<const float> power_db, double first_bin_hz, double bin_hz,
                     const webgate::View& view, bool with_trace)
{
    const webgate::ReducedColumns peaks =
        webgate::reduce_columns(power_db, first_bin_hz, bin_hz, view);
    SpectrumRow row;
    row.left_hz = view.center_hz - view.span_hz / 2.0;
    row.span_hz = view.span_hz;
    row.px.assign(peaks.db.size(), 0);
    if (with_trace) {
        row.trace.assign(peaks.db.size(), 0);
    }
    if (peaks.end_valid <= peaks.first_valid) {
        return row;
    }
    const std::size_t from = peaks.first_valid;
    const std::size_t count = peaks.end_valid - peaks.first_valid;
    const auto put = [&](const std::vector<float>& db, float& zero, float& step,
                         std::vector<std::uint8_t>& out) {
        const auto part = std::span(db).subspan(from, count);
        Range range;
        range.widen(part);
        quantise(part, range, 1, zero, step, std::span(out).subspan(from, count));
    };
    put(peaks.db, row.zero_db, row.step_db, row.px);
    if (with_trace) {
        put(mean_columns(power_db, first_bin_hz, bin_hz, peaks), row.trace_zero_db,
            row.trace_step_db, row.trace);
    }
    return row;
}

PassbandRow make_passband(std::uint32_t vrx, const rpc::PassbandFrame& frame,
                          std::int64_t source_center_hz, bool raw, bool audio)
{
    PassbandRow row;
    row.vrx = vrx;
    row.first_bin_hz =
        static_cast<double>(source_center_hz) + frame.geometry.bin_zero.hertz();
    row.bin_hz = frame.geometry.bin_width.hertz();
    // One scale for both, so the client can lay the one over the other.
    raw = raw && frame.raw_power_db.size() == frame.power_db.size();
    Range range;
    range.widen(frame.power_db);
    if (raw) {
        range.widen(frame.raw_power_db);
        row.raw_bins.resize(frame.raw_power_db.size());
        quantise(frame.raw_power_db, range, 0, row.zero_db, row.step_db, row.raw_bins);
    }
    row.bins.resize(frame.power_db.size());
    quantise(frame.power_db, range, 0, row.zero_db, row.step_db, row.bins);
    if (audio) {
        Range heard;
        heard.widen(frame.audio_power_db);
        row.audio_bins.resize(frame.audio_power_db.size());
        quantise(frame.audio_power_db, heard, 0, row.audio_zero_db, row.audio_step_db,
                 row.audio_bins);
    }
    return row;
}

// ---- Views -----------------------------------------------------------------------

void Views::set(std::uint8_t view, const View& wanted)
{
    views_[view].wanted = wanted;
    views_[view].due = {};
}

void Views::off(std::uint8_t view)
{
    views_[view].wanted.reset();
}

void Views::all_off()
{
    off(kMainView);
    off(kLensView);
}

bool Views::any() const
{
    return views_[kMainView].wanted || views_[kLensView].wanted;
}

void Views::drop_oldest(Stream& stream)
{
    past_bytes_ -= stream.past.front().bins.size();
    stream.past.pop_front();
}

bool Views::follow(bool replay, Clock::time_point now)
{
    if (replay) {
        if (!std::exchange(replaying_, true)) {
            // What an earlier replay showed is not this one's past.
            while (!streams_[1].past.empty()) {
                drop_oldest(streams_[1]);
            }
        }
        live_since_ = 0;
        replay_at_ = now;
        return true;
    }
    if (replaying_ && (++live_since_ >= kLiveAgain || now - replay_at_ >= kReplayGone)) {
        replaying_ = false;
    }
    return !replaying_;
}

void Views::take(const rpc::SpectrumFrame& frame, std::int64_t source_center_hz,
                 std::int64_t time_ns, Clock::time_point now, double rate, OutQueue& out)
{
    const double bin_hz = frame.geometry.bin_width.hertz();
    if (frame.power_db.empty() || !(bin_hz > 0.0)) {
        return;
    }
    const std::size_t below = bins_below_band(frame.geometry, frame.power_db.size());
    const double first_bin_hz = static_cast<double>(source_center_hz) +
                                frame.geometry.bin_zero.hertz() +
                                static_cast<double>(below) * bin_hz;
    std::vector<float> moved;
    if (below != 0) {
        moved.resize(frame.power_db.size());
        std::ranges::rotate_copy(
            frame.power_db, frame.power_db.begin() + static_cast<std::ptrdiff_t>(below),
            moved.begin());
    }
    const std::span<const float> power_db =
        below != 0 ? std::span<const float>(moved) : std::span<const float>(frame.power_db);

    // Due by a clock that moves on by whole periods, so 60 a second out of an
    // engine making 73 is 60 and not 73 with every other one skipped.
    const auto due = [now](Clock::time_point& next, double wanted) {
        if (now < next) {
            return false;
        }
        const auto period = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / wanted));
        next = std::max(next + period, now - period);
        return true;
    };

    const bool shown_now = follow(frame.timeshift_replay, now);
    Stream& stream = streams_[frame.timeshift_replay ? 1 : 0];
    if (due(stream.due, kHistoryRate)) {
        while (frame.timeshift_replay && !stream.past.empty() &&
               stream.past.back().time_ns - time_ns > kMovedBackNs) {
            // Newer than what comes now, so no longer before it.
            past_bytes_ -= stream.past.back().bins.size();
            stream.past.pop_back();
        }
        Past past{.time_ns = time_ns,
                  .first_bin_hz = first_bin_hz,
                  .bin_hz = bin_hz,
                  .bins = std::vector<std::uint8_t>(power_db.size())};
        Range range;
        range.widen(power_db);
        quantise(power_db, range, 0, past.zero_db, past.step_db, past.bins);
        past_bytes_ += past.bins.size();
        stream.past.push_back(std::move(past));
        if (stream.past.size() > kMostHistoryRows) {
            drop_oldest(stream);
        }
        while (past_bytes_ > kHistoryBytes) {
            const bool more_live = streams_[0].past.size() >= streams_[1].past.size();
            drop_oldest(streams_[more_live ? 0 : 1]);
        }
    }
    if (!shown_now) {
        return;
    }

    for (std::uint8_t i = 0; i < views_.size(); ++i) {
        Shown& shown = views_[i];
        if (!shown.wanted || !due(shown.due, std::min(rate, shown.wanted->max_rate))) {
            continue;
        }
        SpectrumRow row =
            make_row(power_db, first_bin_hz, bin_hz, shown.wanted->at, true);
        row.view = i;
        row.flags = frame.timeshift_replay ? kRowReplay : 0;
        row.sequence = shown.sequence++;
        row.time_ns = time_ns;
        out.row(std::move(row));
    }
}

std::uint32_t Views::history(std::uint8_t view, std::uint32_t rows, OutQueue& out)
{
    Shown& shown = views_[view];
    if (!shown.wanted) {
        return 0;
    }
    const std::deque<Past>& kept = streams_[replaying_ ? 1 : 0].past;
    const std::size_t count = std::min<std::size_t>(rows, kept.size());
    std::vector<float> db;
    for (std::size_t i = 0; i < count; ++i) {
        const Past& past = kept[kept.size() - 1 - i];
        db.resize(past.bins.size());
        for (std::size_t b = 0; b < db.size(); ++b) {
            db[b] = past.zero_db + static_cast<float>(past.bins[b]) * past.step_db;
        }
        SpectrumRow row = make_row(db, past.first_bin_hz, past.bin_hz, shown.wanted->at, false);
        row.view = view;
        row.flags = static_cast<std::uint8_t>(kRowHistory | (replaying_ ? kRowReplay : 0));
        row.sequence = shown.sequence++;
        row.time_ns = past.time_ns;
        out.history(std::move(row));
    }
    return static_cast<std::uint32_t>(count);
}

void Views::forget_history()
{
    for (Stream& stream : streams_) {
        stream.past.clear();
    }
    past_bytes_ = 0;
}

}  // namespace revenant::gateway
