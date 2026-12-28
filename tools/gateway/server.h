// The connections: a listener for each address, TLS, the opening, and between
// them and the hub the frames in both directions.
//
// BEFORE TLS a connection is dropped without a word to the peer unless it is
// inside the subnet of the address it came to, or a further network that was
// listed, and within the limits in opening.h. The log names a peer that is in
// neither.
// BEFORE IT HAS AUTHENTICATED it may hold up to 4 KiB, and has 10 seconds.
//
// Belongs to the gateway's loop.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <kj/async-io.h>

#include "tools/gateway/hub.h"
#include "tools/gateway/networks.h"
#include "tools/gateway/opening.h"
#include "tools/gateway/tls.h"
#include "tools/gateway/worker.h"

namespace revenant::gateway {

struct ServerConfig {
    std::uint16_t port = 0;  // 0 takes any, the same for every address
    std::string computer;
    std::string version;
};

class Server {
public:
    // Everything given must outlive this.
    Server(kj::AsyncIoContext& io, ServerConfig config, const TlsServerContext& tls,
           const Digest& fingerprint, PairingCode& code, DeviceStore& devices, Hub& hub,
           Loop& loop);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // A device that has just paired.
    void on_paired(std::function<void(const Device&)> callback) { paired_ = std::move(callback); }

    // Listens on these and no others. Connections on an address that went away
    // are left to end by themselves. One that cannot be bound is tried again by
    // retry().
    void listen(std::vector<ListenAddress> addresses);
    void retry() { listen(wanted_); }

    // The further networks a peer may be in. A connection that only a network no
    // longer listed let in is ended.
    void allow(std::vector<PrivateNetwork> networks);
    [[nodiscard]] const std::vector<PrivateNetwork>& allowed() const { return further_; }

    // Where it listens now, in the order given to listen().
    [[nodiscard]] std::vector<ListenAddress> listening() const;
    [[nodiscard]] std::uint16_t port() const { return config_.port; }

    // Resolves when no connection is left.
    [[nodiscard]] kj::Promise<void> drained();

private:
    class Connection;
    struct Listener;

    void accept(Listener& listener);
    void admit(const ListenAddress& local, kj::Own<kj::AsyncIoStream> socket);
    void drop(std::uint64_t id);

    kj::AsyncIoContext& io_;
    ServerConfig config_;
    const TlsServerContext& tls_;
    Digest fingerprint_;
    PairingCode& code_;
    DeviceStore& devices_;
    Hub& hub_;
    Loop& loop_;
    std::function<void(const Device&)> paired_;

    OpeningLimits limits_;
    RefusedPeers refused_;
    std::vector<PrivateNetwork> further_;
    std::vector<ListenAddress> wanted_;
    std::map<Ipv4, std::unique_ptr<Listener>> listeners_;
    std::map<Ipv4, std::string> failed_;  // said once, not at every retry
    std::uint64_t next_ = 1;
    std::map<std::uint64_t, std::unique_ptr<Connection>> connections_;
};

}  // namespace revenant::gateway
