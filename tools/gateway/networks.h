// Which networks revenant-gateway serves, decided from the machine's adapters.
//
// One listener for each eligible address and never 0.0.0.0. Eligible is a
// physical Ethernet or Wi-Fi adapter on a network Windows calls Private or
// Domain, or a ZeroTier adapter. Everything else is refused, other VPNs,
// virtual switches and loopback included.
//
// ZEROTIER IS KNOWN BY ITS DRIVER, zttap300, or by the adapter description
// "ZeroTier Virtual Port". Not by its name, which a user can change, and not by
// its address range, which every ZeroTier network chooses for itself. Windows
// often calls its network Public, so its profile is not looked at.
//
// THE PEER CHECK. A connection is served only when the peer is inside the
// on-link subnet of the address it arrived on, or inside a further network that
// the user listed (network_list.h). That list is empty
// until then, so a packet a router forwarded in from elsewhere fails whatever
// the router was told to forward. The server asks before the TLS handshake.
//
// The rules are pure functions over Adapter, so every kind of adapter is tested
// without having one.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "tools/gateway/private_network.h"

namespace revenant::gateway {

enum class NetworkKind : std::uint8_t { Lan, ZeroTier };

// "lan" or "zerotier", as the protocol and the pipe spell them.
[[nodiscard]] std::string_view network_name(NetworkKind kind);

enum class NetworkProfile : std::uint8_t { Unknown, Public, Private, Domain };

struct AdapterAddress {
    Ipv4 address = 0;
    std::uint8_t prefix = 0;
};

struct Adapter {
    std::string id;           // the interface GUID
    std::string name;         // what the user calls it
    std::string description;  // what the driver calls itself
    std::string driver;       // the service name, "zttap300", empty when unknown
    bool up = false;
    bool ethernet_or_wifi = false;
    // Real hardware and not something a hypervisor or a VPN made.
    bool physical = false;
    NetworkProfile profile = NetworkProfile::Unknown;
    std::vector<AdapterAddress> addresses;
};

struct ListenAddress {
    Ipv4 address = 0;
    std::uint8_t prefix = 32;
    NetworkKind network = NetworkKind::Lan;

    friend bool operator==(const ListenAddress&, const ListenAddress&) = default;
};

[[nodiscard]] bool is_zerotier(const Adapter& adapter);

// The addresses to listen on: LAN first, then ZeroTier, each in address order,
// so the same machine always gives the same list and a caller can compare two.
// Link-local, loopback, multicast and zero addresses are left out, and so is a
// prefix shorter than 8, whose "on-link" would be most of the internet.
[[nodiscard]] std::vector<ListenAddress> eligible_addresses(std::span<const Adapter> adapters);

// Whether a peer may be served on a connection that arrived on `local`, with
// `further` the networks listed beside its subnet. This computer's own address
// may; the network and broadcast addresses of either may not.
[[nodiscard]] bool peer_allowed(const ListenAddress& local, Ipv4 peer,
                                std::span<const PrivateNetwork> further);

// The machine's adapters now. Needs COM for the network profiles and
// initialises it itself, on any thread.
[[nodiscard]] Expected<std::vector<Adapter>> read_adapters();

// Calls on_change, from one thread of its own and one call at a time, when an
// address or a network profile changes, and once soon after it is made. Changes
// come in bursts and a call may be for nothing; the caller re-reads the adapters
// and compares. Profile changes have no cheap notification, so they are also
// looked for every few seconds.
//
// The destructor waits for a call that is running, so on_change must not destroy
// the watch or wait for the thread that does.
class NetworkWatch {
public:
    explicit NetworkWatch(std::function<void()> on_change);
    ~NetworkWatch();
    NetworkWatch(const NetworkWatch&) = delete;
    NetworkWatch& operator=(const NetworkWatch&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace revenant::gateway
