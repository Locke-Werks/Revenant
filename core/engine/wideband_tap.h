// The wideband tap: the source's own stream, on the host, for a decoder whose
// signal is wider than any receiver delivers.
//
// WHY THIS EXISTS. Every receiver reads one coarse channel of the polyphase
// channelizer, and a channel is roughly the source rate over M times two: 75
// kS/s at M = 64 on a 2.4 MS/s source. A decoder's raw tap is further capped
// at core/rpc/decoders.h's kRawTapRateCap, 192000 S/s. DAB at 1.536 MHz, GNSS
// C/A at 1.023 Mchip/s, HRPT at 665.4 kbit/s and DVB-S do not fit in either,
// and no amount of widening one channel fixes that: the channelizer is the
// wrong place to get them from. They need the samples before the channelizer.
//
// WHERE IT READS. The engine already hands every SourceBlock to two host
// consumers before and after the graph, the capture writer and the time-shift
// buffer, both on the source's delivery thread. The tap is a third on the same
// chain. It does on that thread exactly what the writer does: copies the
// packed bytes into a ring and returns. The bytes stay in the source's native
// format, so an RTL-SDR's cu8 crosses as two bytes a sample and is widened
// on the tap's own thread; core/source/source.h has why converting on the
// delivery thread is the cost the architecture exists to avoid.
//
// WHAT IT DELIVERS. On its own worker thread: the samples widened to float
// with core/dsp/convert.h's scalar twins (the same numbers the GPU kernels
// produce), mixed by -offset so the requested frequency sits at DC, lowpass
// filtered and decimated by an integer to the requested rate, and handed to a
// sink as interleaved I/Q. A decimation of one skips the filter and the mix
// alone runs; an offset of zero skips the mix.
//
// WHAT A SLOW CONSUMER COSTS. Itself, and only itself. The producer side is
// write_or_drop: a full ring loses the newest bytes and counts them, the
// next chunk carries dropped_before, and nothing upstream waits. The radio
// never drops a sample because a wideband decoder fell behind.
//
// The filter is the one core/dsp/vrx_reference.h already designs for audio
// decimation, a Kaiser-windowed sinc normalised to unit gain at DC: Oppenheim
// and Schafer section 7.5.3, and Crochiere and Rabiner chapter 2 for the
// integer decimator and its alias bound.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "core/dsp/types.h"
#include "core/engine/spsc_ring.h"
#include "core/error.h"
#include "core/source/source.h"

namespace revenant::engine {

using WidebandTapId = std::uint64_t;

struct WidebandTapConfig {
    // Where the wanted signal sits, relative to the source's tuned centre.
    // Mixed to DC before decimation.
    dsp::Hertz offset = 0;

    // The rate delivered. Must divide the source rate exactly; the integer
    // decimator has no fractional phase on purpose (see the header). Zero
    // takes the source rate.
    dsp::SampleRate output_rate = 0;

    // The whole-number decimation stated directly, for a consumer that can
    // take a rate that is not a whole number of hertz. output_rate must then
    // be zero. The band from minus to plus 0.45 of the output rate is flat and
    // free of aliases, which is wider than output_rate's filter gives: that one
    // is already 6 dB down at 0.45. Past a decimation of about 80 the filter is
    // at its longest and the slope starts to reach in. Zero leaves the choice
    // to output_rate.
    std::uint32_t decimation = 0;

    // How much of the stream the ring holds before it starts dropping, in
    // seconds at the source rate.
    double ring_seconds = 0.5;
};

struct WidebandChunk {
    // Index of the first output frame, in output samples from the tap's
    // start. Advances by frames() per chunk plus any loss.
    dsp::SampleIndex start = 0;

    // Rounded to the nearest whole number when the decimation does not divide
    // the source rate. The exact rate is the source rate over decimation.
    dsp::SampleRate rate = 0;
    std::uint32_t decimation = 1;

    // Absolute frequency at DC in this chunk: the source centre at the time
    // plus the tap's offset. Zero when the source block said nothing about
    // its centre and none was known.
    dsp::Hertz center = 0;

    // Interleaved I then Q.
    std::span<const float> iq;

    // Output frames lost immediately before this chunk because the ring was
    // full. start already accounts for them.
    std::uint64_t dropped_before = 0;

    // The first chunk at an offset set_offset() asked for. Nothing filtered at
    // the old offset is in it or in any chunk after it.
    bool retuned = false;

    [[nodiscard]] std::uint64_t frames() const { return iq.size() / 2; }
};

using WidebandSink = std::function<Status(const WidebandChunk&)>;

class WidebandTap {
public:
    // Validates the rates and designs the filter. The worker starts here.
    [[nodiscard]] static Expected<std::unique_ptr<WidebandTap>> create(
        const WidebandTapConfig& config, dsp::SampleRate source_rate,
        source::SampleFormat format, WidebandSink sink);

    ~WidebandTap();
    WidebandTap(const WidebandTap&) = delete;
    WidebandTap& operator=(const WidebandTap&) = delete;
    WidebandTap(WidebandTap&&) = delete;
    WidebandTap& operator=(WidebandTap&&) = delete;

    // The delivery thread. Never blocks, never fails the stream. A block in a
    // format other than the one the tap was built for stops this tap and is
    // reported by error().
    void push(const source::SourceBlock& block, dsp::Hertz center) noexcept;

    // Moves the frequency that sits at DC. Any thread. The worker takes it up
    // at the start of its next pass, restarts the filter and the mixer, and
    // marks the next chunk retuned. The offset already in use does nothing.
    //
    // Not checked here, because there is nobody to tell: ask check_offset()
    // first, as Engine::retune_wideband_tap does.
    void set_offset(dsp::Hertz offset) noexcept;

    // Whether an offset lies inside the span of a source at this rate.
    [[nodiscard]] static Status check_offset(dsp::Hertz offset, dsp::SampleRate source_rate);

    // Joins the worker. Idempotent. Returns the first error the sink or the
    // tap itself raised, if any.
    Status stop();

    [[nodiscard]] dsp::SampleRate source_rate() const { return source_rate_; }

    // Rounded as WidebandChunk::rate is.
    [[nodiscard]] dsp::SampleRate output_rate() const { return output_rate_; }
    [[nodiscard]] std::uint32_t decimation() const { return decimation_; }
    [[nodiscard]] std::size_t filter_taps() const { return taps_.size(); }
    [[nodiscard]] std::uint64_t dropped_source_samples() const {
        return dropped_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool failed() const { return failed_.load(std::memory_order_acquire); }

private:
    WidebandTap() = default;
    void run();
    void process(std::span<const std::byte> packed, std::size_t samples);

    // Points the mixer at an offset, from phase zero. The worker's, and
    // create()'s before there is a worker.
    void aim(dsp::Hertz offset);

    dsp::SampleRate source_rate_ = 0;
    dsp::SampleRate output_rate_ = 0;
    std::uint32_t decimation_ = 1;
    source::SampleFormat format_ = source::SampleFormat::Cf32;
    std::size_t bytes_per_sample_ = 0;
    WidebandSink sink_;

    std::unique_ptr<SpscRing<std::byte>> ring_;
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> pending_drop_{0};
    std::atomic<dsp::Hertz> center_{0};
    std::atomic<dsp::Hertz> wanted_offset_{0};

    // Worker state.
    dsp::Hertz offset_ = 0;
    bool retune_unreported_ = false;  // a pass can end with no chunk to mark
    std::vector<float> taps_;
    std::vector<float> history_;  // 2 * taps_.size(), interleaved, circular
    std::size_t history_pos_ = 0;
    std::uint32_t phase_ = 0;  // input samples since the last output
    double nco_re_ = 1.0;
    double nco_im_ = 0.0;
    double step_re_ = 1.0;
    double step_im_ = 0.0;
    std::uint32_t since_renorm_ = 0;
    dsp::SampleIndex out_index_ = 0;
    std::vector<std::byte> scratch_;
    std::vector<float> out_;

    std::thread worker_;
    std::mutex wake_lock_;
    std::condition_variable wake_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> failed_{false};
    Status error_;
};

}  // namespace revenant::engine
