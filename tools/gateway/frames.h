// Framing: what goes on the TLS stream, both directions, and the four binary
// frame types. docs/gateway-protocol.md is the contract.
//
//   u32 length of what follows, type byte included
//   u8  type: 0 JSON, 1 spectrum row, 2 sound, 3 passband row, 4 image rows
//   ... body
//
// Little endian. The decoders are here beside the encoders because the test
// client and the fixtures need them; the gateway itself only encodes.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "tools/gateway/crypto.h"

namespace revenant::gateway {

enum class FrameType : std::uint8_t { Json = 0, Spectrum = 1, Sound = 2, Passband = 3, Image = 4 };

// Largest `length` accepted, by direction and by whether the client has
// authenticated.
inline constexpr std::size_t kMaxOpeningFrame = 4 * 1024;
// Only importMemories may be longer than kMaxCommand.
inline constexpr std::size_t kMaxClientFrame = 2 * 1024 * 1024;
inline constexpr std::size_t kMaxCommand = 256 * 1024;
inline constexpr std::size_t kMaxGatewayFrame = 8 * 1024 * 1024;

struct Frame {
    std::uint8_t type = 0;
    Bytes body;
};

[[nodiscard]] Bytes encode_frame(FrameType type, ByteView body);
[[nodiscard]] Bytes encode_json_frame(std::string_view json);

// Cuts a stream into frames. A length of 0 or over the limit is an error, after
// which the reader is done: the connection has to close.
class FrameReader {
public:
    explicit FrameReader(std::size_t limit) : limit_(limit) {}

    // Raised once the client has authenticated.
    void set_limit(std::size_t limit) { limit_ = limit; }

    void feed(ByteView data);

    // The next whole frame, nothing when more bytes are needed.
    [[nodiscard]] Expected<std::optional<Frame>> next();

    // Bytes held that no frame has taken yet.
    [[nodiscard]] std::size_t buffered() const { return buffer_.size() - used_; }

private:
    std::size_t limit_;
    Bytes buffer_;
    std::size_t used_ = 0;
};

// ---- Type 1: spectrum row ---------------------------------------------------

inline constexpr std::uint8_t kRowTrace = 1;
inline constexpr std::uint8_t kRowReplay = 2;
inline constexpr std::uint8_t kRowHistory = 4;
inline constexpr std::uint8_t kRowGap = 8;

struct SpectrumRow {
    std::uint8_t view = 0;   // 0 main, 1 lens
    std::uint8_t flags = 0;  // kRow*, kRowTrace set by the encoder from `trace`
    std::uint32_t sequence = 0;
    std::int64_t time_ns = 0;
    double left_hz = 0.0;
    double span_hz = 0.0;
    float zero_db = 0.0F;
    float step_db = 1.0F;
    float trace_zero_db = 0.0F;
    float trace_step_db = 1.0F;
    std::vector<std::uint8_t> px;
    std::vector<std::uint8_t> trace;  // empty, or as long as px
};
[[nodiscard]] Bytes encode_spectrum(const SpectrumRow& row);
[[nodiscard]] Expected<SpectrumRow> decode_spectrum(ByteView body);

// ---- Type 2: sound ------------------------------------------------------------

struct SoundPacket {
    std::uint32_t sequence = 0;
    std::int64_t time_ns = 0;
    std::uint8_t channels = 1;
    Bytes opus;
};
[[nodiscard]] Bytes encode_sound(const SoundPacket& packet);
[[nodiscard]] Expected<SoundPacket> decode_sound(ByteView body);

// ---- Type 3: passband row -----------------------------------------------------

struct PassbandRow {
    std::uint32_t vrx = 0;
    std::uint32_t sequence = 0;
    std::int64_t time_ns = 0;
    double first_bin_hz = 0.0;
    double bin_hz = 0.0;
    float zero_db = 0.0F;
    float step_db = 1.0F;
    float audio_zero_db = 0.0F;
    float audio_step_db = 1.0F;
    std::vector<std::uint8_t> bins;
    std::vector<std::uint8_t> raw_bins;  // empty, or as long as bins
    std::vector<std::uint8_t> audio_bins;
};
[[nodiscard]] Bytes encode_passband(const PassbandRow& row);
[[nodiscard]] Expected<PassbandRow> decode_passband(ByteView body);

// ---- Type 4: image rows -------------------------------------------------------

// The picture lost rows on their way out since its last frame.
inline constexpr std::uint16_t kImageLost = 1;

// No rows at all is the end of the picture, or of one sent again: first_row is
// then how many rows there are.
struct ImageRows {
    std::uint32_t image = 0;
    std::uint32_t first_row = 0;
    std::uint16_t rows = 0;
    std::uint32_t width = 0;
    std::uint8_t colour = 0;  // 0 grey, 1 RGB
    Bytes px;
    std::uint16_t flags = 0;
    // Not sent: the picture starts over with this frame, so what was lost of it
    // before no longer counts.
    bool restart = false;
};
[[nodiscard]] Bytes encode_image(const ImageRows& rows);
[[nodiscard]] Expected<ImageRows> decode_image(ByteView body);

}  // namespace revenant::gateway
