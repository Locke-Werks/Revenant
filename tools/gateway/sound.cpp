#include "tools/gateway/sound.h"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "audio/spatial.h"
#include "audio/voice_gain.h"
#include "models/receiver_rack.h"
#include "tools/gateway/base/voice_gain.h"

namespace revenant::gateway {

namespace {

constexpr opus_int32 kMonoBitrate = 32'000;
constexpr opus_int32 kStereoBitrate = 64'000;
// Opus's own ceiling for one packet of one frame.
constexpr std::size_t kMaxPacket = 1275;

// Of the last packet of a stream that ends and the first of the one after it.
// Opus gives a sample back 6.5 ms after it went in, so the fade out is over that
// long before its packet ends, or the end of it would never be heard.
constexpr std::size_t kFadeOutFrames = kSoundFrames - kSoundRate * 65 / 10'000;
constexpr std::size_t kFadeInFrames = kSoundRate / 200;

}  // namespace

Expected<std::unique_ptr<SoundEncoder>> SoundEncoder::create(int channels)
{
    int error = OPUS_OK;
    OpusEncoder* encoder = opus_encoder_create(static_cast<opus_int32>(kSoundRate), channels,
                                               OPUS_APPLICATION_AUDIO, &error);
    if (error != OPUS_OK || encoder == nullptr) {
        return fail(std::string("the Opus encoder could not be made: ") + opus_strerror(error));
    }
    std::unique_ptr<SoundEncoder> out(new SoundEncoder(encoder, channels));
    for (const int result :
         {opus_encoder_ctl(encoder,
                           OPUS_SET_BITRATE(channels == 2 ? kStereoBitrate : kMonoBitrate)),
          opus_encoder_ctl(encoder, OPUS_SET_VBR(1)),
          opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(9))}) {
        if (result != OPUS_OK) {
            return fail(std::string("the Opus encoder refused a setting: ") +
                        opus_strerror(result));
        }
    }
    return out;
}

SoundEncoder::~SoundEncoder()
{
    opus_encoder_destroy(encoder_);
}

Expected<Bytes> SoundEncoder::encode(const float* samples)
{
    Bytes packet(kMaxPacket);
    const opus_int32 size =
        opus_encode_float(encoder_, samples, static_cast<int>(kSoundFrames), packet.data(),
                          static_cast<opus_int32>(packet.size()));
    if (size < 0) {
        return fail(std::string("Opus could not encode: ") + opus_strerror(size));
    }
    packet.resize(static_cast<std::size_t>(size));
    return packet;
}

SoundMix::SoundMix(int channels)
    : mix_(kSoundRate, channels),
      slots_(ui::kMaxReceivers),
      strips_(ui::kMaxReceivers),
      rings_(ui::kMaxReceivers, nullptr),
      out_(kSoundFrames * static_cast<std::size_t>(channels), 0.0F)
{
}

SoundMix::Ring SoundMix::add(std::uint32_t vrx)
{
    remove(vrx);
    const auto free = std::ranges::find(slots_, 0U, &Slot::vrx);
    if (free == slots_.end()) {
        return nullptr;
    }
    const auto at = static_cast<std::size_t>(free - slots_.begin());
    *free = Slot{.vrx = vrx, .ring = std::make_shared<ui::AudioRing>()};
    free->ring->set_depth_millis(500);
    rings_[at] = free->ring.get();
    // Its own number even for the same receiver, so the mix does not carry on
    // from the place it had in the stream before.
    strips_[at] = ui::MixSlot{.stream = ++stream_};
    return free->ring;
}

void SoundMix::remove(std::uint32_t vrx)
{
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].vrx == vrx) {
            slots_[i] = Slot{};
            rings_[i] = nullptr;
            strips_[i] = ui::MixSlot{};
        }
    }
}

void SoundMix::set_strips(const std::map<std::uint32_t, Strip>& strips, std::uint32_t lead,
                          double voice_gain_db, double low_hz, double high_hz)
{
    const bool any_solo =
        std::ranges::any_of(strips, [](const auto& entry) { return entry.second.mix.solo; });
    lead_ = lead;
    spatial_ = std::ranges::any_of(strips,
                                   [](const auto& entry) { return entry.second.mix.spatial; });
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        const auto it = slots_[i].vrx == 0 ? strips.end() : strips.find(slots_[i].vrx);
        if (it == strips.end()) {
            slots_[i].audible = false;
            continue;
        }
        const Strip& strip = it->second;
        slots_[i].audible = !strip.mix.muted && (!any_solo || strip.mix.solo);
        double gain = std::pow(10.0, strip.mix.gain_db / 20.0);
        if (base::is_digital_voice(strip.mode)) {
            gain *= static_cast<double>(ui::voice_gain_amplitude(voice_gain_db));
        }
        strips_[i].gain = static_cast<float>(gain);
        strips_[i].wfm = strip.mode == rpc::Demod::Wfm;
        // One not placed stays in the middle while others are.
        strips_[i].azimuth =
            strip.mix.spatial
                ? ui::span_azimuth(static_cast<double>(strip.hz), low_hz, high_hz)
                : 0.0F;
    }
}

const std::vector<float>& SoundMix::pull(std::int64_t now_ns)
{
    int lead = -1;
    int focus = -1;
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        Slot& slot = slots_[i];
        if (slot.ring && !slot.primed) {
            const auto held = slot.ring->snapshot();
            slot.primed = held.format.valid() &&
                          held.frames_buffered * 1000 >=
                              static_cast<std::size_t>(held.format.sample_rate) * kPrimeMillis;
        }
        // One filling its reserve is kept from the mix by its ring and not by
        // `heard`, so the lead running dry for a moment does not bring the
        // others up and down again.
        strips_[i].heard = slot.audible && slot.ring != nullptr;
        rings_[i] = slot.primed ? slot.ring.get() : nullptr;
        if (strips_[i].heard && slot.vrx == lead_) {
            focus = static_cast<int>(i);
            lead = slot.primed ? focus : -1;
        }
    }
    const ui::MixControl control{
        .lead = lead, .strips = strips_, .spatial = spatial_, .focus = focus};
    const ui::MixPull pulled = mix_.pull(rings_, control, out_.data(), kSoundFrames, now_ns);
    lag_ = pulled.lead >= 0 ? std::max(pulled.lag_seconds, 0.0) : 0.0;
    if (pulled.lead >= 0 && pulled.frames_played < kSoundFrames) {
        late_ += kSoundFrames - pulled.frames_played;
        // Dry. Playing on would crackle at every chunk, so it fills up again.
        slots_[static_cast<std::size_t>(pulled.lead)].primed = false;
    }
    return out_;
}

SoundMix::Losses SoundMix::losses() const
{
    Losses out;
    for (const Slot& slot : slots_) {
        if (!slot.audible || !slot.ring) {
            continue;
        }
        const ui::AudioRing::Snapshot now = slot.ring->snapshot();
        out.gaps += now.counts.gap_events;
        if (now.format.sample_rate == 0) {
            continue;
        }
        const auto millis = [&](std::uint64_t frames) {
            return 1000.0 * static_cast<double>(frames) /
                   static_cast<double>(now.format.sample_rate);
        };
        out.skipped_ms += millis(now.counts.frames_skipped);
        out.overran_ms += millis(now.counts.frames_overrun);
        out.missing_ms += millis(now.counts.frames_gap_upstream);
    }
    for (double* ms : {&out.skipped_ms, &out.overran_ms, &out.missing_ms}) {
        *ms = std::round(*ms * 10.0) / 10.0;
    }
    return out;
}

void SoundMix::set_channels(int channels)
{
    mix_.set_out_channels(channels);
    out_.assign(kSoundFrames * static_cast<std::size_t>(channels), 0.0F);
}

Expected<std::unique_ptr<SoundStream>> SoundStream::create(int channels, std::uint32_t sequence)
{
    auto encoder = SoundEncoder::create(channels);
    if (!encoder) {
        return std::unexpected(encoder.error());
    }
    return std::unique_ptr<SoundStream>(
        new SoundStream(std::move(*encoder), channels, sequence));
}

Expected<SoundPacket> SoundStream::next(std::int64_t now_ns)
{
    std::unique_ptr<SoundEncoder> after;
    if (wanted_ != mix_.channels()) {
        if (auto made = SoundEncoder::create(wanted_)) {
            after = std::move(*made);
        } else {
            wanted_ = mix_.channels();
        }
    }

    const std::vector<float>& heard = mix_.pull(now_ns);
    const float* samples = heard.data();
    if (fade_in_ || after) {
        const auto width = static_cast<std::size_t>(mix_.channels());
        faded_ = heard;
        for (std::size_t i = 0; i < kSoundFrames; ++i) {
            float gain = 1.0F;
            if (fade_in_ && i < kFadeInFrames) {
                gain = static_cast<float>(i) / static_cast<float>(kFadeInFrames);
            }
            if (after) {
                gain *= i < kFadeOutFrames
                            ? 1.0F - static_cast<float>(i) / static_cast<float>(kFadeOutFrames)
                            : 0.0F;
            }
            for (std::size_t c = 0; c < width; ++c) {
                faded_[i * width + c] *= gain;
            }
        }
        samples = faded_.data();
        fade_in_ = false;
    }

    SoundPacket packet{.channels = static_cast<std::uint8_t>(mix_.channels())};
    auto opus = encoder_->encode(samples);
    if (after) {
        encoder_ = std::move(after);
        mix_.set_channels(wanted_);
        fade_in_ = true;
    }
    if (opus) {
        packet.opus = std::move(*opus);
        packet.sequence = sequence_++;
    }
    if (fade_in_) {
        sequence_ = 0;
    }
    if (!opus) {
        return std::unexpected(opus.error());
    }
    return packet;
}

}  // namespace revenant::gateway
