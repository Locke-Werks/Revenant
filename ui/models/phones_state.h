// What the Phones and tablets page knows, and every decision and sentence in
// it: the conversation with revenant-gateway's local pipe, the pairing being
// shown, the devices, which notice to show, and the wording of a countdown and
// a last use.
//
// tools/gateway/admin_wire.h is the contract for what travels on the pipe.
// models/phones_link.h is the part with Qt, a pipe and processes in it.
//
// THE URL HOLDS A ONE-TIME CODE. It is kept while it is on screen and cleared
// the moment it is not, and nothing here or in the link writes a line of the
// pipe anywhere.
//
// This header holds no Qt; ui/tests links it.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "models/json_lite.h"
#include "tools/gateway/admin_wire.h"
#include "tools/gateway/private_network.h"

namespace revenant::ui {

// ---------------------------------------------------------------------------
// Bytes into lines
// ---------------------------------------------------------------------------

class PipeLines {
public:
    explicit PipeLines(std::size_t longest = gateway::kMaxAdminLine) : longest_(longest) {}

    // Appends each finished line to out, without its newline. False once a
    // line is longer than the contract allows, after which the connection is
    // no use: there is no telling where the next line starts.
    [[nodiscard]] bool feed(std::string_view bytes, std::vector<std::string>& out)
    {
        while (!bytes.empty()) {
            const std::size_t end = bytes.find('\n');
            const std::string_view piece = bytes.substr(0, end);
            if (held_.size() + piece.size() > longest_) {
                held_.clear();
                return false;
            }
            held_.append(piece);
            if (end == std::string_view::npos) {
                return true;
            }
            out.push_back(std::exchange(held_, {}));
            bytes.remove_prefix(end + 1);
        }
        return true;
    }

private:
    std::size_t longest_;
    std::string held_;
};

// ---------------------------------------------------------------------------
// What the gateway says
// ---------------------------------------------------------------------------

struct PhoneDevice {
    std::string id;
    std::string name;
    std::int64_t paired_ms = 0;
    std::optional<std::int64_t> last_seen_ms;
    std::string network;
    std::string address;
    bool connected = false;
    bool controlling = false;

    friend bool operator==(const PhoneDevice&, const PhoneDevice&) = default;
};

struct GatewayAddress {
    std::string address;
    std::string network;

    friend bool operator==(const GatewayAddress&, const GatewayAddress&) = default;
};

struct GatewayStatus {
    std::string computer;
    std::vector<GatewayAddress> listening;
    bool lan_rule = false;
    std::optional<bool> zerotier_rule;
    std::optional<bool> networks_rule;
    std::string firewall_error;
    std::vector<std::string> networks;  // the further ones that may connect
};

// A device's own words for itself, fit to be drawn: another program chose
// them. Control characters become spaces, and the marks that reverse or hide
// text are dropped, since either would rearrange the sentence round the name.
[[nodiscard]] inline std::string clean_device_name(std::string_view raw)
{
    std::string out;
    const auto space = [&out] {
        if (!out.empty() && out.back() != ' ') {
            out.push_back(' ');
        }
    };
    for (std::size_t i = 0; i < raw.size();) {
        const auto byte = [&](std::size_t n) {
            return i + n < raw.size() ? static_cast<unsigned char>(raw[i + n]) : 0U;
        };
        const unsigned a = byte(0);
        const unsigned b = byte(1);
        const unsigned c = byte(2);
        if (a <= 0x20U || a == 0x7FU) {
            space();
            i += 1;
            continue;
        }
        // U+0080 to U+009F.
        if (a == 0xC2U && b >= 0x80U && b <= 0x9FU) {
            space();
            i += 2;
            continue;
        }
        // U+061C, the Arabic letter mark.
        if (a == 0xD8U && b == 0x9CU) {
            i += 2;
            continue;
        }
        // U+200B, U+200E and U+200F, U+2028 to U+202E, U+2060 to U+206F and
        // U+FEFF. Not U+200C and U+200D, which Persian and emoji are spelt with.
        const bool marks = a == 0xE2U && b == 0x80U &&
                           (c == 0x8BU || c == 0x8EU || c == 0x8FU || (c >= 0xA8U && c <= 0xAEU));
        const bool isolates = a == 0xE2U && b == 0x81U && c >= 0xA0U && c <= 0xAFU;
        const bool byte_order = a == 0xEFU && b == 0xBBU && c == 0xBFU;
        if (marks || isolates || byte_order) {
            i += 3;
            continue;
        }
        out.push_back(raw[i]);
        i += 1;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out.empty() ? std::string("Unnamed device") : out;
}

namespace phones_detail {

[[nodiscard]] inline std::string text_of(const json::Value& from, std::string_view key)
{
    const json::Value* value = from.find(key);
    return value != nullptr && value->is_string() ? value->text : std::string();
}

[[nodiscard]] inline bool true_of(const json::Value& from, std::string_view key)
{
    const json::Value* value = from.find(key);
    return value != nullptr && value->is_bool() && value->boolean;
}

[[nodiscard]] inline std::optional<std::int64_t> number_of(const json::Value& from,
                                                           std::string_view key)
{
    return json::as_integer(from.find(key), true);
}

}  // namespace phones_detail

[[nodiscard]] inline PhoneDevice read_device(const json::Value& from)
{
    using namespace phones_detail;
    PhoneDevice out;
    out.id = text_of(from, "id");
    out.name = clean_device_name(text_of(from, "name"));
    out.paired_ms = number_of(from, "pairedMs").value_or(0);
    out.last_seen_ms = number_of(from, "lastSeenMs");
    out.network = text_of(from, "network");
    out.address = text_of(from, "address");
    out.connected = true_of(from, "connected");
    out.controlling = true_of(from, "controlling");
    return out;
}

[[nodiscard]] inline std::vector<PhoneDevice> read_devices(const json::Value* items)
{
    std::vector<PhoneDevice> out;
    if (items == nullptr) {
        return out;
    }
    for (const json::Value& item : items->items) {
        PhoneDevice device = read_device(item);
        // Without an id it can be neither renamed nor revoked.
        if (!device.id.empty()) {
            out.push_back(std::move(device));
        }
    }
    return out;
}

[[nodiscard]] inline GatewayStatus read_status(const json::Value& from)
{
    using namespace phones_detail;
    GatewayStatus out;
    out.computer = text_of(from, "computer");
    if (const json::Value* listening = from.find("listening"); listening != nullptr) {
        for (const json::Value& item : listening->items) {
            out.listening.push_back({text_of(item, "address"), text_of(item, "network")});
        }
    }
    if (const json::Value* networks = from.find("networks"); networks != nullptr) {
        for (const json::Value& item : networks->items) {
            // Goes on the command line of an elevated program, so only what
            // reads as a network is kept, and as this program writes it.
            if (const auto parsed = gateway::parse_private_network(item.text); parsed.network) {
                out.networks.push_back(gateway::network_text(*parsed.network));
            }
        }
    }
    if (const json::Value* firewall = from.find("firewall"); firewall != nullptr) {
        out.lan_rule = true_of(*firewall, "lan");
        if (const json::Value* zerotier = firewall->find("zerotier");
            zerotier != nullptr && zerotier->is_bool()) {
            out.zerotier_rule = zerotier->boolean;
        }
        if (const json::Value* networks = firewall->find("networks");
            networks != nullptr && networks->is_bool()) {
            out.networks_rule = networks->boolean;
        }
        out.firewall_error = text_of(*firewall, "error");
    }
    return out;
}

// ---------------------------------------------------------------------------
// Words
// ---------------------------------------------------------------------------

[[nodiscard]] inline std::string network_words(std::string_view network)
{
    return network == "lan"        ? "local network"
           : network == "zerotier" ? "ZeroTier"
                                   : std::string(network);
}

// Rounded up, so it reads 0:00 only when nothing is left.
[[nodiscard]] inline std::string countdown_words(std::int64_t left_ms)
{
    const std::int64_t seconds = left_ms <= 0 ? 0 : (left_ms + 999) / 1000;
    const std::string rest = std::to_string(seconds % 60);
    return std::to_string(seconds / 60) + ":" + (rest.size() < 2 ? "0" : "") + rest;
}

// How long ago, to the unit a person would say it in. A time ahead of this
// clock is now: the two are the same computer's, a moment apart.
[[nodiscard]] inline std::string ago_words(std::int64_t now_ms, std::int64_t then_ms)
{
    constexpr std::int64_t kMinute = 60'000;
    constexpr std::int64_t kHour = 60 * kMinute;
    constexpr std::int64_t kDay = 24 * kHour;
    const std::int64_t gone = now_ms - then_ms;
    const auto say = [gone](std::int64_t unit, const char* name) {
        const std::int64_t count = gone / unit;
        return std::to_string(count) + " " + name + (count == 1 ? "" : "s") + " ago";
    };
    if (gone < kMinute) {
        return "just now";
    }
    if (gone < kHour) {
        return say(kMinute, "minute");
    }
    if (gone < kDay) {
        return say(kHour, "hour");
    }
    if (gone < 14 * kDay) {
        return say(kDay, "day");
    }
    if (gone < 60 * kDay) {
        return say(7 * kDay, "week");
    }
    if (gone < 730 * kDay) {
        return say(30 * kDay, "month");
    }
    return say(365 * kDay, "year");
}

// The line under a device's name.
[[nodiscard]] inline std::string device_use_words(const PhoneDevice& device, std::int64_t now_ms)
{
    const std::string over =
        device.network.empty() ? std::string()
        : device.network == "lan" ? std::string(" on the local network")
                                  : " over " + network_words(device.network);
    if (device.connected) {
        return "Connected now" + over;
    }
    if (device.last_seen_ms.has_value()) {
        return "Last used " + ago_words(now_ms, *device.last_seen_ms) + over;
    }
    return "Paired " + ago_words(now_ms, device.paired_ms) + ", not used since";
}

[[nodiscard]] inline std::string listening_words(const GatewayStatus& status)
{
    std::string out;
    for (const GatewayAddress& one : status.listening) {
        out += out.empty() ? "Listening on " : ", ";
        out += one.address;
        if (!one.network.empty()) {
            out += " (" + network_words(one.network) + ")";
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// The conversation
// ---------------------------------------------------------------------------

enum class PairingView : std::uint8_t {
    None,
    Starting,  // asked for, no answer yet
    Showing,
    Paired,
    Expired,
    Cancelled,  // by something other than this page
    TooManyTries,
    Refused,  // the gateway would not make a code
    Lost,     // the gateway went away with the code on screen
};

struct Pairing {
    PairingView view = PairingView::None;
    std::string url;
    std::int64_t deadline_ms = 0;  // on the caller's steady clock
    std::string device;            // Paired: who
    std::string problem;           // Refused: the gateway's sentence
};

// The sentence for a pairing that is over, empty while one is not.
[[nodiscard]] inline std::string pairing_words(const Pairing& pairing)
{
    switch (pairing.view) {
        case PairingView::Paired:
            return pairing.device + " is paired. It can use this radio from now on.";
        case PairingView::Expired: return "The code ran out before anything used it.";
        case PairingView::Cancelled:
            return "The code was cancelled. A pairing started from another window replaces the "
                   "one here.";
        case PairingView::TooManyTries:
            return "The code was cancelled after too many wrong tries. If that was not you, "
                   "something else on the network is guessing.";
        case PairingView::Refused:
            return pairing.problem.empty() ? "The gateway could not make a code."
                                           : pairing.problem;
        case PairingView::Lost: return "The gateway stopped, so the code no longer works.";
        case PairingView::None:
        case PairingView::Starting:
        case PairingView::Showing: break;
    }
    return {};
}

class PhonesState {
public:
    [[nodiscard]] const std::vector<PhoneDevice>& devices() const { return devices_; }
    [[nodiscard]] const std::optional<GatewayStatus>& status() const { return status_; }
    [[nodiscard]] const Pairing& pairing() const { return pairing_; }

    // Why the last rename or revoke did not happen.
    [[nodiscard]] const std::string& problem() const { return problem_; }

    // Each of these returns the line to send, without its newline.
    [[nodiscard]] std::string ask_status() { return request(Op::Status, "status"); }

    [[nodiscard]] std::string start_pairing()
    {
        pairing_ = {};
        pairing_.view = PairingView::Starting;
        std::string line = request(Op::PairStart, "pairStart");
        pair_request_ = last_id_;
        return line;
    }

    // Also puts away the result of one that is over. Empty when there is no
    // code out and so nothing to tell the gateway.
    [[nodiscard]] std::string cancel_pairing()
    {
        const bool live = code_is_out();
        pairing_ = {};
        return live ? request(Op::PairCancel, "pairCancel") : std::string();
    }

    [[nodiscard]] std::string rename(std::string_view device, std::string_view name)
    {
        problem_.clear();
        return request(Op::Rename, "rename", {{"device", device}, {"name", name}});
    }

    [[nodiscard]] std::string revoke(std::string_view device)
    {
        problem_.clear();
        return request(Op::Revoke, "revoke", {{"device", device}});
    }

    // Why the last change to the further networks did not happen.
    [[nodiscard]] const std::string& network_problem() const { return network_problem_; }

    // Empty when it is not a network that can be allowed, with the reason in
    // network_problem().
    [[nodiscard]] std::string allow_network(std::string_view text)
    {
        const gateway::ParsedNetwork parsed = gateway::parse_private_network(text);
        network_problem_ = parsed.problem;
        return parsed.network ? request(Op::Network, "allowNetwork",
                                        {{"network", gateway::network_text(*parsed.network)}})
                              : std::string();
    }

    [[nodiscard]] std::string forget_network(std::string_view network)
    {
        network_problem_.clear();
        return request(Op::Network, "forgetNetwork", {{"network", network}});
    }

    // One line from the gateway. False when it was not one this page knows,
    // which a newer gateway may well send and is not an error.
    bool take(std::string_view line, std::int64_t steady_ms)
    {
        const auto parsed = json::parse(line);
        if (!parsed || !parsed->is_object()) {
            return false;
        }
        if (const json::Value* event = parsed->find("event"); event != nullptr) {
            return take_event(event->text, *parsed);
        }
        const auto id = phones_detail::number_of(*parsed, "id");
        const auto asked = id.has_value() ? pending_.find(*id) : pending_.end();
        if (asked == pending_.end()) {
            return false;
        }
        const Op op = asked->second;
        pending_.erase(asked);
        const json::Value* result = parsed->find("result");
        const bool ok = phones_detail::true_of(*parsed, "ok") && result != nullptr;
        take_reply(op, *id, ok ? result : nullptr, phones_detail::text_of(*parsed, "error"),
                   steady_ms);
        return true;
    }

    // The gateway sends an event when a code runs out. This is for the moment
    // the clock says so and the event has not come.
    bool tick(std::int64_t steady_ms)
    {
        if (pairing_.view != PairingView::Showing || steady_ms < pairing_.deadline_ms) {
            return false;
        }
        end_pairing(PairingView::Expired);
        return true;
    }

    // The connection closed, and with it any code it had out.
    void disconnected()
    {
        if (code_is_out()) {
            end_pairing(PairingView::Lost);
        }
        devices_.clear();
        status_.reset();
        pending_.clear();
        problem_.clear();
        network_problem_.clear();
    }

private:
    enum class Op : std::uint8_t { Status, PairStart, PairCancel, Rename, Revoke, Network };

    [[nodiscard]] bool code_is_out() const
    {
        return pairing_.view == PairingView::Starting || pairing_.view == PairingView::Showing;
    }

    void end_pairing(PairingView view)
    {
        pairing_ = {};
        pairing_.view = view;
    }

    [[nodiscard]] std::string request(
        Op op, std::string_view name,
        std::initializer_list<std::pair<std::string_view, std::string_view>> arguments = {})
    {
        json::Value line = json::object();
        line.set("id", json::integer(++last_id_));
        line.set("op", json::string(std::string(name)));
        for (const auto& [key, value] : arguments) {
            line.set(std::string(key), json::string(std::string(value)));
        }
        pending_.emplace(last_id_, op);
        return json::write(line, 0);
    }

    bool take_event(std::string_view event, const json::Value& body)
    {
        if (event == "devices") {
            devices_ = read_devices(body.find("items"));
            return true;
        }
        if (event == "status") {
            if (const json::Value* result = body.find("result"); result != nullptr) {
                status_ = read_status(*result);
                return true;
            }
            return false;
        }
        if (event != "pairing") {
            return false;
        }
        const std::string state = phones_detail::text_of(body, "state");
        if (state == "paired") {
            // Also just after the clock here ran out: the gateway's is the one
            // that decides. Not after Cancel, whose page has moved on.
            if (pairing_.view != PairingView::Showing && pairing_.view != PairingView::Expired) {
                return false;
            }
            end_pairing(PairingView::Paired);
            const json::Value* device = body.find("device");
            pairing_.device =
                device != nullptr ? read_device(*device).name : std::string("The device");
            return true;
        }

        // Only for the code on screen. While Starting, this is the end of the
        // one the new code replaces.
        if (pairing_.view != PairingView::Showing) {
            return false;
        }
        if (state == "expired") {
            end_pairing(PairingView::Expired);
        } else if (state == "tooManyTries") {
            end_pairing(PairingView::TooManyTries);
        } else {
            end_pairing(PairingView::Cancelled);
        }
        return true;
    }

    void take_reply(Op op, std::int64_t id, const json::Value* result, std::string error,
                    std::int64_t steady_ms)
    {
        switch (op) {
            case Op::Status:
                if (result != nullptr) {
                    status_ = read_status(*result);
                }
                return;
            case Op::PairStart: {
                // Cancelled or asked for again since.
                if (id != pair_request_ || pairing_.view != PairingView::Starting) {
                    return;
                }
                std::string url =
                    result != nullptr ? phones_detail::text_of(*result, "url") : std::string();
                if (url.empty()) {
                    end_pairing(PairingView::Refused);
                    pairing_.problem = std::move(error);
                    return;
                }
                pairing_.view = PairingView::Showing;
                pairing_.url = std::move(url);
                pairing_.deadline_ms =
                    steady_ms + phones_detail::number_of(*result, "expiresInMs").value_or(0);
                return;
            }
            case Op::Rename:
            case Op::Revoke:
                if (result == nullptr) {
                    problem_ = !error.empty()     ? std::move(error)
                               : op == Op::Rename ? "The gateway did not rename it."
                                                  : "The gateway did not revoke it.";
                }
                return;
            case Op::Network:
                if (result == nullptr) {
                    network_problem_ =
                        !error.empty() ? std::move(error) : "The gateway did not change it.";
                }
                return;
            case Op::PairCancel: return;
        }
    }

    std::vector<PhoneDevice> devices_;
    std::optional<GatewayStatus> status_;
    Pairing pairing_;
    std::string problem_;
    std::string network_problem_;
    std::map<std::int64_t, Op> pending_;
    std::int64_t last_id_ = 0;
    std::int64_t pair_request_ = 0;
};

// ---------------------------------------------------------------------------
// Which notice to show
// ---------------------------------------------------------------------------

enum class GatewayLink : std::uint8_t {
    Connecting,
    Connected,
    Absent,   // nothing has the pipe
    Refused,  // something has it and it is not this account's gateway
};

struct PhonesFacts {
    GatewayLink link = GatewayLink::Connecting;
    bool gateway_beside = false;  // revenant-gateway.exe is beside this program
    bool starting = false;        // started from here and not answering yet
    const GatewayStatus* status = nullptr;
};

enum class PhonesNotice : std::uint8_t {
    None,
    Connecting,
    Missing,
    NotRunning,
    Starting,
    Refused,
    NoAddress,
    FirewallUnread,
    FirewallMissing,
};

// One at a time, the first thing in the way: a firewall rule helps nobody
// while the gateway listens nowhere, and neither means anything while it is
// not running.
[[nodiscard]] inline PhonesNotice phones_notice(const PhonesFacts& facts)
{
    switch (facts.link) {
        case GatewayLink::Refused: return PhonesNotice::Refused;
        case GatewayLink::Absent:
        case GatewayLink::Connecting:
            if (facts.starting) {
                return PhonesNotice::Starting;
            }
            if (facts.link == GatewayLink::Connecting) {
                return PhonesNotice::Connecting;
            }
            return facts.gateway_beside ? PhonesNotice::NotRunning : PhonesNotice::Missing;
        case GatewayLink::Connected: break;
    }
    if (facts.status == nullptr) {
        return PhonesNotice::None;
    }
    if (facts.status->listening.empty()) {
        return PhonesNotice::NoAddress;
    }
    if (!facts.status->firewall_error.empty()) {
        return PhonesNotice::FirewallUnread;
    }
    if (!facts.status->lan_rule || !facts.status->zerotier_rule.value_or(true) ||
        !facts.status->networks_rule.value_or(true)) {
        return PhonesNotice::FirewallMissing;
    }
    return PhonesNotice::None;
}

// Which way in the firewall has no rule for.
[[nodiscard]] inline std::string firewall_words(const GatewayStatus& status)
{
    const bool zerotier_missing = !status.zerotier_rule.value_or(true);
    if (status.lan_rule && !zerotier_missing) {
        return "Windows Firewall does not let phones and tablets in from every other network "
               "allowed below.";
    }
    const std::string from = !status.lan_rule && zerotier_missing
                                 ? "the local network or ZeroTier"
                             : zerotier_missing ? "ZeroTier"
                                                : "the local network";
    return "Windows Firewall has no rule that lets phones and tablets in from " + from + ".";
}

// What the rule is added with. The gateway writes it for its own networks and
// the ones named here.
[[nodiscard]] inline std::wstring firewall_arguments(const GatewayStatus& status)
{
    std::wstring out = L"firewall add";
    for (const std::string& network : status.networks) {
        out += L" " + std::wstring(network.begin(), network.end());
    }
    return out;
}

// ---------------------------------------------------------------------------
// The sign-in entry
// ---------------------------------------------------------------------------

inline constexpr const wchar_t* kGatewayRunValue = gateway::kRunValue;

[[nodiscard]] inline std::wstring run_command(std::wstring_view program)
{
    return L"\"" + std::wstring(program) + L"\"";
}

// Whether a Run value starts this very program. One that names another copy
// does not count as on, and switching on replaces it.
[[nodiscard]] inline bool run_command_starts(std::wstring_view command, std::wstring_view program)
{
    const std::wstring wanted = run_command(program);
    const auto lower = [](wchar_t c) {
        return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
    };
    return command.size() == wanted.size() &&
           std::equal(command.begin(), command.end(), wanted.begin(),
                      [&](wchar_t a, wchar_t b) { return lower(a) == lower(b); });
}

}  // namespace revenant::ui
