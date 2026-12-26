// A QR code from bytes, for the pairing link on the Phones and tablets page.
//
// WHAT THIS FOLLOWS. ISO/IEC 18004:2015, written from its text: byte mode
// (7.4.5), the error correction characteristics of its Table 9 at level M, the
// interleaving of 7.6, module placement of 7.7, the eight masks and their
// penalty of 7.8, format and version information of 7.9 and 7.10 with the BCH
// codes of Annexes C and D, and the alignment positions of Annex E.
//
// WHAT IT LEAVES OUT. Versions above 20, which hold more than any pairing link;
// levels L, Q and H, since M is what a code read off a screen wants; and the
// numeric, alphanumeric and kanji modes, which cannot carry lower-case text.
//
// This header holds no Qt; ui/tests links it and reads its output back with a
// decoder of its own.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace revenant::ui::qr {

inline constexpr int kMaxVersion = 20;

// The light border a reader needs around the symbol, in modules (5.3.8).
inline constexpr int kQuietZone = 4;

// One row of Table 9 at level M.
struct VersionPlan {
    int total_codewords;
    int ecc_per_block;
    int blocks;

    [[nodiscard]] constexpr int data_codewords() const
    {
        return total_codewords - ecc_per_block * blocks;
    }
};

inline constexpr std::array<VersionPlan, kMaxVersion> kVersions{{
    {26, 10, 1},   {44, 16, 1},   {70, 26, 1},   {100, 18, 2},  {134, 24, 2},
    {172, 16, 4},  {196, 18, 4},  {242, 22, 4},  {292, 22, 5},  {346, 26, 5},
    {404, 30, 5},  {466, 22, 8},  {532, 22, 9},  {581, 24, 9},  {655, 24, 10},
    {733, 28, 10}, {815, 28, 11}, {901, 26, 13}, {991, 26, 14}, {1085, 26, 16},
}};

// Annex E: the row and column centres of the alignment patterns, zero filled.
inline constexpr std::array<std::array<int, 4>, kMaxVersion> kAlignment{{
    {0, 0, 0, 0},    {6, 18, 0, 0},   {6, 22, 0, 0},   {6, 26, 0, 0},   {6, 30, 0, 0},
    {6, 34, 0, 0},   {6, 22, 38, 0},  {6, 24, 42, 0},  {6, 26, 46, 0},  {6, 28, 50, 0},
    {6, 30, 54, 0},  {6, 32, 58, 0},  {6, 34, 62, 0},  {6, 26, 46, 66}, {6, 26, 48, 70},
    {6, 26, 50, 74}, {6, 30, 54, 78}, {6, 30, 56, 82}, {6, 30, 58, 86}, {6, 34, 62, 90},
}};

[[nodiscard]] constexpr const VersionPlan& plan_of(int version)
{
    return kVersions[static_cast<std::size_t>(version - 1)];
}

[[nodiscard]] constexpr int symbol_size(int version) { return 17 + 4 * version; }

// Bits in the character count of a byte segment (Table 3).
[[nodiscard]] constexpr int count_bits(int version) { return version < 10 ? 8 : 16; }

// How many bytes a version holds: four bits of mode and the count come first.
[[nodiscard]] constexpr int byte_capacity(int version)
{
    return (plan_of(version).data_codewords() * 8 - 4 - count_bits(version)) / 8;
}

// ---------------------------------------------------------------------------
// Reed-Solomon over GF(2^8), modulus x^8 + x^4 + x^3 + x^2 + 1 (7.5.2)
// ---------------------------------------------------------------------------

[[nodiscard]] constexpr std::uint8_t gf_multiply(std::uint8_t a, std::uint8_t b)
{
    unsigned product = 0;
    unsigned shifted = a;
    for (unsigned rest = b; rest != 0; rest >>= 1U) {
        if ((rest & 1U) != 0) {
            product ^= shifted;
        }
        shifted <<= 1U;
        if ((shifted & 0x100U) != 0) {
            shifted ^= 0x11DU;
        }
    }
    return static_cast<std::uint8_t>(product);
}

// The error correction codewords of one block: the remainder of the data times
// x^count over the generator whose roots are 2^0 to 2^(count-1).
[[nodiscard]] inline std::vector<std::uint8_t> ecc_codewords(std::span<const std::uint8_t> data,
                                                             int count)
{
    const auto degree = static_cast<std::size_t>(count);

    // Highest power first, without the leading one.
    std::vector<std::uint8_t> generator(degree, 0);
    generator[degree - 1] = 1;
    std::uint8_t root = 1;
    for (std::size_t i = 0; i < degree; ++i) {
        for (std::size_t j = 0; j < degree; ++j) {
            generator[j] = gf_multiply(generator[j], root);
            if (j + 1 < degree) {
                generator[j] = static_cast<std::uint8_t>(generator[j] ^ generator[j + 1]);
            }
        }
        root = gf_multiply(root, 2);
    }

    std::vector<std::uint8_t> remainder(degree, 0);
    for (const std::uint8_t codeword : data) {
        const auto factor = static_cast<std::uint8_t>(codeword ^ remainder.front());
        remainder.erase(remainder.begin());
        remainder.push_back(0);
        for (std::size_t j = 0; j < degree; ++j) {
            remainder[j] = static_cast<std::uint8_t>(remainder[j] ^
                                                     gf_multiply(generator[j], factor));
        }
    }
    return remainder;
}

// ---------------------------------------------------------------------------
// Format and version information
// ---------------------------------------------------------------------------

// The fifteen format bits for level M and a mask: BCH(15,5) over 0x537, then
// the fixed pattern 0x5412 that keeps them from being all light (Annex C).
[[nodiscard]] constexpr std::uint32_t format_bits(int mask)
{
    constexpr std::uint32_t kLevelM = 0;
    const std::uint32_t data = (kLevelM << 3U) | static_cast<std::uint32_t>(mask);
    std::uint32_t remainder = data << 10U;
    for (int bit = 14; bit >= 10; --bit) {
        if (((remainder >> bit) & 1U) != 0) {
            remainder ^= 0x537U << (bit - 10);
        }
    }
    return ((data << 10U) | remainder) ^ 0x5412U;
}

// The eighteen version bits, versions 7 and up: BCH(18,6) over 0x1F25
// (Annex D).
[[nodiscard]] constexpr std::uint32_t version_bits(int version)
{
    const auto data = static_cast<std::uint32_t>(version);
    std::uint32_t remainder = data << 12U;
    for (int bit = 17; bit >= 12; --bit) {
        if (((remainder >> bit) & 1U) != 0) {
            remainder ^= 0x1F25U << (bit - 12);
        }
    }
    return (data << 12U) | remainder;
}

// Whether a mask turns the module at this column and row over (Table 10).
[[nodiscard]] constexpr bool mask_flips(int mask, int x, int y)
{
    switch (mask) {
        case 0: return (y + x) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (y + x) % 3 == 0;
        case 4: return (y / 2 + x / 3) % 2 == 0;
        case 5: return (y * x) % 2 + (y * x) % 3 == 0;
        case 6: return ((y * x) % 2 + (y * x) % 3) % 2 == 0;
        case 7: return ((y + x) % 2 + (y * x) % 3) % 2 == 0;
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// The symbol
// ---------------------------------------------------------------------------

struct Code {
    int version = 0;
    int mask = 0;
    int size = 0;

    // Row by row, 1 for dark.
    std::vector<std::uint8_t> modules;

    [[nodiscard]] std::size_t at(int x, int y) const
    {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(size) +
               static_cast<std::size_t>(x);
    }

    // Everything outside the symbol is light, which is what the quiet zone is.
    [[nodiscard]] bool dark(int x, int y) const
    {
        return x >= 0 && y >= 0 && x < size && y < size && modules[at(x, y)] != 0;
    }
};

namespace detail {

// The mode, the count, the bytes, the terminator and the pad codewords (7.4).
[[nodiscard]] inline std::vector<std::uint8_t> data_codewords(std::string_view bytes, int version)
{
    std::vector<std::uint8_t> out;
    std::uint32_t held = 0;
    int held_bits = 0;
    const auto put = [&](std::uint32_t value, int bits) {
        for (int bit = bits - 1; bit >= 0; --bit) {
            held = (held << 1U) | ((value >> bit) & 1U);
            if (++held_bits == 8) {
                out.push_back(static_cast<std::uint8_t>(held));
                held = 0;
                held_bits = 0;
            }
        }
    };
    put(0b0100U, 4);
    put(static_cast<std::uint32_t>(bytes.size()), count_bits(version));
    for (const char c : bytes) {
        put(static_cast<unsigned char>(c), 8);
    }

    // The mode and count are 12 or 20 bits, so four bits are always left over
    // and the terminator's four zeros always fill them.
    put(0, 4);
    const auto capacity = static_cast<std::size_t>(plan_of(version).data_codewords());
    for (bool first = true; out.size() < capacity; first = !first) {
        out.push_back(first ? std::uint8_t{0xEC} : std::uint8_t{0x11});
    }
    return out;
}

// Splits the data into blocks, the short ones first, adds each block's error
// correction, and takes a codeword from each in turn (7.6).
[[nodiscard]] inline std::vector<std::uint8_t> interleave(std::span<const std::uint8_t> data,
                                                          int version)
{
    const VersionPlan& plan = plan_of(version);
    const auto blocks = static_cast<std::size_t>(plan.blocks);
    const std::size_t short_length = data.size() / blocks;
    const std::size_t long_blocks = data.size() % blocks;

    std::vector<std::span<const std::uint8_t>> parts;
    std::vector<std::vector<std::uint8_t>> eccs;
    std::size_t from = 0;
    for (std::size_t b = 0; b < blocks; ++b) {
        const std::size_t length = short_length + (b >= blocks - long_blocks ? 1U : 0U);
        parts.push_back(data.subspan(from, length));
        eccs.push_back(ecc_codewords(parts.back(), plan.ecc_per_block));
        from += length;
    }

    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(plan.total_codewords));
    for (std::size_t i = 0; i <= short_length; ++i) {
        for (const auto& part : parts) {
            if (i < part.size()) {
                out.push_back(part[i]);
            }
        }
    }
    for (std::size_t i = 0; i < static_cast<std::size_t>(plan.ecc_per_block); ++i) {
        for (const auto& ecc : eccs) {
            out.push_back(ecc[i]);
        }
    }
    return out;
}

// A symbol being drawn: the modules, and which of them are function patterns
// the data must go around and the mask must leave alone.
class Drawing {
public:
    explicit Drawing(int version)
    {
        code_.version = version;
        code_.size = symbol_size(version);
        const auto count =
            static_cast<std::size_t>(code_.size) * static_cast<std::size_t>(code_.size);
        code_.modules.assign(count, 0);
        function_.assign(count, 0);
        draw_function_patterns();
    }

    // Two columns at a time from the right, up and then down, skipping the
    // vertical timing pattern (7.7.3).
    void place(std::span<const std::uint8_t> codewords)
    {
        const std::size_t bits = codewords.size() * 8;
        std::size_t next = 0;
        bool upward = true;
        for (int right = code_.size - 1; right > 0; right -= 2) {
            if (right == 6) {
                --right;
            }
            for (int step = 0; step < code_.size; ++step) {
                const int y = upward ? code_.size - 1 - step : step;
                for (const int x : {right, right - 1}) {
                    // What is left over after the last codeword stays light.
                    if (function_[code_.at(x, y)] != 0 || next >= bits) {
                        continue;
                    }
                    const unsigned codeword = codewords[next / 8];
                    code_.modules[code_.at(x, y)] =
                        static_cast<std::uint8_t>((codeword >> (7U - next % 8U)) & 1U);
                    ++next;
                }
            }
            upward = !upward;
        }
    }

    [[nodiscard]] Code masked(int mask) const
    {
        Code out = code_;
        out.mask = mask;
        for (int y = 0; y < out.size; ++y) {
            for (int x = 0; x < out.size; ++x) {
                if (function_[out.at(x, y)] == 0 && mask_flips(mask, x, y)) {
                    out.modules[out.at(x, y)] ^= 1U;
                }
            }
        }
        const std::uint32_t format = format_bits(mask);
        for (int bit = 0; bit < 15; ++bit) {
            const auto dark = static_cast<std::uint8_t>((format >> bit) & 1U);
            for (const auto& [x, y] : format_places(bit, out.size)) {
                out.modules[out.at(x, y)] = dark;
            }
        }
        return out;
    }

private:
    Code code_;
    std::vector<std::uint8_t> function_;

    // The two modules that hold one format bit, bit 0 the least significant
    // (Figure 25).
    [[nodiscard]] static std::array<std::pair<int, int>, 2> format_places(int bit, int size)
    {
        const std::pair<int, int> beside = bit < 6    ? std::pair{8, bit}
                                           : bit == 6 ? std::pair{8, 7}
                                           : bit == 7 ? std::pair{8, 8}
                                           : bit == 8 ? std::pair{7, 8}
                                                      : std::pair{14 - bit, 8};
        const std::pair<int, int> split =
            bit < 8 ? std::pair{size - 1 - bit, 8} : std::pair{8, size - 15 + bit};
        return {beside, split};
    }

    void set(int x, int y, bool dark)
    {
        if (x < 0 || y < 0 || x >= code_.size || y >= code_.size) {
            return;
        }
        code_.modules[code_.at(x, y)] = dark ? 1 : 0;
        function_[code_.at(x, y)] = 1;
    }

    void draw_function_patterns()
    {
        const int size = code_.size;
        for (int i = 0; i < size; ++i) {
            set(i, 6, i % 2 == 0);
            set(6, i, i % 2 == 0);
        }

        // The finders with the light separator around them, which falls off
        // the symbol on two sides and is dropped there by set().
        for (const auto& [cx, cy] :
             {std::pair{3, 3}, std::pair{size - 4, 3}, std::pair{3, size - 4}}) {
            for (int dy = -4; dy <= 4; ++dy) {
                for (int dx = -4; dx <= 4; ++dx) {
                    const int ring = std::max(std::abs(dx), std::abs(dy));
                    set(cx + dx, cy + dy, ring != 2 && ring != 4);
                }
            }
        }

        const auto& centres = kAlignment[static_cast<std::size_t>(code_.version - 1)];
        const int last = *std::max_element(centres.begin(), centres.end());
        for (const int cy : centres) {
            for (const int cx : centres) {
                // Not over a finder, which holds three of the corners.
                if (cx == 0 || cy == 0 || (cx == 6 && cy == 6) || (cx == 6 && cy == last) ||
                    (cx == last && cy == 6)) {
                    continue;
                }
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        set(cx + dx, cy + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
                    }
                }
            }
        }

        // Held for masked(), which fills them once the mask is known, and the
        // one module beside them that is always dark.
        for (int bit = 0; bit < 15; ++bit) {
            for (const auto& [x, y] : format_places(bit, size)) {
                set(x, y, false);
            }
        }
        set(8, size - 8, true);

        if (code_.version >= 7) {
            const std::uint32_t version = version_bits(code_.version);
            for (int bit = 0; bit < 18; ++bit) {
                const bool dark = ((version >> bit) & 1U) != 0;
                set(size - 11 + bit % 3, bit / 3, dark);
                set(bit / 3, size - 11 + bit % 3, dark);
            }
        }
    }
};

}  // namespace detail

// How hard a masked symbol is to read, lower being better (7.8.3, Table 11):
// long runs, solid blocks, anything that looks like a finder, and too much of
// one colour. The light border counts as light beside a finder's likeness.
[[nodiscard]] inline int penalty(const Code& code)
{
    int score = 0;
    const int size = code.size;
    for (const bool rows : {true, false}) {
        const auto dark = [&](int line, int i) {
            return rows ? code.dark(i, line) : code.dark(line, i);
        };
        for (int line = 0; line < size; ++line) {
            int run = 1;
            for (int i = 1; i <= size; ++i) {
                if (i < size && dark(line, i) == dark(line, i - 1)) {
                    ++run;
                    continue;
                }
                if (run >= 5) {
                    score += 3 + (run - 5);
                }
                run = 1;
            }
            for (int i = 0; i + 7 <= size; ++i) {
                if (!(dark(line, i) && !dark(line, i + 1) && dark(line, i + 2) &&
                      dark(line, i + 3) && dark(line, i + 4) && !dark(line, i + 5) &&
                      dark(line, i + 6))) {
                    continue;
                }
                bool light_before = true;
                bool light_after = true;
                for (int n = 1; n <= 4; ++n) {
                    light_before = light_before && !dark(line, i - n);
                    light_after = light_after && !dark(line, i + 6 + n);
                }
                if (light_before || light_after) {
                    score += 40;
                }
            }
        }
    }

    int dark_count = 0;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const bool here = code.dark(x, y);
            dark_count += here ? 1 : 0;
            if (x + 1 < size && y + 1 < size && here == code.dark(x + 1, y) &&
                here == code.dark(x, y + 1) && here == code.dark(x + 1, y + 1)) {
                score += 3;
            }
        }
    }
    const int all = size * size;
    score += 10 * (std::abs(dark_count * 20 - all * 10) / all);
    return score;
}

// The smallest symbol at level M that holds the bytes, under the mask that
// scores best, or nothing when version 20 is too small. at_least and mask are
// for the tests, which have to see every version and every mask.
[[nodiscard]] inline std::optional<Code> encode(std::string_view bytes, int at_least = 1,
                                                std::optional<int> mask = std::nullopt)
{
    int version = at_least;
    while (version <= kMaxVersion &&
           bytes.size() > static_cast<std::size_t>(byte_capacity(version))) {
        ++version;
    }
    if (version > kMaxVersion) {
        return std::nullopt;
    }

    detail::Drawing drawing(version);
    drawing.place(detail::interleave(detail::data_codewords(bytes, version), version));
    if (mask.has_value()) {
        return drawing.masked(*mask);
    }
    Code best;
    int best_score = std::numeric_limits<int>::max();
    for (int candidate = 0; candidate < 8; ++candidate) {
        Code code = drawing.masked(candidate);
        if (const int score = penalty(code); score < best_score) {
            best_score = score;
            best = std::move(code);
        }
    }
    return best;
}

}  // namespace revenant::ui::qr
