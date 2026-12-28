// The gateway's two inbound firewall rules, written by the installer's hook
// through `revenant-gateway firewall add` and taken away by `firewall remove`.
//
//   LAN       this executable, TCP on the gateway's port, Private and Domain
//             profiles, remote address LocalSubnet.
//   ZeroTier  the same executable, port and remote address, on every profile
//             but only on the ZeroTier interfaces, which Windows often calls
//             Public. Written only while such an adapter exists: a rule with no
//             interface would cover them all.
//
// Both also name the further networks given to `firewall add`. Given none, it
// keeps the ones already in the rules, so an upgrade does not lose them. It does
// not read the user's list (network_list.h): any program of that user can change
// it, and an elevated process must not widen a rule on its word.
//
// THE FIREWALL IS BEHIND AN INTERFACE because a test must never change the
// firewall of the machine it runs on. windows_firewall() is the one real
// implementation, over INetFwPolicy2; add, remove and check are tested on a
// fake.
//
// Adding is safe to repeat: rules under our names are replaced, never doubled.
// Removing takes away only rules under our names.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/error.h"
#include "tools/gateway/networks.h"

namespace revenant::gateway {

inline constexpr char kLanRuleName[] = "Revenant gateway (local network)";
inline constexpr char kZeroTierRuleName[] = "Revenant gateway (ZeroTier)";

struct FirewallRule {
    std::string name;
    std::string description;
    std::string program;  // full path, UTF-8
    std::uint16_t port = 0;
    bool private_profile = false;
    bool domain_profile = false;
    bool public_profile = false;
    std::string remote_addresses;         // "LocalSubnet", then any further networks
    std::vector<std::string> interfaces;  // adapter names; empty is every one
    bool enabled = true;
    bool allow = true;
    bool inbound = true;

    friend bool operator==(const FirewallRule&, const FirewallRule&) = default;
};

class Firewall {
public:
    virtual ~Firewall() = default;
    // Whether it is switched on for any network the computer is on now.
    [[nodiscard]] virtual Expected<bool> on() = 0;
    // Every rule with this name; Windows allows several.
    [[nodiscard]] virtual Expected<std::vector<FirewallRule>> find(const std::string& name) = 0;
    [[nodiscard]] virtual Status add(const FirewallRule& rule) = 0;
    // Removes every rule with this name. Succeeds when there is none.
    [[nodiscard]] virtual Status remove(const std::string& name) = 0;
};

// INetFwPolicy2. Reading works for anyone; add and remove need elevation.
[[nodiscard]] Expected<std::unique_ptr<Firewall>> windows_firewall();

// The rules this machine should have.
[[nodiscard]] std::vector<FirewallRule> wanted_rules(const std::string& program,
                                                     std::uint16_t port,
                                                     std::span<const Adapter> adapters,
                                                     std::span<const PrivateNetwork> further = {});

[[nodiscard]] Status add_rules(Firewall& firewall, const std::string& program, std::uint16_t port,
                               std::span<const Adapter> adapters,
                               std::span<const PrivateNetwork> further = {});
[[nodiscard]] Status remove_rules(Firewall& firewall);

// Whether each way in is open. All of them are while the firewall is off, when
// no rule is needed.
struct FirewallState {
    bool lan = false;
    // Nothing when there is no ZeroTier adapter to need a rule.
    std::optional<bool> zerotier;
    // Whether the rules let in every further network too. Nothing when none is
    // listed.
    std::optional<bool> networks;

    friend bool operator==(const FirewallState&, const FirewallState&) = default;
};

// Whether enabled rules let this program be reached on this port. A rule for
// another path (an older install) or another port does not count, nor does a
// ZeroTier rule that leaves out one of the ZeroTier adapters. An enabled block
// rule under the same name makes the answer no.
[[nodiscard]] Expected<FirewallState> check_rules(Firewall& firewall, const std::string& program,
                                                  std::uint16_t port,
                                                  std::span<const Adapter> adapters,
                                                  std::span<const PrivateNetwork> further = {});

// `revenant-gateway firewall add [NETWORK...]|remove`, with `further` the
// networks named. 0 on success, 1 with a sentence on
// stderr, 2 for a word it does not know.
[[nodiscard]] int firewall_command(const std::string& verb, const std::string& program,
                                   std::uint16_t port, Firewall& firewall,
                                   std::span<const Adapter> adapters,
                                   std::span<const PrivateNetwork> further = {});

}  // namespace revenant::gateway
