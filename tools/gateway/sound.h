// Every receiver's sound as the one stereo or mono stream a client plays.
//
// The mix is the desktop's own, ui/audio/audio_mix: gains, solo, FM stereo,
// spatial placement, the limiter and the drift trim are the same code, so a
// radio sounds the same through either. What is different here is the clock. No
// sound card asks for samples, so the caller does, one Opus packet's worth every
// 20 ms.
//
// Engine threads write into the rings; everything else belongs to the gateway's
// loop.

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "audio/audio_mix.h"
#include "core/error.h"
#include "core/rpc/types.h"
#include "tools/gateway/crypto.h"
#include "tools/gateway/events.h"
#include "tools/gateway/frames.h"

struct OpusEncoder;

namespace revenant::gateway {

inline constexpr std::uint32_t kSoundRate = 48'000;
inline constexpr std::size_t kSoundFrames = kSoundRate / 50;

// How much of a receiver is kept before it is first heard. Audio arrives in
// chunks of about 27 ms and is taken 20 ms at a time, so without a reserve the
// mix would run dry between two of them.
inline constexpr std::uint32_t kPrimeMillis = 80;

// Wide FM at this rate is the whole multiplex, which the mix decodes to stereo.
// The desktop asks for the same one.
inline constexpr std::uint32_t kMultiplexAudioRate = 171'000;

// 48 kHz Opus, 20 ms packets, 32 kbit/s mono or 64 stereo.
class SoundEncoder {
public:
    [[nodiscard]] static Expected<std::unique_ptr<SoundEncoder>> create(int channels);
    ~SoundEncoder();
    SoundEncoder(const SoundEncoder&) = delete;
    SoundEncoder& operator=(const SoundEncoder&) = delete;

    // kSoundFrames frames, interleaved.
    [[nodiscard]] Expected<Bytes> encode(const float* samples);
    [[nodiscard]] int channels() const { return channels_; }

private:
    SoundEncoder(OpusEncoder* encoder, int channels) : encoder_(encoder), channels_(channels) {}
    OpusEncoder* encoder_;
    int channels_;
};

class SoundMix {
public:
    using Ring = std::shared_ptr<ui::AudioRing>;

    explicit SoundMix(int channels);
    [[nodiscard]] int channels() const { return mix_.out_channels(); }

    // Gives a receiver a slot and a ring to write into. Nothing when every slot
    // is taken.
    [[nodiscard]] Ring add(std::uint32_t vrx);
    void remove(std::uint32_t vrx);

    struct Strip {
        Mix mix;
        rpc::Demod mode = rpc::Demod::Nfm;
        std::int64_t hz = 0;
    };
    // What each receiver sounds like now. One without a strip is silent. low
    // and high are the source's span, which spatial placement goes by.
    void set_strips(const std::map<std::uint32_t, Strip>& strips, std::uint32_t lead,
                    double voice_gain_db, double low_hz, double high_hz);

    // kSoundFrames frames, silence where nothing is heard.
    [[nodiscard]] const std::vector<float>& pull(std::int64_t now_ns);

    // Mono or stereo from the next pull on, with every receiver playing on
    // from where it is.
    void set_channels(int channels);

    // How long ago what was pulled last came in.
    [[nodiscard]] double lag_seconds() const { return lag_; }

    // For streamStats: frames the mix ran out of, and how often it had to find
    // its place again.
    [[nodiscard]] std::uint64_t late_frames() const { return late_; }
    [[nodiscard]] std::uint64_t realigned() const { return mix_.alignments(); }

    // What the receivers heard now have lost since each joined the mix, in
    // milliseconds because their rates differ, to a tenth.
    struct Losses {
        double skipped_ms = 0.0;  // came after its instant had been played
        double overran_ms = 0.0;  // pushed out of a full ring
        double missing_ms = 0.0;  // lost in the engine before its queue
        std::uint64_t gaps = 0;   // times anything was missing, there or in the queue
    };
    [[nodiscard]] Losses losses() const;

private:
    struct Slot {
        std::uint32_t vrx = 0;  // 0 when free
        Ring ring;
        bool audible = false;
        bool primed = false;
    };

    ui::AudioMix mix_;
    std::vector<Slot> slots_;
    std::vector<ui::MixSlot> strips_;
    std::vector<ui::AudioRing*> rings_;
    std::uint32_t lead_ = 0;
    bool spatial_ = false;
    std::uint64_t stream_ = 0;
    std::uint64_t late_ = 0;
    double lag_ = 0.0;
    std::vector<float> out_;
};

// The mix and its encoder: the packets a client plays.
class SoundStream {
public:
    // `sequence` is the first packet's.
    [[nodiscard]] static Expected<std::unique_ptr<SoundStream>> create(
        int channels, std::uint32_t sequence = 0);
    // The next packet's.
    [[nodiscard]] std::uint32_t sequence() const { return sequence_; }

    [[nodiscard]] SoundMix& mix() { return mix_; }
    [[nodiscard]] const SoundMix& mix() const { return mix_; }

    // One more packet in the form there is now, fading out, and then a new
    // stream from sequence 0 that fades in. An Opus stream has one channel
    // count, and a client starts another decoder for another one: what went
    // through the first ends there, so it has to have ended in silence.
    void set_channels(int channels) { wanted_ = channels; }

    // The next 20 ms. Without its time, which is the caller's clock.
    [[nodiscard]] Expected<SoundPacket> next(std::int64_t now_ns);

private:
    SoundStream(std::unique_ptr<SoundEncoder> encoder, int channels, std::uint32_t sequence)
        : mix_(channels), encoder_(std::move(encoder)), wanted_(channels), sequence_(sequence)
    {
    }

    SoundMix mix_;
    std::unique_ptr<SoundEncoder> encoder_;
    int wanted_;
    bool fade_in_ = false;
    std::uint32_t sequence_ = 0;
    std::vector<float> faded_;
};

}  // namespace revenant::gateway
