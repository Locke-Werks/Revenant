// render/qr_code.h, held to the numbers ISO/IEC 18004 prints and read back by
// a decoder written here.
//
// The decoder shares nothing with the encoder but the symbol: it has its own
// field arithmetic, its own map of the function patterns and its own block
// table, so a mistake in the encoder's is not repeated in the check. A code
// that is wrong still looks like a code, and the only other way to find out is
// somebody holding a phone up to it.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "render/qr_code.h"

namespace qr = revenant::ui::qr;

namespace {

// Level M's blocks as Table 9 writes them: error correction codewords a
// block, then how many blocks of how many data codewords, twice.
struct Blocks {
    int ecc;
    int short_count;
    int short_data;
    int long_count;
};

constexpr std::array<Blocks, 20> kTable9{{
    {10, 1, 16, 0}, {16, 1, 28, 0}, {26, 1, 44, 0}, {18, 2, 32, 0}, {24, 2, 43, 0},
    {16, 4, 27, 0}, {18, 4, 31, 0}, {22, 2, 38, 2}, {22, 3, 36, 2}, {26, 4, 43, 1},
    {30, 1, 50, 4}, {22, 6, 36, 2}, {22, 8, 37, 1}, {24, 4, 40, 5}, {24, 5, 41, 5},
    {28, 7, 45, 3}, {28, 10, 46, 1}, {26, 9, 43, 4}, {26, 3, 44, 11}, {26, 3, 41, 13},
}};

// Table 7's byte capacities at level M.
constexpr std::array<int, 20> kByteCapacity{14,  26,  42,  62,  84,  106, 122, 152, 180, 213,
                                            251, 287, 331, 362, 412, 450, 504, 560, 624, 666};

// Annex C, Table C.1: level M under masks 0 to 7, after the fixed pattern.
constexpr std::array<std::uint32_t, 8> kFormatM{
    0b101010000010010, 0b101000100100101, 0b101111001111100, 0b101101101001011,
    0b100010111111001, 0b100000011001110, 0b100111110010111, 0b100101010100000};

struct Tables {
    std::array<int, 256> power{};
    std::array<int, 256> log{};
    Tables()
    {
        int value = 1;
        for (int i = 0; i < 255; ++i) {
            power[static_cast<std::size_t>(i)] = value;
            log[static_cast<std::size_t>(value)] = i;
            value *= 2;
            if (value > 255) {
                value ^= 285;
            }
        }
    }
};

// Whether a received block is a codeword: its polynomial is zero at every
// root of the generator.
[[nodiscard]] bool syndromes_are_zero(const std::vector<std::uint8_t>& block, int ecc)
{
    static const Tables gf;
    for (int root = 0; root < ecc; ++root) {
        int sum = 0;
        for (const std::uint8_t codeword : block) {
            if (sum != 0) {
                sum = gf.power[static_cast<std::size_t>(
                    (gf.log[static_cast<std::size_t>(sum)] + root) % 255)];
            }
            sum ^= codeword;
        }
        if (sum != 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<int> alignment_centres(int version)
{
    if (version == 1) {
        return {};
    }
    // Annex E is evenly spaced back from the far edge with the first gap
    // taking what is left, which is how a decoder without the table gets it.
    const int count = version / 7 + 2;
    const int last = 4 * version + 10;
    const int step = (last - 6 + (count - 1) * 2 - 1) / ((count - 1) * 2) * 2;
    std::vector<int> centres(static_cast<std::size_t>(count), 6);
    for (int i = count - 1; i > 0; --i) {
        centres[static_cast<std::size_t>(i)] = last - (count - 1 - i) * step;
    }
    return centres;
}

[[nodiscard]] bool is_function(int version, int x, int y)
{
    const int size = 17 + 4 * version;
    if (x == 6 || y == 6) {
        return true;
    }
    if ((x < 9 && y < 9) || (x >= size - 8 && y < 9) || (x < 9 && y >= size - 8)) {
        return true;
    }
    if (version >= 7 && ((x >= size - 11 && y < 6) || (y >= size - 11 && x < 6))) {
        return true;
    }
    const std::vector<int> centres = alignment_centres(version);
    for (const int cy : centres) {
        for (const int cx : centres) {
            const bool on_finder = (cx == 6 && cy == 6) || (cx == 6 && cy == size - 7) ||
                                   (cx == size - 7 && cy == 6);
            if (!on_finder && std::abs(x - cx) <= 2 && std::abs(y - cy) <= 2) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool turned_over(int mask, int i, int j)
{
    // i the row and j the column, as Table 10 has them.
    const std::array<int, 8> conditions{
        (i + j) % 2,           i % 2,
        j % 3,                 (i + j) % 3,
        (i / 2 + j / 3) % 2,   i * j % 2 + i * j % 3,
        (i * j % 2 + i * j % 3) % 2, ((i + j) % 2 + i * j % 3) % 2};
    return conditions[static_cast<std::size_t>(mask)] == 0;
}

struct Decoded {
    int mask = -1;
    std::string text;
};

// Reads a symbol, or says nothing when any part of it is not as the standard
// has it.
[[nodiscard]] std::optional<Decoded> decode(const qr::Code& code)
{
    const int size = code.size;
    const int version = (size - 17) / 4;
    const auto bit = [&](int x, int y) { return code.dark(x, y) ? 1U : 0U; };

    // Both copies of the format, most significant bit first.
    std::uint32_t first = 0;
    for (const auto& [x, y] : std::initializer_list<std::pair<int, int>>{
             {0, 8}, {1, 8}, {2, 8}, {3, 8}, {4, 8}, {5, 8}, {7, 8}, {8, 8},
             {8, 7}, {8, 5}, {8, 4}, {8, 3}, {8, 2}, {8, 1}, {8, 0}}) {
        first = first * 2 + bit(x, y);
    }
    std::uint32_t second = 0;
    for (int y = size - 1; y >= size - 7; --y) {
        second = second * 2 + bit(8, y);
    }
    for (int x = size - 8; x < size; ++x) {
        second = second * 2 + bit(x, 8);
    }
    if (first != second || bit(8, size - 8) != 1) {
        return std::nullopt;
    }
    Decoded out;
    for (std::size_t mask = 0; mask < kFormatM.size(); ++mask) {
        if (kFormatM[mask] == first) {
            out.mask = static_cast<int>(mask);
        }
    }
    if (out.mask < 0) {
        return std::nullopt;
    }

    std::vector<std::uint8_t> codewords;
    unsigned held = 0;
    int held_bits = 0;
    int direction = -1;
    int y = size - 1;
    for (int x = size - 1; x > 0; x -= 2) {
        if (x == 6) {
            x = 5;
        }
        for (; y >= 0 && y < size; y += direction) {
            for (int column = x; column > x - 2; --column) {
                if (is_function(version, column, y)) {
                    continue;
                }
                held = held * 2 + (bit(column, y) ^ (turned_over(out.mask, y, column) ? 1U : 0U));
                if (++held_bits == 8) {
                    codewords.push_back(static_cast<std::uint8_t>(held));
                    held = 0;
                    held_bits = 0;
                }
            }
        }
        direction = -direction;
        y += direction;
    }

    const Blocks& table = kTable9[static_cast<std::size_t>(version - 1)];
    const int blocks = table.short_count + table.long_count;
    const int data_total = blocks * table.short_data + table.long_count;
    if (codewords.size() != static_cast<std::size_t>(data_total + blocks * table.ecc)) {
        return std::nullopt;
    }
    std::vector<std::vector<std::uint8_t>> parts(static_cast<std::size_t>(blocks));
    std::size_t next = 0;
    for (int i = 0; i < table.short_data; ++i) {
        for (auto& part : parts) {
            part.push_back(codewords[next++]);
        }
    }
    for (int b = table.short_count; b < blocks; ++b) {
        parts[static_cast<std::size_t>(b)].push_back(codewords[next++]);
    }
    std::vector<std::uint8_t> data;
    for (const auto& part : parts) {
        data.insert(data.end(), part.begin(), part.end());
    }
    for (int i = 0; i < table.ecc; ++i) {
        for (auto& part : parts) {
            part.push_back(codewords[next++]);
        }
    }
    for (const auto& part : parts) {
        if (!syndromes_are_zero(part, table.ecc)) {
            return std::nullopt;
        }
    }

    std::size_t at = 0;
    const auto take = [&](int bits) {
        unsigned value = 0;
        for (int i = 0; i < bits; ++i, ++at) {
            value = value * 2 + ((static_cast<unsigned>(data[at / 8]) >> (7U - at % 8U)) & 1U);
        }
        return value;
    };
    if (take(4) != 4) {
        return std::nullopt;
    }
    const unsigned count = take(version < 10 ? 8 : 16);
    if (count > data.size()) {
        return std::nullopt;
    }
    for (unsigned i = 0; i < count; ++i) {
        out.text.push_back(static_cast<char>(take(8)));
    }
    if (take(4) != 0) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::string some_text(std::size_t length)
{
    constexpr std::string_view kLetters = "revenant://pair?code=ABCDEF0123456789-_~%";
    std::string text;
    for (std::size_t i = 0; i < length; ++i) {
        text.push_back(kLetters[(i * 7 + i / 11) % kLetters.size()]);
    }
    return text;
}

}  // namespace

// Annex I: "01234567" at 1-M. Rejects a generator built from the wrong first
// root, which corrects nothing and draws a code that looks no different.
TEST_CASE("the standard's worked example has the standard's error correction", "[qr]")
{
    const std::vector<std::uint8_t> data{0x10, 0x20, 0x0C, 0x56, 0x61, 0x80, 0xEC, 0x11,
                                         0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11};
    const std::vector<std::uint8_t> ecc{0xA5, 0x24, 0xD4, 0xC1, 0xED,
                                        0x36, 0xC7, 0x87, 0x2C, 0x55};
    CHECK(qr::ecc_codewords(data, 10) == ecc);
}

TEST_CASE("format information matches Annex C for level M", "[qr]")
{
    for (int mask = 0; mask < 8; ++mask) {
        CAPTURE(mask);
        CHECK(qr::format_bits(mask) == kFormatM[static_cast<std::size_t>(mask)]);
    }
}

TEST_CASE("version information matches Annex D", "[qr]")
{
    CHECK(qr::version_bits(7) == 0b000111110010010100U);
    CHECK(qr::version_bits(8) == 0x085BCU);
    CHECK(qr::version_bits(9) == 0x09A99U);
    CHECK(qr::version_bits(10) == 0x0A4D3U);
}

// The bits have to be in the symbol as well as right: both copies, one of them
// the other turned over the diagonal.
TEST_CASE("version 7 carries its version information twice", "[qr]")
{
    const auto code = qr::encode("x", 7);
    REQUIRE(code.has_value());
    REQUIRE(code->size == 45);
    std::uint32_t above = 0;
    std::uint32_t beside = 0;
    for (int bit = 17; bit >= 0; --bit) {
        above = above * 2 + (code->dark(34 + bit % 3, bit / 3) ? 1U : 0U);
        beside = beside * 2 + (code->dark(bit / 3, 34 + bit % 3) ? 1U : 0U);
    }
    CHECK(above == 0x07C94U);
    CHECK(beside == 0x07C94U);
}

TEST_CASE("capacities are Table 7's", "[qr]")
{
    for (int version = 1; version <= qr::kMaxVersion; ++version) {
        CAPTURE(version);
        const int capacity = kByteCapacity[static_cast<std::size_t>(version - 1)];
        CHECK(qr::byte_capacity(version) == capacity);

        const auto full = qr::encode(some_text(static_cast<std::size_t>(capacity)));
        REQUIRE(full.has_value());
        CHECK(full->version == version);
    }
    CHECK_FALSE(qr::encode(some_text(667)).has_value());
}

TEST_CASE("every version under every mask reads back", "[qr]")
{
    for (int version = 1; version <= qr::kMaxVersion; ++version) {
        const int capacity = kByteCapacity[static_cast<std::size_t>(version - 1)];
        for (int mask = 0; mask < 8; ++mask) {
            CAPTURE(version, mask);
            // Full, and one with pad codewords in it.
            for (const int length : {capacity, capacity / 2}) {
                const std::string text = some_text(static_cast<std::size_t>(length));
                const auto code = qr::encode(text, version, mask);
                REQUIRE(code.has_value());
                REQUIRE(code->version == version);
                const auto read = decode(*code);
                REQUIRE(read.has_value());
                CHECK(read->mask == mask);
                CHECK(read->text == text);
            }
        }
    }
}

TEST_CASE("bytes past ASCII and an empty text read back", "[qr]")
{
    std::string every;
    for (int i = 0; i < 256; ++i) {
        every.push_back(static_cast<char>(i));
    }
    for (const std::string& text : {every, std::string()}) {
        const auto code = qr::encode(text);
        REQUIRE(code.has_value());
        const auto read = decode(*code);
        REQUIRE(read.has_value());
        CHECK(read->text == text);
    }
}

// Rejects an encoder that scores the masks and then keeps the wrong one.
TEST_CASE("the mask chosen is the one with the lowest penalty", "[qr]")
{
    const std::string text = some_text(200);
    const auto chosen = qr::encode(text);
    REQUIRE(chosen.has_value());
    for (int mask = 0; mask < 8; ++mask) {
        const auto other = qr::encode(text, 1, mask);
        REQUIRE(other.has_value());
        CHECK(qr::penalty(*chosen) <= qr::penalty(*other));
    }
}

// The four features of Table 11 on symbols small enough to count by hand.
TEST_CASE("penalties count as Table 11 has them", "[qr]")
{
    qr::Code blank;
    blank.size = 6;
    blank.modules.assign(36, 0);
    // Twelve lines of six: 12 * 4. Twenty five blocks of two by two: 25 * 3.
    // All light is 50% off even: 10 * 10.
    CHECK(qr::penalty(blank) == 48 + 75 + 100);

    // One row holding a finder's likeness costs 40. Taking its middle module
    // out also makes a run of seven light ones down that column, which is 5,
    // and moves the balance a step further from even, which is 10.
    qr::Code finder;
    finder.size = 7;
    finder.modules.assign(49, 0);
    for (const int x : {0, 2, 3, 4, 6}) {
        finder.modules[finder.at(x, 3)] = 1;
    }
    qr::Code without = finder;
    without.modules[without.at(3, 3)] = 0;
    CHECK(qr::penalty(finder) - qr::penalty(without) == 40 - 5 - 10);
}

// One flipped module has to be caught, or the round trips above prove nothing.
TEST_CASE("the decoder refuses a damaged symbol", "[qr]")
{
    auto code = qr::encode(some_text(50));
    REQUIRE(code.has_value());
    code->modules[code->at(code->size - 1, code->size - 1)] ^= 1U;
    CHECK_FALSE(decode(*code).has_value());
}
