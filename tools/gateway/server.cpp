#include "tools/gateway/server.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <utility>

#include <kj/debug.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "core/rpc/listen.h"
#include "tools/gateway/events.h"

namespace revenant::gateway {

namespace {

// How long a goodbye may take to go out and be read. Less for a client that was
// not let in, which holds one of the few places for opening connections, and
// for one that stopped reading.
constexpr int kMostAcceptFailures = 100;
constexpr kj::Duration kGoodbye = 5 * kj::SECONDS;
constexpr kj::Duration kShortGoodbye = 1 * kj::SECONDS;

[[nodiscard]] std::int64_t unix_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] std::optional<Ipv4> peer_of(kj::AsyncIoStream& socket)
{
    sockaddr_storage storage{};
    kj::uint length = sizeof storage;
    std::optional<Ipv4> out;
    const auto failed = kj::runCatchingExceptions(
        [&] { socket.getpeername(reinterpret_cast<sockaddr*>(&storage), &length); });
    if (failed == nullptr && storage.ss_family == AF_INET) {
        out = ntohl(reinterpret_cast<const sockaddr_in*>(&storage)->sin_addr.s_addr);
    }
    return out;
}

}  // namespace

// ---- One connection --------------------------------------------------------------

class Server::Connection final : public Line {
public:
    Connection(Server& server, std::uint64_t id, const ListenAddress& local, Ipv4 peer,
               kj::Own<kj::AsyncIoStream> socket)
        : server_(server),
          id_(id),
          local_(local),
          peer_(peer),
          stream_(server.tls_, kj::mv(socket)),
          reader_(kMaxOpeningFrame),
          opening_(server.fingerprint_, server.code_, server.devices_, ipv4_text(peer),
                   std::string(network_name(local.network)))
    {
    }

    ~Connection() noexcept override
    {
        if (line_ != 0) {
            server_.hub_.detach(line_);
        }
    }

    void start()
    {
        end_after(kOpeningDeadline.count() * kj::SECONDS);
        reading_ = stream_.handshake()
                       .then([this] {
                           // Without it the socket holds more than is good for
                           // sound, and still works.
                           static_cast<void>(stream_.limit_send_buffer());
                           queue.json(opening_.hello());
                           writing_ = write().eagerlyEvaluate([this](kj::Exception&&) { end(); });
                           return read();
                       })
                       .eagerlyEvaluate([this](kj::Exception&&) { end(); });
    }

    // For the server, outside this connection's own promises.
    void end_unless_allowed(std::span<const PrivateNetwork> further)
    {
        if (!peer_allowed(local_, peer_, further)) {
            end();
        }
    }

    void wake() override
    {
        if (queue.overflowed() && !flooded_) {
            flooded_ = true;
            // Not from here: the hub may be in the middle of sending.
            server_.loop_.post([server = &server_, id = id_] {
                const auto it = server->connections_.find(id);
                if (it != server->connections_.end()) {
                    it->second->flood();
                }
            });
        }
        if (waiting_.get() != nullptr) {
            waiting_->fulfill();
            waiting_ = nullptr;
        }
    }

    void finish(std::string_view reason) override
    {
        line_ = 0;
        bye_ = bye_event(reason);
        leave(kGoodbye);
    }

private:
    // ---- In

    [[nodiscard]] kj::Promise<void> read()
    {
        return stream_.read().then([this](Bytes data) -> kj::Promise<void> {
            if (data.empty()) {
                end();
                return kj::READY_NOW;
            }
            // Once the goodbye is on its way, only the end of the stream is of
            // interest.
            if (!leaving_ && !take(data)) {
                end();
                return kj::READY_NOW;
            }
            return read();
        });
    }

    [[nodiscard]] bool take(const Bytes& data)
    {
        reader_.feed(data);
        if (line_ != 0) {
            server_.hub_.heard(line_);
        }
        while (!leaving_) {
            auto frame = reader_.next();
            if (!frame) {
                return false;
            }
            if (!*frame) {
                return true;
            }
            // A client sends nothing but JSON. A type from a later version is
            // skipped, once it is known who sent it.
            if ((*frame)->type != static_cast<std::uint8_t>(FrameType::Json)) {
                if (line_ == 0 || (*frame)->type <= static_cast<std::uint8_t>(FrameType::Image)) {
                    return false;
                }
                continue;
            }
            const Bytes& body = (*frame)->body;
            const std::string_view text(reinterpret_cast<const char*>(body.data()), body.size());
            if (line_ == 0) {
                open(text);
            } else if (!server_.hub_.message(line_, text)) {
                return false;
            }
        }
        return true;
    }

    void open(std::string_view text)
    {
        auto result = opening_.answer(text, std::chrono::steady_clock::now(), unix_ms());
        if (!result.opened) {
            if (!result.refusal.empty()) {
                queue.json(result.refusal);
            }
            leave(kShortGoodbye);
            return;
        }
        deadline_ = nullptr;
        server_.limits_.opened(id_);
        reader_.set_limit(kMaxClientFrame);
        OpenedReply reply;
        reply.computer = server_.config_.computer;
        reply.hosts = server_.listening();
        reply.gateway = server_.config_.version;
        reply.engine = server_.config_.version;
        line_ = server_.hub_.attach(*result.opened, std::move(reply), *this);
        if (result.opened->paired && server_.paired_) {
            server_.paired_(result.opened->device);
        }
    }

    // ---- Out

    // One frame at a time, so that what goes next is decided when there is room
    // for it and not before.
    [[nodiscard]] kj::Promise<void> write()
    {
        if (!leaving_ || !flooded_) {
            if (auto frame = queue.next()) {
                return stream_.write(std::move(*frame)).then([this] { return write(); });
            }
        }
        if (leaving_) {
            if (!bye_.empty()) {
                return stream_.write(encode_json_frame(std::exchange(bye_, {}))).then([this] {
                    return write();
                });
            }
            // The client closes its side when it has read this, and closing
            // ours first could take what it has not read yet away from it.
            return stream_.shutdown();
        }
        auto paf = kj::newPromiseAndFulfiller<void>();
        waiting_ = kj::mv(paf.fulfiller);
        return paf.promise.then([this] { return write(); });
    }

    void flood()
    {
        if (line_ != 0) {
            server_.hub_.detach(std::exchange(line_, 0));
            bye_ = bye_event("flood");
            leave(kShortGoodbye);
        }
    }

    // ---- The end

    void leave(kj::Duration within)
    {
        leaving_ = true;
        queue.forget_pictures();
        queue.forget_sound();
        end_after(within);
        wake();
    }

    void end_after(kj::Duration time)
    {
        deadline_ = server_.io_.provider->getTimer()
                        .afterDelay(time)
                        .then([this] { end(); })
                        .eagerlyEvaluate(nullptr);
    }

    // Called from this connection's own promises, which cannot be destroyed
    // while they run, so the loop does it next.
    void end()
    {
        if (std::exchange(ended_, true)) {
            return;
        }
        leaving_ = true;
        if (line_ != 0) {
            server_.hub_.detach(std::exchange(line_, 0), stream_.cut_by_peer());
        }
        server_.loop_.post([server = &server_, id = id_] { server->drop(id); });
    }

    Server& server_;
    std::uint64_t id_;
    ListenAddress local_;
    Ipv4 peer_;
    TlsStream stream_;
    FrameReader reader_;
    Opening opening_;
    LineId line_ = 0;
    std::string bye_;
    bool leaving_ = false;
    bool flooded_ = false;
    bool ended_ = false;
    kj::Own<kj::PromiseFulfiller<void>> waiting_;
    // After the stream, so they are gone before it.
    kj::Promise<void> deadline_ = nullptr;
    kj::Promise<void> writing_ = nullptr;
    kj::Promise<void> reading_ = nullptr;
};

// ---- The listeners -----------------------------------------------------------------

struct Server::Listener {
    ListenAddress address;
    kj::Own<kj::ConnectionReceiver> receiver;
    kj::Promise<void> accepting = nullptr;
    int failures = 0;  // in a row
};

Server::Server(kj::AsyncIoContext& io, ServerConfig config, const TlsServerContext& tls,
               const Digest& fingerprint, PairingCode& code, DeviceStore& devices, Hub& hub,
               Loop& loop)
    : io_(io),
      config_(std::move(config)),
      tls_(tls),
      fingerprint_(fingerprint),
      code_(code),
      devices_(devices),
      hub_(hub),
      loop_(loop)
{
}

Server::~Server()
{
    listeners_.clear();
    connections_.clear();
}

void Server::listen(std::vector<ListenAddress> addresses)
{
    wanted_ = std::move(addresses);
    std::erase_if(listeners_, [this](const auto& entry) {
        const bool gone = std::ranges::find(wanted_, entry.second->address) == wanted_.end();
        if (gone) {
            std::printf("no longer listening on %s\n", ipv4_text(entry.first).c_str());
        }
        return gone;
    });
    for (const ListenAddress& address : wanted_) {
        if (listeners_.contains(address.address)) {
            continue;
        }
        const std::string text = ipv4_text(address.address);
        auto made = rpc::listen_exclusive(*io_.lowLevelProvider, text, config_.port);
        if (!made) {
            std::string& said = failed_[address.address];
            if (said != made.error().message) {
                said = made.error().message;
                std::fprintf(stderr, "revenant-gateway: cannot listen on %s: %s\n", text.c_str(),
                             said.c_str());
            }
            continue;
        }
        failed_.erase(address.address);
        auto listener = std::make_unique<Listener>(address, kj::mv(*made));
        config_.port = static_cast<std::uint16_t>(listener->receiver->getPort());
        std::printf("listening on %s port %u (%s)\n", text.c_str(),
                    static_cast<unsigned>(config_.port),
                    std::string(network_name(address.network)).c_str());
        accept(*listener);
        listeners_.emplace(address.address, std::move(listener));
    }
    std::fflush(stdout);
}

void Server::allow(std::vector<PrivateNetwork> networks)
{
    if (networks == further_) {
        return;
    }
    further_ = std::move(networks);
    std::string text;
    for (const PrivateNetwork& network : further_) {
        text += (text.empty() ? "" : ", ") + network_text(network);
    }
    std::printf("further networks that may connect: %s\n", text.empty() ? "none" : text.c_str());
    std::fflush(stdout);
    for (const auto& [id, connection] : connections_) {
        connection->end_unless_allowed(further_);
    }
}

std::vector<ListenAddress> Server::listening() const
{
    std::vector<ListenAddress> out;
    std::ranges::copy_if(wanted_, std::back_inserter(out), [this](const ListenAddress& address) {
        return listeners_.contains(address.address);
    });
    return out;
}

void Server::accept(Listener& listener)
{
    listener.accepting =
        listener.receiver->accept()
            .then([this, &listener](kj::Own<kj::AsyncIoStream> socket) {
                listener.failures = 0;
                admit(listener.address, kj::mv(socket));
                loop_.post([this, address = listener.address.address] {
                    if (const auto it = listeners_.find(address); it != listeners_.end()) {
                        accept(*it->second);
                    }
                });
            })
            .eagerlyEvaluate([this, address = listener.address.address](kj::Exception&& why) {
                // Either the caller hung up before it was let in, which is no
                // reason to stop listening for the others, or the address went
                // away and every try from here on fails. retry() makes a new
                // one if it is still wanted.
                loop_.post([this, address, text = std::string(why.getDescription().cStr())] {
                    const auto it = listeners_.find(address);
                    if (it == listeners_.end()) {
                        return;
                    }
                    if (++it->second->failures < kMostAcceptFailures) {
                        accept(*it->second);
                        return;
                    }
                    std::fprintf(stderr, "revenant-gateway: stopped listening on %s: %s\n",
                                 ipv4_text(address).c_str(), text.c_str());
                    listeners_.erase(it);
                });
            });
}

void Server::admit(const ListenAddress& local, kj::Own<kj::AsyncIoStream> socket)
{
    const auto peer = peer_of(*socket);
    if (!peer) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!peer_allowed(local, *peer, further_)) {
        if (refused_.should_say(*peer, now)) {
            std::printf("refused %s on %s: it is not in a network that may connect\n",
                        ipv4_text(*peer).c_str(), ipv4_text(local.address).c_str());
            std::fflush(stdout);
        }
        return;
    }
    const std::uint64_t id = next_++;
    if (!limits_.admit(id, ipv4_text(*peer), now)) {
        return;
    }
    auto& connection = connections_[id];
    connection = std::make_unique<Connection>(*this, id, local, *peer, kj::mv(socket));
    connection->start();
}

void Server::drop(std::uint64_t id)
{
    limits_.closed(id);
    connections_.erase(id);
}

kj::Promise<void> Server::drained()
{
    if (connections_.empty()) {
        return kj::READY_NOW;
    }
    return io_.provider->getTimer().afterDelay(20 * kj::MILLISECONDS).then([this] {
        return drained();
    });
}

}  // namespace revenant::gateway
