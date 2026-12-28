#include "tools/gateway/firewall.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <iterator>
#include <string_view>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <netfw.h>
#include <objbase.h>
#include <oleauto.h>
#include <wrl/client.h>

namespace revenant::gateway {

namespace {

[[nodiscard]] std::wstring widen(std::string_view text)
{
    if (text.empty()) {
        return {};
    }
    const int length = static_cast<int>(text.size());
    const int needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, out.data(), needed);
    return out;
}

[[nodiscard]] std::string narrow(std::wstring_view text)
{
    if (text.empty()) {
        return {};
    }
    const int length = static_cast<int>(text.size());
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(needed, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] bool equal_ignoring_case(const std::wstring& a, const std::wstring& b)
{
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Text that is empty or not UTF-8 equals nothing, itself included.
[[nodiscard]] bool same_text(std::string_view a, std::string_view b)
{
    const std::wstring left = widen(a);
    const std::wstring right = widen(b);
    return !left.empty() && !right.empty() && equal_ignoring_case(left, right);
}

[[nodiscard]] bool same_path(std::string a, std::string b)
{
    std::ranges::replace(a, '/', '\\');
    std::ranges::replace(b, '/', '\\');
    return same_text(a, b);
}

[[nodiscard]] std::vector<std::string> zerotier_names(std::span<const Adapter> adapters)
{
    std::vector<std::string> out;
    for (const Adapter& adapter : adapters) {
        // An unnamed adapter cannot be put in a rule, and an empty name in the
        // list must not turn into a rule for every interface. One that is down
        // counts: its rule has to be there when it comes up.
        if (is_zerotier(adapter) && !adapter.name.empty()) {
            out.push_back(adapter.name);
        }
    }
    std::ranges::sort(out);
    const auto repeated = std::ranges::unique(out);
    out.erase(repeated.begin(), repeated.end());
    return out;
}

// Whether `wanted` accepts any part of a rule's list of remote addresses.
template <class Wanted>
[[nodiscard]] bool any_remote(std::string_view remote, Wanted&& wanted)
{
    while (!remote.empty()) {
        const std::size_t comma = remote.find(',');
        std::string_view part = remote.substr(0, comma);
        remote = comma == std::string_view::npos ? std::string_view{} : remote.substr(comma + 1);
        while (part.starts_with(' ')) {
            part.remove_prefix(1);
        }
        while (part.ends_with(' ')) {
            part.remove_suffix(1);
        }
        if (part == "*" || wanted(part)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool reaches_local_subnet(std::string_view remote)
{
    return any_remote(remote, [](std::string_view part) {
        return same_text(part, "LocalSubnet") || same_text(part, "LocalSubnet4");
    });
}

struct AddressRange {
    Ipv4 first = 0;
    Ipv4 last = 0;
};

// Windows gives back a network as address/mask whatever it was given, and a rule
// somebody edited may hold any form it takes: one address, address/length or
// first-last.
[[nodiscard]] std::optional<AddressRange> range_of(std::string_view part)
{
    const std::size_t mark = part.find_first_of("/-");
    const auto first = parse_ipv4(part.substr(0, mark));
    if (!first) {
        return std::nullopt;
    }
    if (mark == std::string_view::npos) {
        return AddressRange{*first, *first};
    }
    const std::string_view rest = part.substr(mark + 1);
    const auto second = parse_ipv4(rest);
    if (part[mark] == '-') {
        return second ? std::optional(AddressRange{*first, *second}) : std::nullopt;
    }
    std::uint32_t mask = 0;
    if (second) {
        mask = *second;
    } else {
        unsigned length = 0;
        const char* end = rest.data() + rest.size();
        const auto [stop, error] = std::from_chars(rest.data(), end, length);
        if (error != std::errc{} || stop != end || length > 32) {
            return std::nullopt;
        }
        mask = prefix_mask(static_cast<std::uint8_t>(length));
    }
    // A mask with a hole in it is no range.
    if ((~mask & (~mask + 1)) != 0) {
        return std::nullopt;
    }
    return AddressRange{*first & mask, *first | ~mask};
}

// The further networks our own rules let in now. Only an administrator can have
// put them there.
[[nodiscard]] Expected<std::vector<PrivateNetwork>> networks_in_rules(Firewall& firewall)
{
    std::vector<PrivateNetwork> out;
    for (const char* name : {kLanRuleName, kZeroTierRuleName}) {
        const auto rules = firewall.find(name);
        if (!rules) {
            return std::unexpected(rules.error());
        }
        for (const FirewallRule& rule : *rules) {
            if (!rule.allow) {
                continue;
            }
            static_cast<void>(any_remote(rule.remote_addresses, [&](std::string_view part) {
                const auto range = range_of(part);
                const std::uint32_t span = range ? range->last - range->first : 0;
                if (range && (span & (span + 1)) == 0) {
                    const auto parsed = parse_private_network(
                        ipv4_text(range->first) + "/" + std::to_string(std::countl_zero(span)));
                    if (parsed.network) {
                        out.push_back(*parsed.network);
                    }
                }
                return false;
            }));
        }
    }
    std::ranges::sort(out);
    const auto repeated = std::ranges::unique(out);
    out.erase(repeated.begin(), repeated.end());
    return out;
}

[[nodiscard]] bool reaches_all(std::string_view remote, std::span<const PrivateNetwork> networks)
{
    return std::ranges::all_of(networks, [&](const PrivateNetwork& network) {
        return any_remote(remote, [&](std::string_view part) {
            const auto range = range_of(part);
            return range && range->first <= network.address && range->last >= network.last();
        });
    });
}

[[nodiscard]] bool lets_in(const FirewallRule& rule, const std::string& program,
                           std::uint16_t port)
{
    return rule.enabled && rule.allow && rule.inbound && rule.port == port && port != 0 &&
           same_path(rule.program, program) && reaches_local_subnet(rule.remote_addresses);
}

// Windows lets a block win over every allow. An empty program or port 0 in a
// block means it is at least as wide as ours.
[[nodiscard]] bool blocks(const FirewallRule& rule, const std::string& program,
                          std::uint16_t port)
{
    return rule.enabled && !rule.allow && rule.inbound &&
           (rule.port == 0 || rule.port == port) &&
           (rule.program.empty() || same_path(rule.program, program));
}

[[nodiscard]] bool covers(const FirewallRule& rule, const std::vector<std::string>& names)
{
    return rule.interfaces.empty() || std::ranges::all_of(names, [&](const std::string& name) {
               return std::ranges::any_of(rule.interfaces, [&](const std::string& listed) {
                   return same_text(listed, name);
               });
           });
}

}  // namespace

std::vector<FirewallRule> wanted_rules(const std::string& program, std::uint16_t port,
                                       std::span<const Adapter> adapters,
                                       std::span<const PrivateNetwork> further)
{
    std::vector<FirewallRule> out;

    FirewallRule lan;
    lan.name = kLanRuleName;
    lan.description = "Lets paired phones and tablets on this computer's own private or domain "
                      "network reach Revenant.";
    lan.program = program;
    lan.port = port;
    lan.private_profile = true;
    lan.domain_profile = true;
    lan.remote_addresses = "LocalSubnet";
    for (const PrivateNetwork& network : further) {
        lan.remote_addresses += "," + network_text(network);
    }
    out.push_back(lan);

    std::vector<std::string> names = zerotier_names(adapters);
    if (!names.empty()) {
        FirewallRule zerotier = lan;
        zerotier.name = kZeroTierRuleName;
        zerotier.description = "Lets paired phones and tablets on this computer's ZeroTier "
                               "networks reach Revenant.";
        zerotier.public_profile = true;
        zerotier.interfaces = std::move(names);
        out.push_back(std::move(zerotier));
    }
    return out;
}

Status add_rules(Firewall& firewall, const std::string& program, std::uint16_t port,
                 std::span<const Adapter> adapters, std::span<const PrivateNetwork> further)
{
    // Checked before anything is removed. To Windows a rule with no program is
    // one for every program.
    if (program.empty() || port == 0) {
        return fail("a firewall rule needs a program and a port");
    }
    // Both names, wanted or not: with ZeroTier gone its old rule has to go too.
    if (Status removed = remove_rules(firewall); !removed) {
        return removed;
    }
    for (const FirewallRule& rule : wanted_rules(program, port, adapters, further)) {
        if (Status added = firewall.add(rule); !added) {
            return std::unexpected(
                with_context(std::move(added.error()), "adding \"" + rule.name + "\""));
        }
    }
    return {};
}

Status remove_rules(Firewall& firewall)
{
    Status result;
    // The second is tried even when the first fails, so an uninstall leaves as
    // little behind as it can.
    for (const char* name : {kLanRuleName, kZeroTierRuleName}) {
        if (Status removed = firewall.remove(name); !removed && result) {
            result = std::unexpected(with_context(std::move(removed.error()),
                                                  "removing \"" + std::string(name) + "\""));
        }
    }
    return result;
}

Expected<FirewallState> check_rules(Firewall& firewall, const std::string& program,
                                    std::uint16_t port, std::span<const Adapter> adapters,
                                    std::span<const PrivateNetwork> further)
{
    FirewallState state;
    const std::vector<std::string> names = zerotier_names(adapters);

    const auto on = firewall.on();
    if (!on) {
        return std::unexpected(on.error());
    }
    if (!*on) {
        state.lan = true;
        state.zerotier = names.empty() ? std::nullopt : std::optional(true);
        state.networks = further.empty() ? std::nullopt : std::optional(true);
        return state;
    }

    const auto lan = firewall.find(kLanRuleName);
    if (!lan) {
        return std::unexpected(lan.error());
    }
    // One rule has to carry both profiles: which one a network has can change
    // while the gateway runs. A list of interfaces makes it a rule for some
    // networks only, and which of them are LAN is not known here.
    const auto lan_lets_in = [&](std::span<const PrivateNetwork> networks) {
        return std::ranges::any_of(*lan,
                                   [&](const FirewallRule& rule) {
                                       return lets_in(rule, program, port) &&
                                              rule.private_profile && rule.domain_profile &&
                                              rule.interfaces.empty() &&
                                              reaches_all(rule.remote_addresses, networks);
                                   }) &&
               std::ranges::none_of(*lan, [&](const FirewallRule& rule) {
                   return blocks(rule, program, port);
               });
    };
    state.lan = lan_lets_in({});
    if (!further.empty()) {
        state.networks = lan_lets_in(further);
    }

    if (names.empty()) {
        return state;
    }
    const auto zerotier = firewall.find(kZeroTierRuleName);
    if (!zerotier) {
        return std::unexpected(zerotier.error());
    }
    // Joining another ZeroTier network makes another adapter, so a rule that
    // names only the old one is no longer enough.
    const auto zerotier_lets_in = [&](std::span<const PrivateNetwork> networks) {
        return std::ranges::any_of(*zerotier,
                                   [&](const FirewallRule& rule) {
                                       return lets_in(rule, program, port) &&
                                              rule.private_profile && rule.domain_profile &&
                                              rule.public_profile && covers(rule, names) &&
                                              reaches_all(rule.remote_addresses, networks);
                                   }) &&
               std::ranges::none_of(*zerotier, [&](const FirewallRule& rule) {
                   return blocks(rule, program, port);
               });
    };
    state.zerotier = zerotier_lets_in({});
    if (!further.empty()) {
        state.networks = *state.networks && zerotier_lets_in(further);
    }
    return state;
}

int firewall_command(const std::string& verb, const std::string& program, std::uint16_t port,
                     Firewall& firewall, std::span<const Adapter> adapters,
                     std::span<const PrivateNetwork> further)
{
    Status done;
    if (verb == "add") {
        if (further.empty()) {
            const auto kept = networks_in_rules(firewall);
            done = kept ? add_rules(firewall, program, port, adapters, *kept)
                        : Status(std::unexpected(kept.error()));
        } else {
            done = add_rules(firewall, program, port, adapters, further);
        }
    } else if (verb == "remove") {
        done = remove_rules(firewall);
    } else {
        std::fprintf(stderr, "revenant-gateway: firewall takes add or remove, not \"%s\"\n",
                     verb.c_str());
        return 2;
    }
    if (!done) {
        std::fprintf(stderr, "revenant-gateway: %s\n", done.error().message.c_str());
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The real one.

namespace {

using Microsoft::WRL::ComPtr;

// COM for the length of a scope. A thread already in a single-threaded
// apartment refuses the change and the calls work there all the same; that
// refusal must not be balanced.
class ComScope {
public:
    ComScope() : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComScope()
    {
        if (SUCCEEDED(result_)) {
            CoUninitialize();
        }
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

    [[nodiscard]] HRESULT status() const
    {
        return result_ == RPC_E_CHANGED_MODE ? S_OK : result_;
    }

private:
    HRESULT result_;
};

class Bstr {
public:
    Bstr() = default;
    explicit Bstr(const std::wstring& text)
        : text_(SysAllocStringLen(text.data(), static_cast<UINT>(text.size())))
    {
    }
    ~Bstr() { SysFreeString(text_); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;

    [[nodiscard]] BSTR get() const { return text_; }
    [[nodiscard]] BSTR* put() { return &text_; }
    [[nodiscard]] std::wstring text() const
    {
        return text_ == nullptr ? std::wstring{} : std::wstring(text_, SysStringLen(text_));
    }

private:
    BSTR text_ = nullptr;
};

class Variant {
public:
    Variant() { VariantInit(&value_); }
    ~Variant() { VariantClear(&value_); }
    Variant(const Variant&) = delete;
    Variant& operator=(const Variant&) = delete;

    [[nodiscard]] VARIANT& get() { return value_; }

private:
    VARIANT value_;
};

[[nodiscard]] std::unexpected<Error> com_failure(const char* doing, HRESULT hr)
{
    if (hr == E_ACCESSDENIED) {
        return fail(std::string(doing) + " needs administrator rights", hr);
    }
    char code[16] = {};
    std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(hr));
    return fail(std::string(doing) + " failed (" + code + ")", hr);
}

[[nodiscard]] std::wstring expanded(const std::wstring& path)
{
    const DWORD needed = ExpandEnvironmentStringsW(path.c_str(), nullptr, 0);
    std::wstring out(needed, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(path.c_str(), out.data(), needed);
    if (written == 0 || written > needed) {
        return path;
    }
    out.resize(written - 1);
    return out;
}

[[nodiscard]] std::uint16_t single_port(const std::wstring& text)
{
    const std::string digits = narrow(text);
    std::uint16_t port = 0;
    const char* end = digits.data() + digits.size();
    const auto [stop, error] = std::from_chars(digits.data(), end, port);
    return error == std::errc{} && stop == end ? port : std::uint16_t{0};
}

// False when it is not the array of names Windows documents.
[[nodiscard]] bool read_interfaces(VARIANT& value, std::vector<std::string>& out)
{
    if (value.vt == VT_EMPTY || value.vt == VT_NULL) {
        return true;
    }
    if (value.vt != (VT_ARRAY | VT_VARIANT) || value.parray == nullptr ||
        SafeArrayGetDim(value.parray) != 1) {
        return false;
    }
    LONG low = 0;
    LONG high = -1;
    if (FAILED(SafeArrayGetLBound(value.parray, 1, &low)) ||
        FAILED(SafeArrayGetUBound(value.parray, 1, &high))) {
        return false;
    }
    for (LONG at = low; at <= high; ++at) {
        Variant item;
        if (FAILED(SafeArrayGetElement(value.parray, &at, &item.get())) ||
            item.get().vt != VT_BSTR) {
            return false;
        }
        const BSTR text = item.get().bstrVal;
        out.push_back(narrow(std::wstring_view(text == nullptr ? L"" : text, SysStringLen(text))));
    }
    return true;
}

[[nodiscard]] HRESULT write_interfaces(INetFwRule& rule, const std::vector<std::string>& names)
{
    Variant value;
    SAFEARRAY* array = SafeArrayCreateVector(VT_VARIANT, 0, static_cast<ULONG>(names.size()));
    if (array == nullptr) {
        return E_OUTOFMEMORY;
    }
    value.get().vt = VT_ARRAY | VT_VARIANT;
    value.get().parray = array;
    for (LONG at = 0; at < static_cast<LONG>(names.size()); ++at) {
        Variant item;
        item.get().vt = VT_BSTR;
        const std::wstring wide = widen(names[static_cast<std::size_t>(at)]);
        item.get().bstrVal = SysAllocStringLen(wide.data(), static_cast<UINT>(wide.size()));
        if (const HRESULT hr = SafeArrayPutElement(array, &at, &item.get()); FAILED(hr)) {
            return hr;
        }
    }
    return rule.put_Interfaces(value.get());
}

[[nodiscard]] Expected<FirewallRule> read_rule(INetFwRule& raw, const std::string& name)
{
    Bstr description;
    Bstr program;
    Bstr service;
    Bstr local_ports;
    Bstr remote_ports;
    Bstr local_addresses;
    Bstr remote_addresses;
    Bstr interface_types;
    Variant interfaces;
    LONG protocol = 0;
    LONG profiles = 0;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    NET_FW_RULE_DIRECTION direction = NET_FW_RULE_DIR_OUT;

    HRESULT hr = raw.get_Description(description.put());
    if (SUCCEEDED(hr)) hr = raw.get_ApplicationName(program.put());
    if (SUCCEEDED(hr)) hr = raw.get_ServiceName(service.put());
    if (SUCCEEDED(hr)) hr = raw.get_Protocol(&protocol);
    if (SUCCEEDED(hr)) hr = raw.get_LocalAddresses(local_addresses.put());
    if (SUCCEEDED(hr)) hr = raw.get_RemoteAddresses(remote_addresses.put());
    if (SUCCEEDED(hr)) hr = raw.get_Interfaces(&interfaces.get());
    if (SUCCEEDED(hr)) hr = raw.get_InterfaceTypes(interface_types.put());
    if (SUCCEEDED(hr)) hr = raw.get_Profiles(&profiles);
    if (SUCCEEDED(hr)) hr = raw.get_Enabled(&enabled);
    if (SUCCEEDED(hr)) hr = raw.get_Action(&action);
    if (SUCCEEDED(hr)) hr = raw.get_Direction(&direction);
    // Only these protocols have ports to ask for.
    if (SUCCEEDED(hr) && (protocol == NET_FW_IP_PROTOCOL_TCP || protocol == NET_FW_IP_PROTOCOL_UDP)) {
        hr = raw.get_LocalPorts(local_ports.put());
        if (SUCCEEDED(hr)) hr = raw.get_RemotePorts(remote_ports.put());
    }
    if (FAILED(hr)) {
        return com_failure("reading a firewall rule", hr);
    }

    FirewallRule rule;
    rule.name = name;
    rule.description = narrow(description.text());
    rule.program = narrow(expanded(program.text()));
    rule.private_profile = (profiles & NET_FW_PROFILE2_PRIVATE) != 0;
    rule.domain_profile = (profiles & NET_FW_PROFILE2_DOMAIN) != 0;
    rule.public_profile = (profiles & NET_FW_PROFILE2_PUBLIC) != 0;
    rule.remote_addresses = narrow(remote_addresses.text());
    rule.enabled = enabled != VARIANT_FALSE;
    rule.allow = action == NET_FW_ACTION_ALLOW;
    rule.inbound = direction == NET_FW_RULE_DIR_IN;

    // FirewallRule holds only what our own rules say. A rule somebody edited
    // to be narrower in another way, or to be UDP, reads as port 0, which
    // check_rules never takes for ours.
    const auto any = [](const Bstr& text) { return text.text().empty() || text.text() == L"*"; };
    const std::wstring types = interface_types.text();
    const bool plain = protocol == NET_FW_IP_PROTOCOL_TCP && any(local_addresses) &&
                       any(remote_ports) && service.text().empty() &&
                       (types.empty() || equal_ignoring_case(types, L"All")) &&
                       read_interfaces(interfaces.get(), rule.interfaces);
    rule.port = plain ? single_port(local_ports.text()) : std::uint16_t{0};
    return rule;
}

// Holds no COM pointer between calls, so it can be made on one thread and used
// on another without either having to stay in an apartment.
class WindowsFirewall final : public Firewall {
public:
    Expected<bool> on() override
    {
        const ComScope com;
        ComPtr<INetFwPolicy2> policy;
        HRESULT hr = com.status();
        if (SUCCEEDED(hr)) {
            hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&policy));
        }
        LONG current = 0;
        if (SUCCEEDED(hr)) {
            hr = policy->get_CurrentProfileTypes(&current);
        }
        bool any = false;
        for (const NET_FW_PROFILE_TYPE2 profile :
             {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC}) {
            VARIANT_BOOL enabled = VARIANT_FALSE;
            if (SUCCEEDED(hr) && (current & profile) != 0) {
                hr = policy->get_FirewallEnabled(profile, &enabled);
                any = any || enabled != VARIANT_FALSE;
            }
        }
        if (FAILED(hr)) {
            return com_failure("asking whether the Windows firewall is on", hr);
        }
        return any;
    }

    [[nodiscard]] static HRESULT open(ComPtr<INetFwRules>& rules)
    {
        ComPtr<INetFwPolicy2> policy;
        HRESULT hr = CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&policy));
        if (SUCCEEDED(hr)) {
            hr = policy->get_Rules(&rules);
        }
        return hr;
    }

    Expected<std::vector<FirewallRule>> find(const std::string& name) override
    {
        const ComScope com;
        ComPtr<INetFwRules> rules;
        HRESULT hr = com.status();
        if (SUCCEEDED(hr)) {
            hr = open(rules);
        }
        if (FAILED(hr)) {
            return com_failure("opening the Windows firewall", hr);
        }
        return find_in(*rules.Get(), name);
    }

    Status add(const FirewallRule& rule) override
    {
        const ComScope com;
        ComPtr<INetFwRules> rules;
        ComPtr<INetFwRule> raw;
        HRESULT hr = com.status();
        if (SUCCEEDED(hr)) {
            hr = open(rules);
        }
        if (SUCCEEDED(hr)) {
            hr = CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&raw));
        }
        if (FAILED(hr)) {
            return com_failure("opening the Windows firewall", hr);
        }

        LONG profiles = 0;
        profiles |= rule.private_profile ? NET_FW_PROFILE2_PRIVATE : 0;
        profiles |= rule.domain_profile ? NET_FW_PROFILE2_DOMAIN : 0;
        profiles |= rule.public_profile ? NET_FW_PROFILE2_PUBLIC : 0;

        const std::wstring program = widen(rule.program);
        if (program.empty()) {
            return fail("a firewall rule needs a program");
        }

        hr = raw->put_Name(Bstr(widen(rule.name)).get());
        if (SUCCEEDED(hr)) hr = raw->put_Description(Bstr(widen(rule.description)).get());
        if (SUCCEEDED(hr)) hr = raw->put_ApplicationName(Bstr(program).get());
        // The protocol before the ports: ports are refused without one.
        if (SUCCEEDED(hr)) hr = raw->put_Protocol(NET_FW_IP_PROTOCOL_TCP);
        if (SUCCEEDED(hr)) hr = raw->put_LocalPorts(Bstr(std::to_wstring(rule.port)).get());
        if (SUCCEEDED(hr)) {
            hr = raw->put_RemoteAddresses(Bstr(widen(rule.remote_addresses)).get());
        }
        if (SUCCEEDED(hr)) hr = raw->put_Profiles(profiles);
        if (SUCCEEDED(hr)) {
            hr = raw->put_Direction(rule.inbound ? NET_FW_RULE_DIR_IN : NET_FW_RULE_DIR_OUT);
        }
        if (SUCCEEDED(hr)) {
            hr = raw->put_Action(rule.allow ? NET_FW_ACTION_ALLOW : NET_FW_ACTION_BLOCK);
        }
        if (SUCCEEDED(hr) && !rule.interfaces.empty()) {
            hr = write_interfaces(*raw.Get(), rule.interfaces);
        }
        if (SUCCEEDED(hr)) hr = raw->put_Enabled(rule.enabled ? VARIANT_TRUE : VARIANT_FALSE);
        if (SUCCEEDED(hr)) hr = rules->Add(raw.Get());
        if (FAILED(hr)) {
            return com_failure("adding a firewall rule", hr);
        }
        return {};
    }

    Status remove(const std::string& name) override
    {
        const ComScope com;
        ComPtr<INetFwRules> rules;
        HRESULT hr = com.status();
        if (SUCCEEDED(hr)) {
            hr = open(rules);
        }
        if (FAILED(hr)) {
            return com_failure("opening the Windows firewall", hr);
        }
        const auto before = find_in(*rules.Get(), name);
        if (!before) {
            return std::unexpected(before.error());
        }
        // Remove takes one rule of the name at a time.
        const Bstr wide(widen(name));
        for (std::size_t i = 0; i < before->size(); ++i) {
            hr = rules->Remove(wide.get());
            if (FAILED(hr)) {
                return com_failure("removing a firewall rule", hr);
            }
        }
        const auto after = find_in(*rules.Get(), name);
        if (!after) {
            return std::unexpected(after.error());
        }
        if (!after->empty()) {
            return fail("a firewall rule is still there after removing it");
        }
        return {};
    }

private:
    [[nodiscard]] static Expected<std::vector<FirewallRule>> find_in(INetFwRules& rules,
                                                                     const std::string& name)
    {
        ComPtr<IUnknown> unknown;
        ComPtr<IEnumVARIANT> each;
        HRESULT hr = rules.get__NewEnum(&unknown);
        if (SUCCEEDED(hr)) {
            hr = unknown.As(&each);
        }
        if (FAILED(hr)) {
            return com_failure("listing the firewall rules", hr);
        }
        const std::wstring wanted = widen(name);
        std::vector<FirewallRule> out;
        for (;;) {
            Variant item;
            ULONG fetched = 0;
            hr = each->Next(1, &item.get(), &fetched);
            if (FAILED(hr)) {
                return com_failure("listing the firewall rules", hr);
            }
            if (hr != S_OK || fetched != 1) {
                return out;
            }
            ComPtr<INetFwRule> rule;
            if (item.get().vt != VT_DISPATCH || item.get().pdispVal == nullptr ||
                FAILED(item.get().pdispVal->QueryInterface(IID_PPV_ARGS(&rule)))) {
                continue;
            }
            Bstr rule_name;
            if (FAILED(rule->get_Name(rule_name.put())) ||
                !equal_ignoring_case(rule_name.text(), wanted)) {
                continue;
            }
            auto read = read_rule(*rule.Get(), name);
            if (!read) {
                return std::unexpected(read.error());
            }
            out.push_back(std::move(*read));
        }
    }
};

}  // namespace

Expected<std::unique_ptr<Firewall>> windows_firewall()
{
    // Opened once here so a machine without the firewall service says so now
    // and not at the first question.
    const ComScope com;
    HRESULT hr = com.status();
    if (SUCCEEDED(hr)) {
        ComPtr<INetFwRules> rules;
        hr = WindowsFirewall::open(rules);
    }
    if (FAILED(hr)) {
        return com_failure("opening the Windows firewall", hr);
    }
    return std::make_unique<WindowsFirewall>();
}

}  // namespace revenant::gateway
