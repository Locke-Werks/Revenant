// One further network that may connect to the gateway, as "10.20.0.0/16".
//
// The gateway serves the subnets its own adapters are on. A network that is
// routed in from elsewhere, ZeroTier running on the router for one, is served
// only when it is on a list that is empty until somebody adds to it
// (network_list.h).
//
// PRIVATE RANGES ONLY: 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16 and
// 100.64.0.0/10, and nothing wider than a /10. An address of the internet can
// therefore never be listed, by editing the file included, because whatever
// reads the list reads it through here.
//
// The desktop's page checks what is typed with the same function. That is a
// program with another C runtime, so this header holds nothing that links.

#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace revenant::gateway {

// Host byte order, so 192.0.2.24 is 0xC0000218.
using Ipv4 = std::uint32_t;

[[nodiscard]] inline std::optional<Ipv4> parse_ipv4(std::string_view text)
{
    Ipv4 out = 0;
    std::size_t at = 0;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (at >= text.size() || text[at] != '.') {
                return std::nullopt;
            }
            ++at;
        }
        const std::size_t begin = at;
        std::uint32_t value = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && at - begin < 3) {
            value = value * 10 + static_cast<std::uint32_t>(text[at] - '0');
            ++at;
        }
        const std::size_t digits = at - begin;
        // A leading zero is octal to some readers and decimal to others, so
        // the same text could name two addresses.
        if (digits == 0 || value > 255 || (digits > 1 && text[begin] == '0')) {
            return std::nullopt;
        }
        out = (out << 8) | value;
    }
    if (at != text.size()) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] inline std::string ipv4_text(Ipv4 address)
{
    return std::to_string(address >> 24) + "." + std::to_string((address >> 16) & 0xFF) + "." +
           std::to_string((address >> 8) & 0xFF) + "." + std::to_string(address & 0xFF);
}

// prefix is 0 to 32.
[[nodiscard]] constexpr std::uint32_t prefix_mask(std::uint8_t prefix)
{
    return prefix == 0 ? 0U : 0xFFFFFFFFU << (32 - prefix);
}

struct PrivateNetwork {
    Ipv4 address = 0;  // with no bit set past the prefix
    std::uint8_t prefix = 32;

    [[nodiscard]] constexpr bool contains(Ipv4 other) const
    {
        return (other & prefix_mask(prefix)) == address;
    }
    [[nodiscard]] constexpr Ipv4 last() const { return address | ~prefix_mask(prefix); }

    friend auto operator<=>(const PrivateNetwork&, const PrivateNetwork&) = default;
};

[[nodiscard]] inline std::string network_text(const PrivateNetwork& network)
{
    return ipv4_text(network.address) + "/" + std::to_string(int{network.prefix});
}

inline constexpr std::uint8_t kShortestListedPrefix = 10;
inline constexpr std::size_t kMostNetworks = 32;

struct ParsedNetwork {
    std::optional<PrivateNetwork> network;
    std::string problem;  // a sentence, when there is no network
};

// Spaces round it are ignored. `loopback` takes networks inside 127.0.0.0/8 too,
// for a gateway that listens on 127.0.0.1 and nothing else.
[[nodiscard]] inline ParsedNetwork parse_private_network(std::string_view text,
                                                         bool loopback = false)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    const std::size_t slash = text.find('/');
    const std::optional<Ipv4> address = parse_ipv4(text.substr(0, slash));
    if (!address) {
        return {{}, "Write a network as an address, a slash and a length, like 10.20.0.0/16."};
    }
    if (slash == std::string_view::npos) {
        return {{}, "The length is missing. " + ipv4_text(*address) +
                        "/32 is that one device, and a network is like 10.20.0.0/16."};
    }
    const std::string_view digits = text.substr(slash + 1);
    int prefix = 0;
    for (const char c : digits) {
        prefix = c >= '0' && c <= '9' && prefix <= 32 ? prefix * 10 + (c - '0') : 99;
    }
    if (digits.empty() || prefix > 32 || (digits.size() > 1 && digits.front() == '0')) {
        return {{}, "The length after the slash has to be a whole number from " +
                        std::to_string(int{kShortestListedPrefix}) + " to 32."};
    }
    if (prefix < kShortestListedPrefix) {
        return {{}, "That is too wide. The length after the slash has to be " +
                        std::to_string(int{kShortestListedPrefix}) + " or more."};
    }
    const auto length = static_cast<std::uint8_t>(prefix);
    const PrivateNetwork network{*address & prefix_mask(length), length};
    constexpr std::array<PrivateNetwork, 4> kPrivate{{
        {0x0A000000U, 8}, {0xAC100000U, 12}, {0xC0A80000U, 16}, {0x64400000U, 10}}};
    bool inside = loopback && network.address >> 24 == 127;
    for (const PrivateNetwork& range : kPrivate) {
        inside = inside || (range.contains(network.address) && range.contains(network.last()));
    }
    if (!inside) {
        return {{}, "Only private networks can be allowed: those inside 10.0.0.0/8, "
                    "172.16.0.0/12, 192.168.0.0/16 or 100.64.0.0/10."};
    }
    if (network.address != *address) {
        return {{}, ipv4_text(*address) + " is one address inside a network. The network is " +
                        network_text(network) + "."};
    }
    return {network, {}};
}

}  // namespace revenant::gateway
