#include "tools/gateway/opening.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr std::size_t kNonceBytes = 32;
constexpr std::size_t kCodeBytes = 16;
constexpr std::size_t kPastCodes = 16;

constexpr std::size_t kMaxOpening = 8;
// The rest of them are for addresses a client has authenticated from, so that a
// computer with an address on both networks cannot fill them all.
constexpr std::size_t kMaxOpeningStrangers = 6;
constexpr std::size_t kMaxOpeningPerAddress = 4;
constexpr std::size_t kMaxPerAddressMinute = 60;
constexpr std::size_t kMaxStrangersMinute = 120;
constexpr std::size_t kMaxKnown = 256;

}  // namespace

// ---- PairingCode ----------------------------------------------------------------

Bytes PairingCode::start(SteadyTime now)
{
    const std::lock_guard lock(mutex_);
    if (code_) {
        retire(State::Cancelled);
    }
    code_ = random_bytes(kCodeBytes);
    ends_ = now + kCodeLife;
    last_ = State::Showing;
    wrong_.clear();
    return *code_;
}

void PairingCode::cancel()
{
    const std::lock_guard lock(mutex_);
    if (code_) {
        retire(State::Cancelled);
    }
}

void PairingCode::retire(State why)
{
    // The digest, so an old code can still be told from a wrong one without
    // keeping it.
    past_.push_back(sha256(*code_));
    if (past_.size() > kPastCodes) {
        past_.pop_front();
    }
    std::ranges::fill(*code_, std::uint8_t{0});
    code_.reset();
    last_ = why;
}

PairingCode::Try PairingCode::spend(ByteView code, std::string_view address, SteadyTime now)
{
    const std::lock_guard lock(mutex_);
    if (code_ && now >= ends_) {
        retire(State::Expired);
    }
    if (code_ && constant_time_equal(*code_, code)) {
        retire(State::Spent);
        return Try::Right;
    }
    const Digest digest = sha256(code);
    bool past = false;
    for (const Digest& old : past_) {
        past = constant_time_equal(old, digest) || past;
    }
    if (past) {
        // Not a guess: whoever sends it once saw it on the screen.
        return Try::Expired;
    }
    if (code_) {
        auto it = wrong_.find(address);
        if (it == wrong_.end()) {
            it = wrong_.emplace(std::string(address), 0).first;
        }
        if (++it->second >= kWrongCodesAllowed) {
            retire(State::TooManyTries);
        }
    }
    return Try::Wrong;
}

PairingCode::State PairingCode::state(SteadyTime now) const
{
    const std::lock_guard lock(mutex_);
    return code_ && now >= ends_ ? State::Expired : last_;
}

std::optional<std::chrono::milliseconds> PairingCode::remaining(SteadyTime now) const
{
    const std::lock_guard lock(mutex_);
    if (!code_ || now >= ends_) {
        return std::nullopt;
    }
    return std::chrono::ceil<std::chrono::milliseconds>(ends_ - now);
}

std::string pairing_url(std::span<const ListenAddress> addresses, std::uint16_t port,
                        const Digest& fingerprint, ByteView code)
{
    std::string url = "revenant://pair?v=" + std::to_string(kProtocolVersion);
    for (const ListenAddress& a : addresses) {
        url += "&h=" + ipv4_text(a.address);
    }
    url += "&p=" + std::to_string(port);
    url += "&f=" + base64url(fingerprint);
    url += "&c=" + base64url(code);
    return url;
}

// ---- OpeningLimits ----------------------------------------------------------------

void OpeningLimits::trim(SteadyTime now)
{
    const auto old = [&](SteadyTime t) { return now - t >= 1min; };
    while (!strangers_.empty() && old(strangers_.front())) {
        strangers_.pop_front();
    }
    for (auto it = recent_.begin(); it != recent_.end();) {
        while (!it->second.empty() && old(it->second.front())) {
            it->second.pop_front();
        }
        it = it->second.empty() ? recent_.erase(it) : std::next(it);
    }
}

bool OpeningLimits::admit(std::uint64_t connection, const std::string& address, SteadyTime now)
{
    trim(now);
    const auto same = std::ranges::count(opening_, address, [](const auto& e) { return e.second; });
    if (opening_.size() >= kMaxOpening || static_cast<std::size_t>(same) >= kMaxOpeningPerAddress) {
        return false;
    }
    const bool known = known_.contains(address);
    const auto strangers = std::ranges::count_if(
        opening_, [this](const auto& e) { return !known_.contains(e.second); });
    if (!known && static_cast<std::size_t>(strangers) >= kMaxOpeningStrangers) {
        return false;
    }
    const auto recent = recent_.find(address);
    if ((recent != recent_.end() && recent->second.size() >= kMaxPerAddressMinute) ||
        (!known && strangers_.size() >= kMaxStrangersMinute)) {
        return false;
    }
    opening_.emplace(connection, address);
    recent_[address].push_back(now);
    if (!known) {
        strangers_.push_back(now);
    }
    return true;
}

void OpeningLimits::opened(std::uint64_t connection)
{
    const auto it = opening_.find(connection);
    if (it == opening_.end()) {
        return;
    }
    if (known_.size() < kMaxKnown) {
        known_.insert(it->second);
    }
    opening_.erase(it);
}

void OpeningLimits::closed(std::uint64_t connection) { opening_.erase(connection); }

bool RefusedPeers::should_say(Ipv4 peer, SteadyTime now)
{
    while (!said_.empty() && now - said_.front().second >= 1h) {
        said_.pop_front();
    }
    if (said_.size() >= 20 ||
        std::ranges::find(said_, peer, &std::pair<Ipv4, SteadyTime>::first) != said_.end()) {
        return false;
    }
    said_.emplace_back(peer, now);
    return true;
}

// ---- Opening ------------------------------------------------------------------------

Opening::Opening(const Digest& fingerprint, PairingCode& code, DeviceStore& devices,
                 std::string address, std::string network)
    : fingerprint_(fingerprint),
      code_(code),
      devices_(devices),
      address_(std::move(address)),
      network_(std::move(network)),
      nonce_(random_bytes(kNonceBytes))
{
}

std::string Opening::hello() const
{
    return event("hello", JsonObject()
                              .add_i64("v", kProtocolVersion)
                              .add_i64("min", kOldestProtocolVersion)
                              .add_string("nonce", base64(nonce_)));
}

Opening::Result Opening::answer(std::string_view json, SteadyTime now, std::int64_t now_ms)
{
    const auto parsed = parse_client_message(json);
    if (!parsed) {
        return {};
    }
    const base::Command& command = parsed->command;
    const bool pairing = command.op == "pair";
    if (parsed->refusal || (!pairing && command.op != "auth")) {
        return {};
    }
    const auto refused = [&](std::string_view why, std::string message) {
        return Result{std::nullopt, error_reply(command.id, Refusal{why, std::move(message)})};
    };

    const auto version = command.get_u64("v");
    if (!version || *version < 1) {
        return refused(code::kBadArgs, "v must be a protocol version.");
    }
    if (*version < static_cast<std::uint64_t>(kOldestProtocolVersion)) {
        const std::string error =
            JsonObject()
                .add_string("code", code::kVersion)
                .add_string("message", "This computer's Revenant no longer speaks that version.")
                .add_i64("v", kProtocolVersion)
                .add_i64("min", kOldestProtocolVersion)
                .str();
        return Result{std::nullopt, JsonObject()
                                        .add_u64("id", command.id)
                                        .add_bool("ok", false)
                                        .add_raw("error", error)
                                        .str()};
    }

    Opened opened;
    opened.id = command.id;
    opened.version = static_cast<int>(
        std::min<std::uint64_t>(*version, static_cast<std::uint64_t>(kProtocolVersion)));

    const auto text = [&](std::string_view key) { return command.get_string(key).value_or(""); };
    const auto signature = from_base64(text("sig"));
    constexpr const char* kBadSig = "The signature does not match this device's key.";

    if (pairing) {
        const auto key = from_base64(text("key"));
        const auto code = from_base64url(text("code"));
        if (!command.get_string("name")) {
            return refused(code::kBadArgs, "pair needs a name.");
        }
        if (!key || !valid_public_key(*key) || !signature ||
            !verify_signature(*key, opening_message("pair", nonce_, fingerprint_), *signature)) {
            return refused(code::kBadSignature, kBadSig);
        }
        const auto tried = code ? code_.spend(*code, address_, now) : PairingCode::Try::Wrong;
        if (tried == PairingCode::Try::Wrong) {
            return refused(code::kCodeWrong, "That is not the code this computer is showing.");
        }
        if (tried == PairingCode::Try::Expired) {
            return refused(code::kCodeExpired, "That code can no longer be used. Show a new one.");
        }
        auto device = devices_.pair(*key, text("name"), now_ms);
        if (!device) {
            return refused(code::kBusy, "This computer could not keep the pairing. Try again.");
        }
        opened.device = std::move(*device);
        opened.paired = true;
    } else {
        // The same answer whether the id was never here or its key was removed.
        auto device = devices_.find(text("device"));
        if (!device) {
            return refused(code::kRevoked, "This device is not paired with this computer.");
        }
        if (!signature ||
            !verify_signature(device->key, opening_message("auth", nonce_, fingerprint_),
                              *signature)) {
            return refused(code::kBadSignature, kBadSig);
        }
        opened.device = std::move(*device);
        opened.resume = text("resume");
    }
    devices_.seen(opened.device.id, now_ms, network_, address_);
    return Result{std::move(opened), {}};
}

std::string opened_reply(std::uint64_t id, const OpenedReply& reply)
{
    std::string hosts = "[";
    for (const ListenAddress& host : reply.hosts) {
        hosts += (hosts.size() > 1 ? "," : "") + JsonObject()
                                                     .add_string("address", ipv4_text(host.address))
                                                     .add_string("network", network_name(host.network))
                                                     .str();
    }
    hosts += ']';
    return ok_reply(id, JsonObject()
                            .add_string("device", reply.device)
                            .add_string("computer", reply.computer)
                            .add_i64("v", reply.version)
                            .add_raw("hosts", hosts)
                            .add_bool("resumed", reply.resumed)
                            .add_string("resume", reply.resume)
                            .add_string("gateway", reply.gateway)
                            .add_string("engine", reply.engine)
                            .str());
}

}  // namespace revenant::gateway
