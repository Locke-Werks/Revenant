// Reduces an engine spectrum frame (up to 65,536 float dB bins) to one level per
// pixel of the phone's waterfall row.
//
// Pure function: no engine types and no I/O, so it is tested on synthetic
// frames. The caller turns SpectrumGeometry into first_bin_hz and bin_hz.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace revenant::gateway::base {

// The part of the spectrum the phone is looking at.
struct View {
    double center_hz = 0.0;
    double span_hz = 0.0;
    std::uint32_t width_px = 0;
};

// A view's pixels in dB, before quantising. A pixel over no bin, off the
// spectrum's edge, is -infinity, as is one whose bins are all NaN. The pixels
// over the spectrum are [first_valid, end_valid), which is contiguous because
// the spectrum is; first_bin and bin_count are the bins the view covers, and
// bins_per_px how many bins one pixel takes, at least 1.
struct ReducedColumns {
    std::vector<float> db;
    std::uint32_t first_valid = 0;
    std::uint32_t end_valid = 0;
    std::size_t first_bin = 0;
    std::size_t bin_count = 0;
    std::size_t bins_per_px = 1;
    View view;
};

// A pixel covering several bins takes their maximum, never the mean: a
// single-bin carrier must survive any reduction or narrow signals vanish
// when the phone is zoomed out. A pixel narrower than one bin takes the bin
// under its centre.
//
// first_bin_hz is the centre frequency of bin 0 and bin_hz the spacing.
ReducedColumns reduce_columns(std::span<const float> power_db, double first_bin_hz, double bin_hz,
                              const View& view);

// Widest row reduce_columns() will produce. View::width_px beyond this is capped, and
// the returned view reports the capped value.
inline constexpr std::uint32_t kMaxWidthPx = 8192;

// The default ceiling on rows a second to a phone. The phone draws at its
// display's refresh and scrolls between rows, so every row the engine makes
// is wanted up to the rate a 60 Hz screen can show one per refresh; past
// that, rows would only cost the gateway and the Wi-Fi.
inline constexpr double kDefaultMaxPhoneFps = 60.0;

// The smallest every_nth that keeps a block_rate_hz stream at or under
// max_fps rows a second: 1, every row, whenever the source is already under
// it. A max_fps that is not positive and finite is no cap.
std::uint32_t every_nth_at_most(double block_rate_hz, double max_fps = kDefaultMaxPhoneFps);

}  // namespace revenant::gateway::base
