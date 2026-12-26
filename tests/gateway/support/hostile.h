// Text as a broken file or a sender who means harm would supply it, and what has
// to hold for whatever the gateway makes of it.

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "models/memory_import.h"
#include "tools/gateway/arguments.h"

namespace revenant::gateway::test {

// Not UTF-8 in every way there is: a lone byte, an overlong slash, half of a
// surrogate pair, a character past the last one, and one cut short. Then control
// characters, what would end a JSON string or open a tag, and a great length.
[[nodiscard]] inline std::string hostile(std::size_t length = 100'000)
{
    std::string out = "\xFF\xC0\xAF\xED\xA0\x80\xF4\x90\x80\x80\xE2\x82";
    out.push_back('\0');
    out += "\x1B[2J\r\n\x7F\xC2\x85\"},{\\\"<script>";
    while (out.size() < length) {
        out += "\xE2\x82\xAC";
    }
    return out;
}

inline void check_sound(std::string_view json, std::size_t most)
{
    CHECK(json.size() < most);
    CHECK(as_args(json).has_value());
    CHECK(ui::import_detail::valid_utf8(json));
    CHECK(std::ranges::none_of(json, [](char c) { return static_cast<unsigned char>(c) < 0x20; }));
}

}  // namespace revenant::gateway::test
