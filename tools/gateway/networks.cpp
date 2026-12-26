#include "tools/gateway/networks.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <thread>
#include <tuple>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <iphlpapi.h>
#include <netioapi.h>
#include <netlistmgr.h>
#include <objbase.h>
#include <wrl/client.h>

namespace revenant::gateway {

namespace {

constexpr char kZeroTierDriver[] = "zttap300";
constexpr char kZeroTierDescription[] = "ZeroTier Virtual Port";

constexpr std::uint8_t kShortestPrefix = 8;

constexpr DWORD kProfilePollMs = 5000;

[[nodiscard]] char ascii_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] bool same_ignoring_case(std::string_view a, std::string_view b)
{
    return std::ranges::equal(a, b, {}, ascii_lower, ascii_lower);
}

// Windows adds " #2" and so on to the description of a second adapter of one
// driver, and ZeroTier makes an adapter for each network joined. Nothing else
// may follow, so "ZeroTier Virtual Portable" is somebody else's.
[[nodiscard]] bool is_zerotier_description(std::string_view text)
{
    const std::string_view wanted = kZeroTierDescription;
    if (text.size() < wanted.size() || !same_ignoring_case(text.substr(0, wanted.size()), wanted)) {
        return false;
    }
    std::string_view rest = text.substr(wanted.size());
    if (rest.empty()) {
        return true;
    }
    if (!rest.starts_with(" #") || rest.size() == 2) {
        return false;
    }
    rest.remove_prefix(2);
    return std::ranges::all_of(rest, [](char c) { return c >= '0' && c <= '9'; });
}

[[nodiscard]] bool usable_address(Ipv4 address)
{
    const std::uint32_t first = address >> 24;
    // 224 and up is multicast, the reserved block and broadcast.
    return first != 0 && first != 127 && first < 224 && (address >> 16) != 0xA9FE;
}

[[nodiscard]] bool usable_prefix(std::uint8_t prefix)
{
    return prefix >= kShortestPrefix && prefix <= 32;
}

}  // namespace

std::string_view network_name(NetworkKind kind)
{
    return kind == NetworkKind::ZeroTier ? "zerotier" : "lan";
}

std::optional<Ipv4> parse_ipv4(std::string_view text)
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

std::string ipv4_text(Ipv4 address)
{
    return std::to_string(address >> 24) + "." + std::to_string((address >> 16) & 0xFF) + "." +
           std::to_string((address >> 8) & 0xFF) + "." + std::to_string(address & 0xFF);
}

bool is_zerotier(const Adapter& adapter)
{
    return same_ignoring_case(adapter.driver, kZeroTierDriver) ||
           is_zerotier_description(adapter.description);
}

std::vector<ListenAddress> eligible_addresses(std::span<const Adapter> adapters)
{
    std::vector<ListenAddress> out;
    for (const Adapter& adapter : adapters) {
        if (!adapter.up) {
            continue;
        }
        const bool zerotier = is_zerotier(adapter);
        const bool lan = adapter.ethernet_or_wifi && adapter.physical &&
                         (adapter.profile == NetworkProfile::Private ||
                          adapter.profile == NetworkProfile::Domain);
        if (!zerotier && !lan) {
            continue;
        }
        for (const AdapterAddress& address : adapter.addresses) {
            if (usable_address(address.address) && usable_prefix(address.prefix)) {
                out.push_back({address.address, address.prefix,
                               zerotier ? NetworkKind::ZeroTier : NetworkKind::Lan});
            }
        }
    }
    std::ranges::sort(out, {}, [](const ListenAddress& a) {
        return std::tuple(a.network, a.address, a.prefix);
    });
    const auto repeated = std::ranges::unique(out);
    out.erase(repeated.begin(), repeated.end());
    return out;
}

bool peer_allowed(const ListenAddress& local, Ipv4 peer)
{
    if (!usable_prefix(local.prefix)) {
        return false;
    }
    const std::uint32_t mask = 0xFFFFFFFFU << (32 - local.prefix);
    if ((peer & mask) != (local.address & mask)) {
        return false;
    }
    // This computer reaching its own address. No router can deliver that from
    // outside, and a program here could reach the listener whatever this says.
    if (peer == local.address) {
        return true;
    }
    // A /31 is a link of two hosts with no network or broadcast address
    // (RFC 3021), and a /32 has only itself, which was answered above.
    if (local.prefix >= 31) {
        return true;
    }
    const std::uint32_t host = peer & ~mask;
    return host != 0 && host != ~mask;
}

// ---------------------------------------------------------------------------
// Reading the machine.

namespace {

using Microsoft::WRL::ComPtr;

// COM for the length of a scope, on a thread that may already have it in either
// flavour. A thread in a single-threaded apartment refuses the change, and the
// calls work there all the same; that refusal must not be balanced.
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

    [[nodiscard]] bool usable() const
    {
        return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT result_;
};

[[nodiscard]] std::string narrow(const wchar_t* text)
{
    if (text == nullptr || *text == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), needed, nullptr, nullptr);
    out.pop_back();
    return out;
}

// GUID text comes from two sources here and only its case may differ.
[[nodiscard]] std::string id_key(std::string id)
{
    for (char& c : id) {
        c = ascii_lower(c);
    }
    return id;
}

using Profiles = std::map<std::string, NetworkProfile>;

[[nodiscard]] NetworkProfile profile_of(INetworkConnection& connection)
{
    ComPtr<INetwork> network;
    NLM_NETWORK_CATEGORY category = NLM_NETWORK_CATEGORY_PUBLIC;
    if (FAILED(connection.GetNetwork(&network)) || !network ||
        FAILED(network->GetCategory(&category))) {
        return NetworkProfile::Unknown;
    }
    switch (category) {
        case NLM_NETWORK_CATEGORY_PUBLIC:
            return NetworkProfile::Public;
        case NLM_NETWORK_CATEGORY_PRIVATE:
            return NetworkProfile::Private;
        case NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED:
            return NetworkProfile::Domain;
    }
    return NetworkProfile::Unknown;
}

// Every adapter Windows has a profile for. An adapter that is missing, or any
// failure at all, is Unknown to the caller, and Unknown is not served as LAN.
[[nodiscard]] Profiles read_profiles()
{
    Profiles out;
    ComScope com;
    if (!com.usable()) {
        return out;
    }
    ComPtr<INetworkListManager> manager;
    ComPtr<IEnumNetworkConnections> connections;
    if (FAILED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&manager))) ||
        FAILED(manager->GetNetworkConnections(&connections)) || !connections) {
        return out;
    }
    for (;;) {
        ComPtr<INetworkConnection> connection;
        ULONG fetched = 0;
        if (connections->Next(1, &connection, &fetched) != S_OK || fetched != 1) {
            break;
        }
        GUID adapter{};
        wchar_t text[64] = {};
        if (FAILED(connection->GetAdapterId(&adapter)) ||
            StringFromGUID2(adapter, text, static_cast<int>(std::size(text))) == 0) {
            continue;
        }
        const NetworkProfile profile = profile_of(*connection.Get());
        const auto [entry, added] = out.try_emplace(id_key(narrow(text)), profile);
        // An adapter on two networks is only as trusted as the worse of them;
        // the enumerators are in that order.
        if (!added) {
            entry->second = std::min(entry->second, profile);
        }
    }
    return out;
}

[[nodiscard]] std::wstring registry_text(const std::wstring& key, const wchar_t* value)
{
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), value, RRF_RT_REG_SZ, nullptr, nullptr,
                     &bytes) != ERROR_SUCCESS) {
        return {};
    }
    std::wstring out(bytes / sizeof(wchar_t) + 1, L'\0');
    bytes = static_cast<DWORD>(out.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), value, RRF_RT_REG_SZ, nullptr, out.data(),
                     &bytes) != ERROR_SUCCESS) {
        return {};
    }
    out.resize(wcsnlen(out.c_str(), out.size()));
    return out;
}

// The service of the device behind an adapter. Writing either key takes
// administrator rights, which is what makes the answer usable as an identity.
[[nodiscard]] std::string driver_service(const std::string& adapter_id)
{
    const std::wstring id(adapter_id.begin(), adapter_id.end());
    const std::wstring device = registry_text(
        L"SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\" +
            id + L"\\Connection",
        L"PnpInstanceID");
    if (device.empty()) {
        return {};
    }
    return narrow(registry_text(L"SYSTEM\\CurrentControlSet\\Enum\\" + device, L"Service").c_str());
}

[[nodiscard]] bool is_hardware(const NET_LUID& luid)
{
    MIB_IF_ROW2 row{};
    row.InterfaceLuid = luid;
    // Both, because a virtual driver can claim a connector but the hardware
    // flag comes from how the adapter was installed.
    return GetIfEntry2(&row) == NO_ERROR &&
           row.InterfaceAndOperStatusFlags.HardwareInterface != 0 &&
           row.InterfaceAndOperStatusFlags.ConnectorPresent != 0;
}

}  // namespace

Expected<std::vector<Adapter>> read_adapters()
{
    constexpr ULONG flags =
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    // The list can grow between the call that gives the size and the next.
    for (int attempt = 0; attempt < 5 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                  reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    std::vector<Adapter> out;
    if (rc == ERROR_NO_DATA) {
        return out;
    }
    if (rc != NO_ERROR) {
        return fail("could not read this computer's network adapters (Windows error " +
                        std::to_string(rc) + ")",
                    static_cast<long long>(rc));
    }

    const Profiles profiles = read_profiles();
    for (const auto* raw = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
         raw != nullptr; raw = raw->Next) {
        Adapter adapter;
        adapter.id = raw->AdapterName != nullptr ? raw->AdapterName : "";
        adapter.name = narrow(raw->FriendlyName);
        adapter.description = narrow(raw->Description);
        adapter.driver = driver_service(adapter.id);
        adapter.up = raw->OperStatus == IfOperStatusUp;
        adapter.ethernet_or_wifi =
            raw->IfType == IF_TYPE_ETHERNET_CSMACD || raw->IfType == IF_TYPE_IEEE80211;
        adapter.physical = is_hardware(raw->Luid);
        if (const auto found = profiles.find(id_key(adapter.id)); found != profiles.end()) {
            adapter.profile = found->second;
        }
        for (const auto* unicast = raw->FirstUnicastAddress; unicast != nullptr;
             unicast = unicast->Next) {
            // A tentative or duplicate address cannot be bound yet. The change
            // to preferred is notified, so it is picked up then.
            if (unicast->DadState != IpDadStatePreferred ||
                unicast->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* in = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            adapter.addresses.push_back(
                {ntohl(in->sin_addr.s_addr), unicast->OnLinkPrefixLength});
        }
        out.push_back(std::move(adapter));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Watching for changes.
//
// The system's callbacks only set an event, and one thread of this object's
// calls on_change. That turns a burst into a call or two, keeps calls from
// overlapping, and leaves CancelMibChangeNotify2, which waits for callbacks
// already running, nothing slow to wait for.

struct NetworkWatch::Impl {
    std::function<void()> on_change;
    HANDLE changed = nullptr;
    HANDLE quit = nullptr;
    HANDLE interfaces = nullptr;
    HANDLE addresses = nullptr;
    bool notified = false;
    std::thread thread;

    static void WINAPI interface_changed(void* context, MIB_IPINTERFACE_ROW*,
                                         MIB_NOTIFICATION_TYPE)
    {
        SetEvent(static_cast<Impl*>(context)->changed);
    }

    static void WINAPI address_changed(void* context, MIB_UNICASTIPADDRESS_ROW*,
                                       MIB_NOTIFICATION_TYPE)
    {
        SetEvent(static_cast<Impl*>(context)->changed);
    }

    void run() const
    {
        // Held for the thread's life so each poll does not start and stop COM.
        ComScope com;
        Profiles last = read_profiles();
        const HANDLE both[2] = {quit, changed};
        for (;;) {
            const DWORD woke = WaitForMultipleObjects(2, both, FALSE, kProfilePollMs);
            if (woke == WAIT_OBJECT_0 + 1) {
                on_change();
                continue;
            }
            if (woke != WAIT_TIMEOUT) {
                return;
            }
            Profiles now = read_profiles();
            // Without notifications the caller has to look every time; it
            // compares what it reads, so a call for nothing costs little.
            if (now != last || !notified) {
                last = std::move(now);
                on_change();
            }
        }
    }
};

NetworkWatch::NetworkWatch(std::function<void()> on_change) : impl_(std::make_unique<Impl>())
{
    impl_->on_change = std::move(on_change);
    impl_->changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl_->quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl_->changed == nullptr || impl_->quit == nullptr) {
        return;
    }
    // The initial notification covers a change between the caller's first read
    // and this registration.
    const bool interfaces =
        NotifyIpInterfaceChange(AF_INET, &Impl::interface_changed, impl_.get(), TRUE,
                                &impl_->interfaces) == NO_ERROR;
    const bool addresses =
        NotifyUnicastIpAddressChange(AF_INET, &Impl::address_changed, impl_.get(), TRUE,
                                     &impl_->addresses) == NO_ERROR;
    impl_->notified = interfaces && addresses;
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
}

NetworkWatch::~NetworkWatch()
{
    // The callbacks first: once these return none is running or will run, and
    // the events they set can be closed.
    if (impl_->interfaces != nullptr) {
        CancelMibChangeNotify2(impl_->interfaces);
    }
    if (impl_->addresses != nullptr) {
        CancelMibChangeNotify2(impl_->addresses);
    }
    if (impl_->quit != nullptr) {
        SetEvent(impl_->quit);
    }
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    if (impl_->changed != nullptr) {
        CloseHandle(impl_->changed);
    }
    if (impl_->quit != nullptr) {
        CloseHandle(impl_->quit);
    }
}

}  // namespace revenant::gateway
