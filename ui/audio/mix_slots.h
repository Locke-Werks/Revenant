// What the pull thread turns the rack's published state into: one MixSlot per
// rack slot, from the masks and the per-slot values EngineLink publishes and
// the player's digital voice level.
//
// RingSource::readData did this in line. It is here so ui/tests can hold the
// wiring, which bit scales what and which slot is placed where, with no Qt
// and no sound card.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "audio/audio_mix.h"

namespace revenant::ui {

struct MixMasks {
    // Slots holding a live subscription, a wfm receiver, and a receiver whose
    // audio is decoded voice.
    std::uint64_t heard = 0;
    std::uint64_t wfm = 0;
    std::uint64_t voice = 0;

    // The digital voice level as an amplitude. audio/voice_gain.h.
    float voice_gain = 1.0F;
};

// gain_of, azimuth_of and stream_of answer for a slot number. The span is not
// called slots because Qt has a macro of that name.
template <typename GainOf, typename AzimuthOf, typename StreamOf>
void fill_mix_slots(const MixMasks& masks, GainOf&& gain_of, AzimuthOf&& azimuth_of,
                    StreamOf&& stream_of, std::span<MixSlot> rack)
{
    for (std::size_t slot = 0; slot < rack.size(); ++slot) {
        const std::uint64_t bit = std::uint64_t{1} << slot;
        // The voice level folds into the strip's gain rather than becoming a
        // stage of its own: both are one multiply on the same stream before the
        // sum, and the limiter after the sum is what keeps the boost off the
        // card's ceiling.
        const float gain = gain_of(slot) * ((masks.voice & bit) != 0 ? masks.voice_gain : 1.0F);
        rack[slot] = MixSlot{.heard = (masks.heard & bit) != 0,
                              .gain = gain,
                              .wfm = (masks.wfm & bit) != 0,
                              .azimuth = azimuth_of(slot),
                              .stream = stream_of(slot)};
    }
}

}  // namespace revenant::ui
