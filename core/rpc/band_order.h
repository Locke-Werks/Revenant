#pragma once

// core/dsp/band_order.h on the wire's types: what a client does to a geometry,
// a frame and a detection list before it shows any of them. The wire itself
// keeps the engine's order.

#include <algorithm>
#include <cstdint>

#include "core/dsp/band_order.h"
#include "core/rpc/types.h"

namespace revenant::rpc {

// Returns how many bins a frame of this geometry has to be turned by.
inline std::size_t to_band_order(SpectrumGeometry& geometry, std::size_t bins)
{
    const std::size_t below =
        dsp::bins_below_band(geometry.bin_zero.hertz(), geometry.bin_width.hertz(), bins);
    if (below != 0) {
        // The bins span exactly one sample rate, so the turned frame's first
        // centre is minus half of it. Kept rational, as the engine sends it.
        geometry.bin_zero = {-geometry.bin_width.numerator * static_cast<std::int64_t>(bins),
                             2 * geometry.bin_width.denominator};
    }
    return below;
}

inline void to_band_order(SpectrumGeometry& geometry)
{
    static_cast<void>(to_band_order(geometry, geometry.bins));
}

inline void to_band_order(SpectrumFrame& frame)
{
    dsp::rotate_to_band(frame.power_db, to_band_order(frame.geometry, frame.power_db.size()));
}

// Engines up to v0.13.0 list a detection in the top half channel one sample
// rate low, and later ones where it is, which this leaves alone. The list is
// ascending in frequency, so the moved ones are sorted back in.
inline void to_band_order(DetectionList& list, std::int64_t source_center,
                          std::uint32_t source_rate)
{
    bool moved = false;
    for (Detection& detection : list.detections) {
        const std::int64_t placed =
            dsp::frequency_in_band(detection.center_hz, source_center, source_rate);
        moved = moved || placed != detection.center_hz;
        detection.center_hz = placed;
    }
    if (moved) {
        std::ranges::stable_sort(list.detections, {}, &Detection::center_hz);
    }
}

}  // namespace revenant::rpc
