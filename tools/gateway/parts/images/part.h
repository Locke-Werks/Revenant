// Pictures from the image decoders.
//
// The store is the desktop's (ui/models/decoded_images.h). What differs is the
// number a picture has: the engine counts anew for every decoder, so the gateway
// gives each one its own, which a client can go on using after a restart.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/rpc/types.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

// The widest a decoder makes is 2080. One row of the widest in colour still fits
// a frame.
inline constexpr std::uint32_t kMostImageWidth = 8192;
// A frame of rows may hold up sound for as long as it takes to send.
inline constexpr std::size_t kImageFrameBytes = 32 * 1024;
// Of one picture, and of all of them. The longest fax is 22 MB.
inline constexpr std::size_t kMostImageBytes = 32 * 1024 * 1024;
inline constexpr std::size_t kMostImagesBytes = 64 * 1024 * 1024;
// What getImage hands over in one tick, 2.5 MB a second.
inline constexpr std::size_t kImageFramesPerTick = 8;
// It hands over nothing while the client has more than this to take, so what it
// sends is far from the point where the queue drops image rows.
inline constexpr std::size_t kMostImagesWaiting = 4 * 1024 * 1024;

struct ImageItem {
    std::uint32_t image = 0;
    std::uint32_t vrx = 0;  // 0 for a decoder on the whole band
    std::string decoder;
    std::string mode;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    rpc::ImageColour colour = rpc::ImageColour::Gray8;
    std::int64_t at_ms = 0;
    std::optional<bool> complete;  // nothing while rows are still coming
};
[[nodiscard]] std::string images_json(const std::vector<ImageItem>& items);
[[nodiscard]] std::string image_json(std::uint32_t image);
// `open` while item.complete is empty, else `close`.
[[nodiscard]] std::string image_event(const ImageItem& item);

[[nodiscard]] std::span<const Operation> images_operations();
[[nodiscard]] std::unique_ptr<Part> make_images();

}  // namespace revenant::gateway
