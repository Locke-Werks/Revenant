// The gateway's firewall rules, on a firewall that is a vector.
//
// Nothing here calls windows_firewall(): a test must not be one mistake away
// from changing the firewall of the machine it runs on.

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/firewall.h"

namespace {

using namespace revenant::gateway;
using revenant::Expected;
using revenant::Status;

constexpr std::uint16_t kPort = 17702;
const std::string kProgram = "C:\\Program Files\\Revenant\\revenant-gateway.exe";

class FakeFirewall final : public Firewall {
public:
    Expected<bool> on() override { return is_on; }

    Expected<std::vector<FirewallRule>> find(const std::string& name) override
    {
        if (fail_find) {
            return revenant::fail("find refused");
        }
        std::vector<FirewallRule> out;
        std::ranges::copy_if(rules, std::back_inserter(out),
                             [&](const FirewallRule& rule) { return rule.name == name; });
        return out;
    }

    Status add(const FirewallRule& rule) override
    {
        if (fail_add) {
            return revenant::fail("add refused");
        }
        // As Windows does, a second rule of the same name sits beside the first.
        rules.push_back(rule);
        return {};
    }

    Status remove(const std::string& name) override
    {
        removed.push_back(name);
        if (fail_remove == name) {
            return revenant::fail("remove refused");
        }
        std::erase_if(rules, [&](const FirewallRule& rule) { return rule.name == name; });
        return {};
    }

    std::vector<FirewallRule> rules;
    std::vector<std::string> removed;
    bool is_on = true;
    bool fail_find = false;
    bool fail_add = false;
    std::string fail_remove;
};

[[nodiscard]] Adapter lan_adapter()
{
    Adapter a;
    a.name = "Ethernet";
    a.description = "Intel(R) Ethernet Controller I225-V";
    a.up = true;
    a.ethernet_or_wifi = true;
    a.physical = true;
    a.profile = NetworkProfile::Private;
    return a;
}

[[nodiscard]] Adapter zerotier_adapter(std::string name = "ZeroTier One [c7c8172af1fd0665]")
{
    Adapter a;
    a.name = std::move(name);
    a.description = "ZeroTier Virtual Port";
    a.driver = "zttap300";
    a.up = true;
    return a;
}

const std::vector<Adapter> kLanOnly = {lan_adapter()};
const std::vector<Adapter> kBoth = {lan_adapter(), zerotier_adapter()};

[[nodiscard]] FirewallState state_of(Firewall& firewall, const std::vector<Adapter>& adapters,
                                     const std::string& program = kProgram,
                                     std::uint16_t port = kPort)
{
    const auto state = check_rules(firewall, program, port, adapters);
    REQUIRE(state.has_value());
    return *state;
}

}  // namespace

TEST_CASE("the wanted rules are as narrow as the header says", "[gateway][firewall]")
{
    const auto rules = wanted_rules(kProgram, kPort, kBoth);
    REQUIRE(rules.size() == 2);

    const FirewallRule& lan = rules[0];
    CHECK(lan.name == kLanRuleName);
    CHECK(lan.program == kProgram);
    CHECK(lan.port == kPort);
    CHECK(lan.private_profile);
    CHECK(lan.domain_profile);
    CHECK_FALSE(lan.public_profile);
    CHECK(lan.remote_addresses == "LocalSubnet");
    CHECK(lan.interfaces.empty());
    CHECK((lan.enabled && lan.allow && lan.inbound));

    const FirewallRule& zerotier = rules[1];
    CHECK(zerotier.name == kZeroTierRuleName);
    CHECK(zerotier.program == kProgram);
    CHECK(zerotier.port == kPort);
    CHECK((zerotier.private_profile && zerotier.domain_profile && zerotier.public_profile));
    CHECK(zerotier.remote_addresses == "LocalSubnet");
    CHECK(zerotier.interfaces == std::vector<std::string>{"ZeroTier One [c7c8172af1fd0665]"});
    CHECK((zerotier.enabled && zerotier.allow && zerotier.inbound));

    // Windows keeps rules as text split by this character and refuses it.
    for (const FirewallRule& rule : rules) {
        CHECK(rule.name.find('|') == std::string::npos);
        CHECK(rule.description.find('|') == std::string::npos);
    }
}

TEST_CASE("no ZeroTier rule is ever written without an interface", "[gateway][firewall]")
{
    CHECK(wanted_rules(kProgram, kPort, kLanOnly).size() == 1);
    CHECK(wanted_rules(kProgram, kPort, {}).size() == 1);

    // Named by the user and not by its driver: not ZeroTier.
    Adapter impostor = lan_adapter();
    impostor.name = "ZeroTier One";
    CHECK(wanted_rules(kProgram, kPort, std::vector<Adapter>{impostor}).size() == 1);

    CHECK(wanted_rules(kProgram, kPort, std::vector<Adapter>{zerotier_adapter("")}).size() == 1);

    const auto two = wanted_rules(
        kProgram, kPort,
        std::vector<Adapter>{zerotier_adapter("Shed"), lan_adapter(), zerotier_adapter("Attic")});
    REQUIRE(two.size() == 2);
    CHECK(two[1].interfaces == std::vector<std::string>{"Attic", "Shed"});
}

TEST_CASE("adding is replacing", "[gateway][firewall]")
{
    FakeFirewall firewall;
    FirewallRule other;
    other.name = "Somebody else's rule";
    firewall.rules = {other};

    REQUIRE(add_rules(firewall, "C:\\old\\revenant-gateway.exe", 1234, kBoth));
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));

    std::vector<FirewallRule> want = {other};
    std::ranges::copy(wanted_rules(kProgram, kPort, kBoth), std::back_inserter(want));
    CHECK(firewall.rules == want);
    CHECK(state_of(firewall, kBoth) == FirewallState{true, true});
}

TEST_CASE("adding without ZeroTier takes its stale rule away", "[gateway][firewall]")
{
    FakeFirewall firewall;
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));
    REQUIRE(add_rules(firewall, kProgram, kPort, kLanOnly));
    REQUIRE(firewall.rules.size() == 1);
    CHECK(firewall.rules[0].name == kLanRuleName);
    CHECK(state_of(firewall, kLanOnly) == FirewallState{true, std::nullopt});
}

TEST_CASE("removing takes only our rules, and is fine with none", "[gateway][firewall]")
{
    FakeFirewall firewall;
    FirewallRule other;
    other.name = "Revenant gateway";
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));
    firewall.rules.push_back(other);
    REQUIRE(remove_rules(firewall));
    CHECK(firewall.rules == std::vector<FirewallRule>{other});
    REQUIRE(remove_rules(firewall));
}

TEST_CASE("failures are reported and do not stop the other removal", "[gateway][firewall]")
{
    FakeFirewall firewall;
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));

    firewall.fail_remove = kLanRuleName;
    CHECK_FALSE(remove_rules(firewall));
    REQUIRE(firewall.rules.size() == 1);
    CHECK(firewall.rules[0].name == kLanRuleName);
    CHECK_FALSE(add_rules(firewall, kProgram, kPort, kBoth));
    CHECK(firewall.rules.size() == 1);

    firewall.fail_remove.clear();
    firewall.fail_add = true;
    CHECK_FALSE(add_rules(firewall, kProgram, kPort, kBoth));

    firewall.fail_find = true;
    CHECK_FALSE(check_rules(firewall, kProgram, kPort, kLanOnly));
}

TEST_CASE("a rule for every program or every port is never written", "[gateway][firewall]")
{
    FakeFirewall firewall;
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));
    const auto before = firewall.rules;
    CHECK_FALSE(add_rules(firewall, "", kPort, kBoth));
    CHECK_FALSE(add_rules(firewall, kProgram, 0, kBoth));
    // Refused before the good rules were taken away.
    CHECK(firewall.rules == before);
}

TEST_CASE("only a rule that lets this gateway in counts", "[gateway][firewall]")
{
    struct Case {
        const char* what;
        std::function<void(FirewallRule&)> change;
        bool lan;
        bool zerotier;
    };
    const std::vector<Case> cases = {
        {"as written", [](FirewallRule&) {}, true, true},
        {"path in another case",
         [](FirewallRule& r) { r.program = "c:\\PROGRAM files\\revenant\\Revenant-Gateway.EXE"; },
         true, true},
        {"path with forward slashes",
         [](FirewallRule& r) { r.program = "C:/Program Files/Revenant/revenant-gateway.exe"; }, true,
         true},
        {"disabled", [](FirewallRule& r) { r.enabled = false; }, false, false},
        {"block", [](FirewallRule& r) { r.allow = false; }, false, false},
        {"outbound", [](FirewallRule& r) { r.inbound = false; }, false, false},
        {"another port", [](FirewallRule& r) { r.port = 17703; }, false, false},
        {"a port that could not be read", [](FirewallRule& r) { r.port = 0; }, false, false},
        {"another program",
         [](FirewallRule& r) { r.program = "C:\\Program Files\\Old\\revenant-gateway.exe"; }, false,
         false},
        {"a longer path", [](FirewallRule& r) { r.program += ".bak"; }, false, false},
        {"no program", [](FirewallRule& r) { r.program.clear(); }, false, false},
        {"no Private", [](FirewallRule& r) { r.private_profile = false; }, false, false},
        {"no Domain", [](FirewallRule& r) { r.domain_profile = false; }, false, false},
        {"no Public", [](FirewallRule& r) { r.public_profile = false; }, true, false},
        {"remote address elsewhere",
         [](FirewallRule& r) { r.remote_addresses = "203.0.113.0/255.255.255.0"; }, false, false},
        {"no remote address", [](FirewallRule& r) { r.remote_addresses.clear(); }, false, false},
        {"any remote address", [](FirewallRule& r) { r.remote_addresses = "*"; }, true, true},
        {"LocalSubnet among others",
         [](FirewallRule& r) { r.remote_addresses = "10.0.0.1, localsubnet"; }, true, true},
        {"another interface", [](FirewallRule& r) { r.interfaces = {"Ethernet 7"}; }, false, false},
    };
    for (const Case& c : cases) {
        INFO(c.what);
        FakeFirewall firewall;
        firewall.rules = wanted_rules(kProgram, kPort, kBoth);
        for (FirewallRule& rule : firewall.rules) {
            c.change(rule);
        }
        CHECK(state_of(firewall, kBoth) == FirewallState{c.lan, c.zerotier});
    }
}

TEST_CASE("Private in one rule and Domain in another are not one rule", "[gateway][firewall]")
{
    FakeFirewall firewall;
    FirewallRule first = wanted_rules(kProgram, kPort, kLanOnly)[0];
    FirewallRule second = first;
    first.domain_profile = false;
    second.private_profile = false;
    firewall.rules = {first, second};
    CHECK_FALSE(state_of(firewall, kLanOnly).lan);
}

TEST_CASE("one good rule is enough unless another blocks", "[gateway][firewall]")
{
    FakeFirewall firewall;
    const FirewallRule good = wanted_rules(kProgram, kPort, kLanOnly)[0];
    FirewallRule stale = good;
    stale.port = 1;
    firewall.rules = {stale, good};
    CHECK(state_of(firewall, kLanOnly).lan);

    FirewallRule block = good;
    block.allow = false;
    firewall.rules = {good, block};
    CHECK_FALSE(state_of(firewall, kLanOnly).lan);

    // Every program and every port is this one too.
    block.program.clear();
    block.port = 0;
    firewall.rules = {good, block};
    CHECK_FALSE(state_of(firewall, kLanOnly).lan);

    block.enabled = false;
    firewall.rules = {good, block};
    CHECK(state_of(firewall, kLanOnly).lan);
}

TEST_CASE("the ZeroTier answer follows the adapters", "[gateway][firewall]")
{
    FakeFirewall firewall;
    CHECK(state_of(firewall, kLanOnly) == FirewallState{false, std::nullopt});
    CHECK(state_of(firewall, kBoth) == FirewallState{false, false});

    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth));
    // A second ZeroTier network was joined after the rule was written.
    std::vector<Adapter> joined = kBoth;
    joined.push_back(zerotier_adapter("ZeroTier One [second]"));
    CHECK(state_of(firewall, joined) == FirewallState{true, false});
    REQUIRE(add_rules(firewall, kProgram, kPort, joined));
    CHECK(state_of(firewall, joined) == FirewallState{true, true});
    // And left again: a name in the rule that no adapter has harms nothing.
    CHECK(state_of(firewall, kBoth) == FirewallState{true, true});
}

TEST_CASE("further networks are in both rules and checked in both", "[gateway][firewall]")
{
    const std::vector<PrivateNetwork> one = {{0x0A140000, 16}};
    const std::vector<PrivateNetwork> two = {{0x0A140000, 16}, {0xC0A80700, 24}};
    const auto networks_of = [&](Firewall& firewall, const std::vector<PrivateNetwork>& further) {
        const auto state = check_rules(firewall, kProgram, kPort, kBoth, further);
        REQUIRE(state.has_value());
        CHECK(state->lan);
        CHECK(state->zerotier == true);
        return state->networks;
    };
    FakeFirewall firewall;
    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth, two));
    REQUIRE(firewall.rules.size() == 2);
    CHECK(firewall.rules[0].remote_addresses == "LocalSubnet,10.20.0.0/16,192.168.7.0/24");
    CHECK(firewall.rules[1].remote_addresses == firewall.rules[0].remote_addresses);
    CHECK(networks_of(firewall, two) == true);
    CHECK(networks_of(firewall, one) == true);
    CHECK_FALSE(networks_of(firewall, {}).has_value());

    REQUIRE(add_rules(firewall, kProgram, kPort, kBoth, one));
    CHECK(networks_of(firewall, two) == false);

    struct Case {
        const char* remote;
        bool reached;
    };
    const std::vector<Case> cases = {
        // As Windows gives a network back.
        {"LocalSubnet,10.20.0.0/255.255.0.0", true},
        {"10.20.0.0-10.20.255.255,LocalSubnet", true},
        {"10.0.0.0/8, LocalSubnet", true},
        {"*", true},
        {"LocalSubnet", false},
        {"LocalSubnet,10.20.0.0/17", false},
        {"LocalSubnet,10.20.0.0", false},
        {"LocalSubnet,10.21.0.0/16", false},
        {"LocalSubnet,10.20.0.0/255.0.255.0", false},
        {"LocalSubnet,10.20.0.0/x", false},
        {"LocalSubnet,10.20.255.255-10.20.0.0", false},
    };
    for (const Case& c : cases) {
        INFO(c.remote);
        firewall.rules[0].remote_addresses = c.remote;
        CHECK(networks_of(firewall, one) == c.reached);
    }
    // Reached over one kind of adapter and not the other is not reached.
    firewall.rules[0].remote_addresses = "LocalSubnet,10.20.0.0/16";
    firewall.rules[1].remote_addresses = "LocalSubnet";
    CHECK(networks_of(firewall, one) == false);
}

TEST_CASE("an upgrade keeps the networks that are in the rules", "[gateway][firewall]")
{
    const std::vector<PrivateNetwork> one = {{0x0A140000, 16}};
    FakeFirewall firewall;
    REQUIRE(firewall_command("add", kProgram, kPort, firewall, kLanOnly, one) == 0);
    firewall.rules[0].remote_addresses =
        "LocalSubnet,10.20.0.0/255.255.0.0,10.9.8.7,203.0.113.0/255.255.255.0";
    REQUIRE(firewall_command("add", kProgram, kPort, firewall, kLanOnly) == 0);
    REQUIRE(firewall.rules.size() == 1);
    CHECK(firewall.rules[0].remote_addresses == "LocalSubnet,10.9.8.7/32,10.20.0.0/16");
    REQUIRE(firewall_command("remove", kProgram, kPort, firewall, kLanOnly) == 0);
    REQUIRE(firewall_command("add", kProgram, kPort, firewall, kLanOnly) == 0);
    CHECK(firewall.rules[0].remote_addresses == "LocalSubnet");
}

TEST_CASE("no rule is missing while the firewall is off", "[gateway][firewall]")
{
    const std::vector<PrivateNetwork> one = {{0x0A140000, 16}};
    FakeFirewall firewall;
    firewall.is_on = false;
    CHECK(state_of(firewall, kLanOnly) == FirewallState{true, std::nullopt});
    CHECK(state_of(firewall, kBoth) == FirewallState{true, true});
    const auto state = check_rules(firewall, kProgram, kPort, kBoth, one);
    REQUIRE(state.has_value());
    CHECK(state->networks == true);
}

TEST_CASE("the command's exit codes", "[gateway][firewall]")
{
    FakeFirewall firewall;
    CHECK(firewall_command("add", kProgram, kPort, firewall, kBoth) == 0);
    CHECK(firewall.rules.size() == 2);
    for (const char* word : {"", "check", "Add", "add "}) {
        CHECK(firewall_command(word, kProgram, kPort, firewall, kBoth) == 2);
    }
    CHECK(firewall.rules.size() == 2);
    CHECK(firewall_command("remove", kProgram, kPort, firewall, kBoth) == 0);
    CHECK(firewall.rules.empty());
    firewall.fail_add = true;
    CHECK(firewall_command("add", kProgram, kPort, firewall, kBoth) == 1);
    firewall.fail_remove = kZeroTierRuleName;
    CHECK(firewall_command("remove", kProgram, kPort, firewall, kBoth) == 1);
}
