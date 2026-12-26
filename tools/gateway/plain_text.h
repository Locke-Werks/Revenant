// Text from the air, an engine or a plugin, for one line of a client.

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace revenant::gateway {

// What a file, an engine or a transmission may put into one field: a name, a
// sentence about a fault, and what somebody said.
inline constexpr std::size_t kMostPlainName = 128;
inline constexpr std::size_t kMostPlainSentence = 500;
inline constexpr std::size_t kMostPlainSpeech = 8 * 1024;

// Control characters, C1 ones included, become spaces, and the text is cut to
// `most` bytes without cutting a character. Bytes that are no UTF-8 are left to
// json_string, which replaces them.
[[nodiscard]] inline std::string plain_text(std::string_view text, std::size_t most)
{
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    std::size_t end = text.size();
    if (end > most) {
        end = most;
        // Four bytes are the longest character, so no further back than that.
        for (int i = 0; i < 3 && end > 0 && (byte(end) & 0xC0) == 0x80; ++i) {
            --end;
        }
    }
    std::string out;
    out.reserve(end);
    for (std::size_t i = 0; i < end; ++i) {
        if (byte(i) < 0x20 || byte(i) == 0x7F) {
            out += ' ';
        } else if (byte(i) == 0xC2 && i + 1 < end && byte(i + 1) >= 0x80 && byte(i + 1) < 0xA0) {
            out += ' ';
            ++i;
        } else {
            out += text[i];
        }
    }
    return out;
}

}  // namespace revenant::gateway
