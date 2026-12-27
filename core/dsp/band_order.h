#pragma once

// Where a spectrum frame's bins really are.
//
// The engine's frame begins half a coarse channel below the band, because the
// lowest channel is centred on the Nyquist frequency
// (engine::SpectrumGeometry::bin_zero_hz). A sampled band is periodic, so what
// those first bins hold is the top half channel of the band: a station at
// centre + 0.496 rate arrives in the bin labelled centre - 0.504 rate. A
// reader that labels a frame as written draws it one sample rate too low.
//
// Everything that reads a frequency off a frame therefore turns it by that
// half channel first, so the bins run from the band's bottom edge to its top
// one. detect::Detector does as it takes a frame in, so its tracks and all
// that is made from them are true. Up to v0.13.0 it did not, and an engine
// that old sends detections in the top half channel one sample rate low.
// Header only and free of engine and wire types, so the desktop and
// revenant-cli share it. core/rpc/band_order.h applies it to the wire's types.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace revenant::dsp {

// How many of a frame's first bins lie below the band and belong at its top.
// Zero for a frame that already starts at the band's edge, so turning a frame
// twice is the same as turning it once, and zero for a layout no engine makes.
[[nodiscard]] inline std::size_t bins_below_band(double bin_zero_hz, double bin_width_hz,
                                                 std::size_t bins)
{
    if (!(bin_width_hz > 0.0) || bins == 0) {
        return 0;
    }
    const double half = static_cast<double>(bins) / 2.0;
    const double below = -bin_zero_hz / bin_width_hz - half;
    if (!(below >= 0.5) || below > half) {
        return 0;
    }
    return static_cast<std::size_t>(std::llround(below));
}

// Moves the first `below` bins to the end, in place and without allocating.
inline void rotate_to_band(std::span<float> bins, std::size_t below)
{
    if (below == 0 || below >= bins.size()) {
        return;
    }
    std::rotate(bins.begin(), bins.begin() + static_cast<std::ptrdiff_t>(below), bins.end());
}

// The true frequency of something found on an unturned frame, and unchanged
// for one that is already in the band, so a client may apply it to what any
// engine sends. Absolute or relative to DC, as long as `source_center` is given
// on the same footing.
[[nodiscard]] constexpr std::int64_t frequency_in_band(std::int64_t hz, std::int64_t source_center,
                                                       std::int64_t source_rate)
{
    return source_rate > 0 && hz < source_center - source_rate / 2 ? hz + source_rate : hz;
}

}  // namespace revenant::dsp
