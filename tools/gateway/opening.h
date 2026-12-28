// The opening of a connection: hello, then pair or auth, and the limits that
// stand in front of both. No sockets and no kj, so every rule is tested with a
// clock and a table.
//
// UNTIL ONE OF THEM SUCCEEDS the gateway says nothing about this computer: no
// name, no product version, no radio state, and no more than one error.
//
// THE SIGNATURE is checked before the code, so a client that cannot prove a key
// neither spends the code nor learns whether it was right.

#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tools/gateway/crypto.h"
#include "tools/gateway/devices.h"
#include "tools/gateway/networks.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway {

using SteadyTime = std::chrono::steady_clock::time_point;

inline constexpr std::chrono::minutes kCodeLife{10};
inline constexpr std::chrono::seconds kOpeningDeadline{10};
inline constexpr int kWrongCodesAllowed = 5;

// ---- The one-time code --------------------------------------------------------

// The code the desktop is showing. Thread safe: the pipe starts and cancels it,
// the loop spends it.
class PairingCode {
public:
    enum class Try : std::uint8_t { Right, Wrong, Expired };

    // Replaces a code already showing. 16 random bytes.
    [[nodiscard]] Bytes start(SteadyTime now);
    void cancel();

    // Right spends the code. Wrong counts against the address, and the fifth
    // from one address cancels the code. Expired is for a code that was once
    // shown: spent, cancelled or too old. Compared in constant time.
    [[nodiscard]] Try spend(ByteView code, std::string_view address, SteadyTime now);

    enum class State : std::uint8_t { None, Showing, Spent, Cancelled, Expired, TooManyTries };
    [[nodiscard]] State state(SteadyTime now) const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> remaining(SteadyTime now) const;

private:
    void retire(State why);

    mutable std::mutex mutex_;
    std::optional<Bytes> code_;
    SteadyTime ends_{};
    State last_ = State::None;
    std::map<std::string, int, std::less<>> wrong_;
    // Digests of codes no longer usable, newest last.
    std::deque<Digest> past_;
};

// revenant://pair?v=1&h=...&p=...&f=...&c=...
[[nodiscard]] std::string pairing_url(std::span<const ListenAddress> addresses, std::uint16_t port,
                                      const Digest& fingerprint, ByteView code);

// ---- Who may open a connection ----------------------------------------------------

// 8 connections that have not authenticated at once, 4 for one address; 60 new
// connections a minute for one address; 120 a minute in total from addresses
// that have never authenticated. Loop only.
class OpeningLimits {
public:
    // Asked before the TLS handshake. True counts the connection as opening
    // until opened() or closed().
    [[nodiscard]] bool admit(std::uint64_t connection, const std::string& address, SteadyTime now);
    void opened(std::uint64_t connection);
    void closed(std::uint64_t connection);

    [[nodiscard]] std::size_t opening() const { return opening_.size(); }

private:
    void trim(SteadyTime now);

    std::map<std::uint64_t, std::string> opening_;
    std::map<std::string, std::deque<SteadyTime>> recent_;
    std::deque<SteadyTime> strangers_;
    std::set<std::string> known_;
};

// Which refused peers get a line in the log: each address once an hour, and at
// most 20 lines an hour, so that a scan cannot fill it. Loop only.
class RefusedPeers {
public:
    [[nodiscard]] bool should_say(Ipv4 peer, SteadyTime now);

private:
    std::deque<std::pair<Ipv4, SteadyTime>> said_;
};

// ---- One connection ------------------------------------------------------------------

// What a connection has to become a session: who it is and what it asked for.
struct Opened {
    Device device;
    std::uint64_t id = 0;  // the command's, which the reply carries
    int version = kProtocolVersion;
    std::string resume;  // the token offered, empty when none
    bool paired = false;
};

class Opening {
public:
    Opening(const Digest& fingerprint, PairingCode& code, DeviceStore& devices, std::string address,
            std::string network);

    // The first frame on the connection.
    [[nodiscard]] std::string hello() const;

    struct Result {
        // Set when the client is in. The reply is the caller's, which knows the
        // session.
        std::optional<Opened> opened;
        // The one error to send before closing; empty to close without a word.
        std::string refusal;
    };
    // The one message a client may send. Whatever this returns, the opening is
    // over.
    [[nodiscard]] Result answer(std::string_view json, SteadyTime now, std::int64_t now_ms);

    [[nodiscard]] const Bytes& nonce() const { return nonce_; }
    // For the fixtures, whose signatures are over nonces written in them.
    void set_nonce(Bytes nonce) { nonce_ = std::move(nonce); }

private:
    Digest fingerprint_;
    PairingCode& code_;
    DeviceStore& devices_;
    std::string address_;
    std::string network_;
    Bytes nonce_;
};

// Everything the reply to auth and pair says.
struct OpenedReply {
    std::string device;
    std::string computer;
    int version = kProtocolVersion;
    std::vector<ListenAddress> hosts;
    bool resumed = false;
    std::string resume;
    std::string gateway;
    std::string engine;
};
[[nodiscard]] std::string opened_reply(std::uint64_t id, const OpenedReply& reply);

}  // namespace revenant::gateway
