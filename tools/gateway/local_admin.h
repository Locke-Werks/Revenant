// The local named pipe the desktop's Phones and tablets page talks to.
// admin_wire.h has what travels on it.
//
// WHO MAY CONNECT. The pipe's DACL grants the account the gateway runs as and
// SYSTEM, and refuses the network. FILE_FLAG_FIRST_PIPE_INSTANCE makes starting
// fail when another program already owns the name, so nobody can sit in front
// of the gateway and hand out pairing codes. On top of the DACL each client's
// token is checked to be the same user, because an elevated process may open
// what a DACL would not have given it.
//
// A CLIENT SPEAKS FIRST. Windows tells who a client is only once something has
// been read from it, so connected() is called, and anything at all is sent, only
// after its first byte. A client with nothing to ask yet sends a bare '\n':
// empty lines are otherwise ignored.
//
// THREADS. The pipe has a thread of its own and calls AdminHandler on it, one
// call at a time. send() and broadcast() may be called from any thread and
// never wait for a client: one that does not read is dropped once kMaxAdminLine
// times 16 is queued for it.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "core/error.h"

namespace revenant::gateway {

using AdminClientId = std::uint64_t;

class AdminHandler {
public:
    virtual ~AdminHandler() = default;
    // The client has sent something and is known to be this user.
    virtual void connected(AdminClientId client) = 0;
    // One line, without its '\n'. The handler answers with LocalAdmin::send.
    virtual void line(AdminClientId client, std::string_view text) = 0;
    virtual void disconnected(AdminClientId client) = 0;
};

class LocalAdmin {
public:
    // handler must outlive this object. No call arrives after the destructor
    // returns. Every connected() is followed by one disconnected(); the
    // destructor makes that call for clients still there, and waits for it, so
    // it must not be run holding a lock the handler takes.
    [[nodiscard]] static Expected<std::unique_ptr<LocalAdmin>> start(std::wstring pipe_name,
                                                                     AdminHandler& handler);
    ~LocalAdmin();
    LocalAdmin(const LocalAdmin&) = delete;
    LocalAdmin& operator=(const LocalAdmin&) = delete;

    // The '\n' is added here. A client that is gone is ignored. What is
    // broadcast while a client's connected() runs reaches that client after
    // what connected() itself sent it.
    void send(AdminClientId client, std::string line);
    void broadcast(std::string line);

private:
    struct Impl;
    explicit LocalAdmin(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace revenant::gateway
