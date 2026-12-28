#include "tools/gateway/phones.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <utility>

#include "tools/gateway/commands.h"

namespace revenant::gateway {

namespace {

[[nodiscard]] std::string address_json(const ListenAddress& address)
{
    return JsonObject()
        .add_string("address", ipv4_text(address.address))
        .add_string("network", network_name(address.network))
        .str();
}

[[nodiscard]] std::string addresses_json(const std::vector<ListenAddress>& addresses)
{
    std::vector<std::string> out;
    for (const ListenAddress& address : addresses) {
        out.push_back(address_json(address));
    }
    return json_list(out);
}

[[nodiscard]] std::string failed(std::uint64_t id, std::string_view why)
{
    return JsonObject().add_u64("id", id).add_bool("ok", false).add_string("error", why).str();
}

[[nodiscard]] std::string event(std::string_view name, std::string_view member,
                                const std::string& json)
{
    return base::event(name, JsonObject().add_raw(member, json));
}

void text_or_null(JsonObject& out, std::string_view key, const std::string& text)
{
    if (text.empty()) {
        out.add_null(key);
    } else {
        out.add_string(key, text);
    }
}

}  // namespace

Phones::Phones(PhonesConfig config, DeviceStore& devices, PairingCode& code, Hub& hub, Loop& loop,
               Send send)
    : config_(std::move(config)),
      devices_(devices),
      code_(code),
      hub_(hub),
      loop_(loop),
      send_(std::move(send))
{
}

void Phones::connected(AdminClientId client)
{
    loop_.post([this, client] {
        clients_.insert(client);
        hub_.watch(true);
        send_(client, event("devices", "items", items()));
    });
}

void Phones::line(AdminClientId client, std::string_view text)
{
    loop_.post([this, client, text = std::string(text)] { answer(client, text); });
}

void Phones::disconnected(AdminClientId client)
{
    loop_.post([this, client] {
        clients_.erase(client);
        hub_.watch(!clients_.empty());
        if (pairing_for_ == client) {
            pairing_for_.reset();
            code_.cancel();
        }
    });
}

void Phones::answer(AdminClientId client, std::string_view text)
{
    // The arguments sit beside the id here, so the whole line is read as the
    // arguments of a command.
    const auto wrapped = as_args(text);
    const auto id = wrapped ? wrapped->get_u64("id") : fail("not an object");
    const auto op = wrapped ? wrapped->get_string("op") : fail("not an object");
    if (!id || !op) {
        send_(client, failed(id.value_or(0), "That is not a request."));
        return;
    }
    if (*op == "status") {
        // The rule may have been added a moment ago, which nothing tells.
        asked_status_.emplace_back(client, *id);
        config_.read_firewall();
        return;
    }
    const auto result = run(client, *op, *wrapped);
    send_(client, result ? JsonObject()
                               .add_u64("id", *id)
                               .add_bool("ok", true)
                               .add_raw("result", *result)
                               .str()
                         : failed(*id, result.error().message));
}

Answer<std::string> Phones::run(AdminClientId client, const std::string& op,
                                const base::Command& args)
{
    if (op == "list") {
        return JsonObject().add_raw("items", items()).str();
    }
    if (op == "pairStart") {
        const auto hosts = config_.listening();
        if (hosts.empty()) {
            return refuse(code::kRefused,
                          "This computer is on no network that phones and tablets can use. "
                          "Connect it to a private network or to ZeroTier.");
        }
        if (pairing_for_) {
            pairing_over("cancelled");
        }
        const auto now = std::chrono::steady_clock::now();
        const Bytes secret = code_.start(now);
        pairing_for_ = client;
        return JsonObject()
            .add_string("url", pairing_url(hosts, config_.port(), config_.fingerprint, secret))
            .add_i64("expiresInMs",
                     std::chrono::duration_cast<std::chrono::milliseconds>(kCodeLife).count())
            .add_raw("hosts", addresses_json(hosts))
            .str();
    }
    if (op == "pairCancel") {
        if (pairing_for_) {
            code_.cancel();
            pairing_over("cancelled");
        }
        return "{}";
    }
    if (const auto network = args.get_string("network");
        network && (op == "allowNetwork" || op == "forgetNetwork")) {
        if (const auto done = config_.change_network(op == "allowNetwork", *network); !done) {
            return refuse(code::kRefused, done.error().message);
        }
        changed();
        return "{}";
    }
    const auto id = args.get_string("device");
    if (op == "rename" && id) {
        const auto name = args.get_string("name");
        if (!name) {
            return refuse(code::kBadArgs, "A name is needed.");
        }
        const auto kept = devices_.rename(*id, *name);
        if (!kept) {
            return std::unexpected(unsaved_refusal(kept.error()));
        }
        hub_.renamed(*id, *kept);
        return JsonObject().add_string("device", *id).add_string("name", *kept).str();
    }
    if (op == "revoke" && id) {
        if (const auto removed = devices_.remove(*id); !removed) {
            return std::unexpected(unsaved_refusal(removed.error()));
        }
        hub_.revoked(*id);
        return "{}";
    }
    return refuse(code::kBadArgs, "That is not a request this gateway knows.");
}

std::string Phones::status() const
{
    JsonObject firewall;
    firewall.add_bool("lan", firewall_.state.lan);
    if (firewall_.state.zerotier) {
        firewall.add_bool("zerotier", *firewall_.state.zerotier);
    } else {
        firewall.add_null("zerotier");
    }
    if (firewall_.state.networks) {
        firewall.add_bool("networks", *firewall_.state.networks);
    } else {
        firewall.add_null("networks");
    }
    if (!firewall_.error.empty()) {
        firewall.add_string("error", firewall_.error);
    }
    std::vector<std::string> networks;
    for (const PrivateNetwork& network : config_.networks()) {
        networks.push_back(json_string(network_text(network)));
    }
    JsonObject out;
    out.add_string("version", config_.version)
        .add_u64("pid", GetCurrentProcessId())
        .add_u64("port", config_.port())
        .add_string("computer", config_.computer)
        .add_raw("listening", addresses_json(config_.listening()))
        .add_raw("networks", json_list(networks))
        .add_raw("firewall", firewall.str());
    text_or_null(out, "holder", hub_.holder_name().value_or(""));
    return out.str();
}

std::string Phones::device(const Device& d) const
{
    JsonObject out;
    out.add_string("id", d.id).add_string("name", d.name).add_i64("pairedMs", d.paired_ms);
    if (d.last_seen_ms) {
        out.add_i64("lastSeenMs", *d.last_seen_ms);
    } else {
        out.add_null("lastSeenMs");
    }
    text_or_null(out, "network", d.network);
    text_or_null(out, "address", d.address);
    out.add_bool("connected", hub_.connected(d.id)).add_bool("controlling", hub_.controlling(d.id));
    return out.str();
}

std::string Phones::items() const
{
    std::vector<std::string> out;
    for (const Device& d : devices_.list()) {
        out.push_back(device(d));
    }
    return json_list(out);
}

void Phones::send_all(const std::string& text)
{
    for (const AdminClientId client : clients_) {
        send_(client, text);
    }
}

void Phones::set_firewall(FirewallAnswer answer)
{
    firewall_ = std::move(answer);
    const std::string text = status();
    for (const auto& [client, id] : std::exchange(asked_status_, {})) {
        send_(client, JsonObject()
                          .add_u64("id", id)
                          .add_bool("ok", true)
                          .add_raw("result", text)
                          .str());
    }
    changed();
}

void Phones::changed()
{
    if (std::string text = status(); text != sent_status_) {
        sent_status_ = std::move(text);
        send_all(event("status", "result", sent_status_));
    }
    if (std::string text = items(); text != sent_items_) {
        sent_items_ = std::move(text);
        send_all(event("devices", "items", sent_items_));
    }
}

void Phones::paired(const Device& d)
{
    if (pairing_for_) {
        pairing_over("paired", device(d));
    }
    changed();
}

void Phones::pairing_over(std::string_view state, const std::string& device_json)
{
    JsonObject out;
    out.add_string("state", state);
    if (!device_json.empty()) {
        out.add_raw("device", device_json);
    }
    send_(*pairing_for_, base::event("pairing", out));
    pairing_for_.reset();
}

void Phones::tick()
{
    if (!pairing_for_) {
        return;
    }
    switch (code_.state(std::chrono::steady_clock::now())) {
    case PairingCode::State::Expired:
        pairing_over("expired");
        break;
    case PairingCode::State::TooManyTries:
        pairing_over("tooManyTries");
        break;
    default:
        break;
    }
}

}  // namespace revenant::gateway
