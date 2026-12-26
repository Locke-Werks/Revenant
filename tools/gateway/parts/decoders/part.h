// Text decoders on receivers and on the whole band.
//
// A receiver's decoders are wanted through the Bench, which carries them through
// a change of mode and a restart. One on the whole band is a tap this part holds
// itself: the engine counts its offset from the radio's centre and forgets it
// with the source, so it is made again when either moves.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

// More than the engine has for any one mode.
inline constexpr std::size_t kMostDecoders = 48;
inline constexpr std::size_t kMostDecoderNameBytes = 64;
// Each has a thread and a filter at the radio's full rate in the engine, and the
// navigation ones search with a core of their own.
inline constexpr std::size_t kMostTaps = 4;
// Of one message, before JSON escapes it. A weather bulletin is the longest text
// a decoder has, and comes twice: as the text and as a field.
inline constexpr std::size_t kMostTextBytes = 32 * 1024;
inline constexpr std::size_t kMostMessageBytes = 80 * 1024;
inline constexpr std::size_t kMostFields = 128;
// From one decoder. A client with too much waiting is cut off, which a busy
// channel must not bring about.
inline constexpr std::uint64_t kMostMessagesASecond = 100;

// Whether it reads the whole band and no receiver.
[[nodiscard]] bool reads_whole_band(const rpc::DecoderInfo& decoder);
// Where a decoder of signals that are at one frequency everywhere has to be.
[[nodiscard]] std::optional<std::int64_t> only_frequency(std::string_view decoder);
// The digital voice modes that can be heard: P25 always, and what the loaded
// vocoders serve. Nothing when the engine does not say.
[[nodiscard]] std::optional<std::vector<std::string>> voice_modes(
    const rpc::VocoderPlugins& plugins);

struct Tap {
    std::string decoder;
    std::uint32_t tap = 0;  // the gateway's own number, the same for as long as it runs
    std::int64_t hz = 0;
    std::uint64_t rate_hz = 0;
};

[[nodiscard]] std::string decoders_json(const std::vector<rpc::DecoderInfo>& decoders,
                                        const std::optional<std::vector<std::string>>& voice);
[[nodiscard]] std::string set_decoders_json(std::uint32_t vrx,
                                            const std::vector<std::string>& names);
[[nodiscard]] std::string wideband_json(const Tap& tap);
[[nodiscard]] std::string wideband_off_json(std::string_view decoder);

// [{key, value}] in the decoder's order. Takes what it uses off `room`, and sets
// `cut` when something did not fit.
[[nodiscard]] std::string decoded_fields_json(const std::vector<rpc::DecodedField>& fields,
                                              std::size_t& room, bool& cut);
// From a receiver when vrx is not 0, else from a tap.
[[nodiscard]] std::string decoded_event(std::uint32_t vrx, std::uint32_t tap,
                                        const rpc::DecodedMessage& message, std::int64_t at_ns,
                                        std::uint64_t dropped_before);
[[nodiscard]] std::string wideband_event(const std::vector<Tap>& taps);
[[nodiscard]] std::string wideband_ended_event(const Tap& tap, std::string_view reason);

[[nodiscard]] std::span<const Operation> decoders_operations();
[[nodiscard]] std::unique_ptr<Part> make_decoders();

}  // namespace revenant::gateway
