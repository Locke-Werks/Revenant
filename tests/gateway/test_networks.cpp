// Which addresses the gateway listens on and which peers it serves.
//
// The rules are tested on made-up adapters. Only the last two cases look at the
// machine they run on, and they assert nothing about what it has.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <objbase.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/networks.h"

namespace {

using namespace revenant::gateway;

[[nodiscard]] Ipv4 ip(const char* text)
{
    const auto parsed = parse_ipv4(text);
    REQUIRE(parsed.has_value());
    return *parsed;
}

[[nodiscard]] Adapter ethernet()
{
    Adapter a;
    a.id = "{00000000-0000-0000-0000-000000000001}";
    a.name = "Ethernet";
    a.description = "Intel(R) Ethernet Controller I225-V";
    a.driver = "e2fnexpress";
    a.up = true;
    a.ethernet_or_wifi = true;
    a.physical = true;
    a.profile = NetworkProfile::Private;
    a.addresses = {{ip("192.168.1.20"), 24}};
    return a;
}

[[nodiscard]] Adapter zerotier()
{
    Adapter a;
    a.id = "{00000000-0000-0000-0000-000000000002}";
    a.name = "ZeroTier One [c7c8172af1fd0665]";
    a.description = "ZeroTier Virtual Port";
    a.driver = "zttap300";
    a.up = true;
    a.ethernet_or_wifi = true;
    a.physical = false;
    a.profile = NetworkProfile::Private;
    a.addresses = {{ip("172.22.5.6"), 16}};
    return a;
}

[[nodiscard]] std::vector<ListenAddress> eligible(const Adapter& adapter)
{
    return eligible_addresses(std::vector<Adapter>{adapter});
}

}  // namespace

TEST_CASE("only the right adapters are listened on", "[gateway][networks]")
{
    enum class Want { Refused, Lan, ZeroTier };
    struct Case {
        const char* what;
        Adapter adapter;
        Want want;
    };
    const auto with = [](Adapter adapter, auto change) {
        change(adapter);
        return adapter;
    };
    const std::vector<Case> cases = {
        {"LAN Private", ethernet(), Want::Lan},
        {"LAN Domain", with(ethernet(), [](Adapter& a) { a.profile = NetworkProfile::Domain; }),
         Want::Lan},
        {"LAN Public", with(ethernet(), [](Adapter& a) { a.profile = NetworkProfile::Public; }),
         Want::Refused},
        {"LAN with no known profile",
         with(ethernet(), [](Adapter& a) { a.profile = NetworkProfile::Unknown; }), Want::Refused},
        {"Wi-Fi", with(ethernet(),
                       [](Adapter& a) {
                           a.name = "Wi-Fi";
                           a.description = "MediaTek Wi-Fi 6E MT7922";
                           a.driver = "mtkwl6ex";
                       }),
         Want::Lan},
        {"LAN with an unknown driver", with(ethernet(), [](Adapter& a) { a.driver.clear(); }),
         Want::Lan},
        {"LAN that is down", with(ethernet(), [](Adapter& a) { a.up = false; }), Want::Refused},
        {"hardware that is neither Ethernet nor Wi-Fi",
         with(ethernet(), [](Adapter& a) { a.ethernet_or_wifi = false; }), Want::Refused},

        {"ZeroTier", zerotier(), Want::ZeroTier},
        {"ZeroTier by driver alone",
         with(zerotier(), [](Adapter& a) { a.description = "Something else"; }), Want::ZeroTier},
        {"ZeroTier by driver in capitals", with(zerotier(),
                                                [](Adapter& a) {
                                                    a.description.clear();
                                                    a.driver = "ZTTAP300";
                                                }),
         Want::ZeroTier},
        {"ZeroTier by description alone", with(zerotier(), [](Adapter& a) { a.driver.clear(); }),
         Want::ZeroTier},
        {"a second ZeroTier adapter by description", with(zerotier(),
                                                          [](Adapter& a) {
                                                              a.driver.clear();
                                                              a.description =
                                                                  "ZeroTier Virtual Port #2";
                                                          }),
         Want::ZeroTier},
        {"renamed ZeroTier", with(zerotier(), [](Adapter& a) { a.name = "Shed"; }),
         Want::ZeroTier},
        {"ZeroTier that Windows calls Public",
         with(zerotier(), [](Adapter& a) { a.profile = NetworkProfile::Public; }), Want::ZeroTier},
        {"ZeroTier with no known profile",
         with(zerotier(), [](Adapter& a) { a.profile = NetworkProfile::Unknown; }),
         Want::ZeroTier},
        {"ZeroTier that is down", with(zerotier(), [](Adapter& a) { a.up = false; }),
         Want::Refused},

        {"another VPN merely named ZeroTier", with(zerotier(),
                                                   [](Adapter& a) {
                                                       a.name = "ZeroTier Virtual Port";
                                                       a.description = "TAP-Windows Adapter V9";
                                                       a.driver = "tap0901";
                                                   }),
         Want::Refused},
        {"a description that only starts like ZeroTier's",
         with(zerotier(),
              [](Adapter& a) {
                  a.description = "ZeroTier Virtual Portable";
                  a.driver = "other";
              }),
         Want::Refused},
        {"a VPN on a private network", with(ethernet(),
                                            [](Adapter& a) {
                                                a.name = "Tailscale";
                                                a.description = "Tailscale Tunnel";
                                                a.driver = "wintun";
                                                a.ethernet_or_wifi = false;
                                                a.physical = false;
                                            }),
         Want::Refused},
        {"Hyper-V vEthernet", with(ethernet(),
                                   [](Adapter& a) {
                                       a.name = "vEthernet (Default Switch)";
                                       a.description = "Hyper-V Virtual Ethernet Adapter";
                                       a.driver = "VMSNPXYMP";
                                       a.physical = false;
                                   }),
         Want::Refused},
        {"loopback", with(ethernet(),
                          [](Adapter& a) {
                              a.name = "Loopback Pseudo-Interface 1";
                              a.ethernet_or_wifi = false;
                              a.physical = false;
                              a.addresses = {{ip("127.0.0.1"), 8}};
                          }),
         Want::Refused},
    };
    for (const Case& c : cases) {
        INFO(c.what);
        const auto got = eligible(c.adapter);
        if (c.want == Want::Refused) {
            CHECK(got.empty());
            continue;
        }
        const auto network = c.want == Want::ZeroTier ? NetworkKind::ZeroTier : NetworkKind::Lan;
        const auto& address = c.adapter.addresses.front();
        CHECK(got == std::vector<ListenAddress>{{address.address, address.prefix, network}});
    }
}

TEST_CASE("addresses nobody should be served on are left out", "[gateway][networks]")
{
    struct Case {
        const char* address;
        std::uint8_t prefix;
        bool wanted;
    };
    const std::vector<Case> cases = {
        {"10.1.2.3", 8, true},         {"10.1.2.3", 7, false},     {"10.1.2.3", 0, false},
        {"10.1.2.3", 32, true},        {"10.1.2.3", 33, false},    {"169.254.10.1", 16, false},
        {"169.253.10.1", 16, true},    {"127.0.0.1", 8, false},    {"0.0.0.0", 24, false},
        {"224.0.0.1", 24, false},      {"239.1.1.1", 24, false},   {"240.0.0.1", 24, false},
        {"255.255.255.255", 32, false}, {"223.255.0.1", 24, true},
    };
    for (Adapter adapter : {ethernet(), zerotier()}) {
        for (const Case& c : cases) {
            INFO(adapter.name << " " << c.address << "/" << int{c.prefix});
            adapter.addresses = {{ip(c.address), c.prefix}};
            CHECK(eligible(adapter).empty() == !c.wanted);
        }
    }
}

TEST_CASE("the list has one order whatever order the adapters come in", "[gateway][networks]")
{
    Adapter lan = ethernet();
    lan.addresses = {{ip("192.168.1.30"), 24}, {ip("192.168.1.20"), 24}, {ip("192.168.1.30"), 24}};
    Adapter wifi = ethernet();
    wifi.addresses = {{ip("10.0.0.9"), 24}};
    Adapter zt = zerotier();
    zt.addresses = {{ip("10.0.0.1"), 24}};

    const std::vector<ListenAddress> want = {
        {ip("10.0.0.9"), 24, NetworkKind::Lan},
        {ip("192.168.1.20"), 24, NetworkKind::Lan},
        {ip("192.168.1.30"), 24, NetworkKind::Lan},
        {ip("10.0.0.1"), 24, NetworkKind::ZeroTier},
    };
    CHECK(eligible_addresses(std::vector<Adapter>{zt, lan, wifi}) == want);
    CHECK(eligible_addresses(std::vector<Adapter>{wifi, zt, lan}) == want);
    CHECK(eligible_addresses({}).empty());
}

TEST_CASE("a peer is served only from the subnet it arrived on", "[gateway][networks]")
{
    struct Case {
        const char* local;
        std::uint8_t prefix;
        const char* peer;
        bool allowed;
    };
    const std::vector<Case> cases = {
        {"192.168.1.20", 24, "192.168.1.77", true},
        {"192.168.1.20", 24, "192.168.1.1", true},
        {"192.168.1.20", 24, "192.168.1.254", true},
        {"192.168.1.20", 24, "192.168.2.77", false},
        {"192.168.1.20", 24, "203.0.113.9", false},
        {"192.168.1.20", 24, "127.0.0.1", false},
        {"192.168.1.20", 24, "0.0.0.0", false},
        {"192.168.1.20", 24, "192.168.1.0", false},
        {"192.168.1.20", 24, "192.168.1.255", false},
        // This computer itself.
        {"192.168.1.20", 24, "192.168.1.20", true},
        // The subnet is the prefix's and not the octet's.
        {"172.22.5.6", 16, "172.22.200.255", true},
        {"172.22.5.6", 16, "172.22.0.0", false},
        {"172.22.5.6", 16, "172.22.255.255", false},
        {"172.22.5.6", 16, "172.23.0.1", false},
        {"10.0.0.129", 25, "10.0.0.127", false},
        {"10.0.0.129", 25, "10.0.0.128", false},
        {"10.0.0.129", 25, "10.0.0.130", true},
        {"10.0.0.1", 30, "10.0.0.2", true},
        {"10.0.0.1", 30, "10.0.0.3", false},
        {"10.0.0.1", 30, "10.0.0.4", false},
        // Two hosts and no network or broadcast address.
        {"10.0.0.4", 31, "10.0.0.5", true},
        {"10.0.0.5", 31, "10.0.0.4", true},
        {"10.0.0.5", 31, "10.0.0.6", false},
        {"10.0.0.5", 32, "10.0.0.5", true},
        {"10.0.0.5", 32, "10.0.0.4", false},
        // Never listened on, and refused here too.
        {"10.0.0.5", 7, "10.0.0.6", false},
        {"10.0.0.5", 0, "203.0.113.9", false},
        {"10.0.0.5", 33, "10.0.0.5", false},
    };
    for (const Case& c : cases) {
        INFO(c.local << "/" << int{c.prefix} << " from " << c.peer);
        CHECK(peer_allowed({ip(c.local), c.prefix, NetworkKind::Lan}, ip(c.peer), {}) == c.allowed);
        CHECK(peer_allowed({ip(c.local), c.prefix, NetworkKind::ZeroTier}, ip(c.peer), {}) ==
              c.allowed);
    }
}

TEST_CASE("a peer from a listed network is served and no other", "[gateway][networks]")
{
    const ListenAddress local{ip("192.168.1.20"), 24, NetworkKind::Lan};
    const std::vector<PrivateNetwork> further = {{ip("10.20.0.0"), 16}, {ip("10.99.0.7"), 32}};
    struct Case {
        const char* peer;
        bool allowed;
    };
    const std::vector<Case> cases = {
        {"10.20.59.164", true},  {"10.20.0.1", true},      {"10.20.255.254", true},
        {"10.20.0.0", false},    {"10.20.255.255", false}, {"10.19.255.254", false},
        {"10.21.0.1", false},    {"10.99.0.7", true},      {"10.99.0.8", false},
        {"192.168.1.77", true},  {"192.168.1.255", false}, {"192.168.2.77", false},
        {"203.0.113.9", false},
    };
    for (const Case& c : cases) {
        INFO(c.peer);
        CHECK(peer_allowed(local, ip(c.peer), further) == c.allowed);
    }
    // An address that is never listened on serves nobody, whatever is listed.
    CHECK_FALSE(peer_allowed({ip("192.168.1.20"), 0, NetworkKind::Lan}, ip("10.20.0.1"), further));
}

TEST_CASE("IPv4 text is read strictly and written plainly", "[gateway][networks]")
{
    CHECK(parse_ipv4("192.0.2.24") == Ipv4{0xC0000218});
    CHECK(parse_ipv4("0.0.0.0") == Ipv4{0});
    CHECK(parse_ipv4("255.255.255.255") == Ipv4{0xFFFFFFFF});
    CHECK(ipv4_text(0xC0000218) == "192.0.2.24");
    CHECK(ipv4_text(0) == "0.0.0.0");
    for (const char* bad : {"", "1", "1.2.3", "1.2.3.", "1.2.3.4.", "1.2.3.4.5", ".1.2.3", "1..2.3",
                            "256.1.1.1", "1.2.3.1000", "01.2.3.4", "1.2.3.04", " 1.2.3.4",
                            "1.2.3.4 ", "1.2.3.-4", "+1.2.3.4", "0x1.2.3.4", "a.b.c.d", "::1"}) {
        INFO(bad);
        CHECK_FALSE(parse_ipv4(bad).has_value());
    }
}

TEST_CASE("network names are the protocol's", "[gateway][networks]")
{
    CHECK(network_name(NetworkKind::Lan) == "lan");
    CHECK(network_name(NetworkKind::ZeroTier) == "zerotier");
}

TEST_CASE("this machine's adapters can be read", "[gateway][networks]")
{
    const auto adapters = read_adapters();
    REQUIRE(adapters.has_value());
    for (const Adapter& adapter : *adapters) {
        CHECK_FALSE(adapter.id.empty());
    }

    // And on a thread that already has COM as a single-threaded apartment.
    std::thread([] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        CHECK(SUCCEEDED(com));
        CHECK(read_adapters().has_value());
        CoUninitialize();
    }).join();
}

TEST_CASE("a network watch stops with its callbacks in flight", "[gateway][networks]")
{
    // Every watch is told once soon after it is made, so destroying at once
    // lands on the system's callbacks, and destroying a moment later lands on
    // the call to on_change.
    for (int round = 0; round < 40; ++round) {
        auto alive = std::make_unique<std::atomic<bool>>(true);
        std::atomic<int> late{0};
        {
            const NetworkWatch watch([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                if (!alive->load()) {
                    ++late;
                }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(round % 4));
        }
        alive->store(false);
        CHECK(late.load() == 0);
    }

    std::atomic<int> calls{0};
    const NetworkWatch watch([&] { ++calls; });
    for (int i = 0; i < 500 && calls.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(calls.load() > 0);
}
