// One signal decoder plugin, running for one receiver.
//
// WHO WAITS FOR WHOM. The radio waits for nobody. Three threads meet here and
// none of them can be held up by the plugin:
//
//   the wideband tap's worker calls feed(), which copies a chunk into a
//   bounded queue or counts it as dropped;
//   the receiver's audio thread calls mix(), which copies out of the audio
//   already decoded;
//   the RPC loop starts, stops, steers and reads a snapshot.
//
// The plugin has a thread of its own, on which every call to it is made,
// opening and closing included. Stopping only asks: a plugin that is slow to
// come back finishes on its own time, and whoever holds the run decides when
// to wait for it.

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "core/decode/signal_decoder_plugin.h"
#include "core/engine/wideband_tap.h"
#include "core/rpc/signal_audio.h"
#include "core/rpc/types.h"

namespace revenant::rpc {

// How much of the signal may wait for the plugin before blocks are dropped.
inline constexpr double kSignalQueueSeconds = 1.0;

// The longest block a plugin is given, in frames.
inline constexpr std::uint32_t kSignalMaxBlockFrames = 16384;

class SignalDecoderRun {
public:
    struct Config {
        // Outlives every run made from it, on ServerOptions::vocoders's terms.
        const decode::SignalDecoderSet* set = nullptr;
        decode::SignalDecoderInfo info;
        decode::SignalDecoderRate rate;

        // Absolute, zero when the source does not know it.
        std::int64_t center_hz = 0;

        // The rate the receiver's own audio runs at.
        std::uint32_t audio_rate = 0;
    };

    explicit SignalDecoderRun(Config config);

    // Waits for the plugin to come back from whatever call it is in.
    ~SignalDecoderRun();
    SignalDecoderRun(const SignalDecoderRun&) = delete;
    SignalDecoderRun& operator=(const SignalDecoderRun&) = delete;

    // The tap's worker. Never blocks on the plugin.
    void feed(const engine::WidebandChunk& chunk);

    // The receiver's audio thread. SignalAudioMixer::mix, or the receiver's
    // own audio untouched when the chunk is not at Config::audio_rate.
    bool mix(std::span<const float> own, std::uint32_t channels, std::uint32_t rate, bool open,
             std::vector<float>& out);

    // The decoder cannot run where the receiver is now, and `why` is the
    // operator's sentence for it. Empty lets it run again, from a retune.
    void set_blocked(std::string why);

    // False when the id is not in the list the plugin last gave.
    [[nodiscard]] bool select(std::uint32_t program);

    void request_stop();

    // The thread has made its last call to the plugin.
    [[nodiscard]] bool finished() const { return finished_.load(std::memory_order_acquire); }

    // The last chunk mixed still had the decoder's audio to come.
    [[nodiscard]] bool audible() const { return mixer_.audible(); }

    // `fault` is set, and `on` false, when it ended by itself.
    [[nodiscard]] SignalDecoderStatus status() const;

    [[nodiscard]] const decode::SignalDecoderInfo& info() const { return config_.info; }

private:
    struct Block {
        std::vector<float> iq;
        std::uint64_t first = 0;
        std::uint64_t lost = 0;
        std::int64_t center = 0;
        bool retune = false;
    };

    void run();
    [[nodiscard]] Status decode_one(decode::SignalDecoder& decoder, const Block& block);
    [[nodiscard]] Status refresh(decode::SignalDecoder& decoder);
    void fail_with(std::string why);

    const Config config_;
    SignalAudioMixer mixer_;

    // feed()'s, the tap's worker alone.
    std::uint64_t base_ = 0;
    std::uint64_t next_ = 0;
    std::int64_t center_ = 0;
    bool started_ = false;
    bool retune_owed_ = false;

    std::atomic<bool> finished_{false};
    std::atomic<std::uint64_t> dropped_{0};

    mutable std::mutex lock_;
    std::condition_variable wake_;
    std::deque<Block> queue_;
    std::vector<std::vector<float>> spare_;
    std::size_t queued_frames_ = 0;
    std::optional<std::uint32_t> wanted_;
    std::string blocked_;
    bool block_changed_ = false;
    bool resumed_ = false;
    bool stopping_ = false;
    SignalDecoderStatus status_;

    // The decoder thread's.
    std::vector<float> pcm_;
    bool had_audio_ = false;
    std::optional<std::uint32_t> program_revision_;
    std::optional<std::uint32_t> text_revision_;

    // Last, so everything above exists before the thread does.
    std::thread thread_;
};

}  // namespace revenant::rpc
