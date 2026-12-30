// TLS 1.3 for the gateway's connections: OpenSSL through memory BIOs, with every
// byte of ciphertext moved by the kj event loop.
//
// Not kj-tls, because the protocol wants resumption and early data off and
// kj-tls has no switch for either, and because it gives no say in how much
// waits in the socket.
//
// Everything here belongs to one event loop thread. No error text says anything
// about the gateway's key.

#pragma once

#include <cstddef>
#include <memory>

#include <kj/async-io.h>

#include "core/error.h"
#include "tools/gateway/crypto.h"

namespace revenant::gateway {

// The most plaintext one TLS record carries, and so the most write() hands to
// the socket at a time.
inline constexpr std::size_t kTlsRecordBytes = 16 * 1024;

// SO_SNDBUF after limit_send_buffer(). With the one record write() may have
// waiting, 64 KiB.
inline constexpr std::size_t kSendBufferBytes = 48 * 1024;

// The gateway's side of every handshake: TLS 1.3 only, no session tickets, no
// session cache, no early data, no client certificate.
class TlsServerContext {
public:
    [[nodiscard]] static Expected<TlsServerContext> create(const Identity& identity);

    TlsServerContext(TlsServerContext&&) noexcept;
    TlsServerContext& operator=(TlsServerContext&&) noexcept;
    ~TlsServerContext();

private:
    friend class TlsStream;
    struct Impl;
    explicit TlsServerContext(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// One connection. handshake() comes first and alone. After it, one read() and
// one write() may be outstanding at the same time, never two of either.
//
// Failures arrive as a rejected promise, never as a throw from the call: type
// DISCONNECTED when the peer went away, FAILED when it broke TLS. After either
// the stream is of no more use.
//
// Every promise from here must be gone before the stream is. Dropping a read or
// a handshake that has not finished ends the stream's use, because bytes the
// socket had already given up may go with it. Dropping a write does not stop
// the record already on its way, so the stream stays whole, but nobody can say
// how much of the rest was sent.
class TlsStream {
public:
    // Needs the context only for the length of this call.
    TlsStream(const TlsServerContext& context, kj::Own<kj::AsyncIoStream> socket);
    ~TlsStream();
    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    // Holds SO_SNDBUF at kSendBufferBytes and turns TCP_NODELAY on, so that a
    // caller waiting for each write() has at most about 64 KiB in the socket.
    // tls.cpp says why that holds. An error on a stream that is not a socket.
    [[nodiscard]] Status limit_send_buffer();

    // No deadline of its own: a peer that says nothing is the caller's to time
    // out.
    [[nodiscard]] kj::Promise<void> handshake();

    // At least one decrypted byte and at most kTlsRecordBytes, or nothing once
    // the peer has said close_notify. A connection that ends without one is an
    // error, since what came before may have been cut short.
    [[nodiscard]] kj::Promise<Bytes> read();

    // Whether the peer's own system ended the connection, by a FIN or a reset,
    // without close_notify. That is what is left of a program that was ended,
    // and a network that went away never looks like it: then nothing arrives,
    // and what fails is this side giving up. Known once read() or write() has
    // failed.
    [[nodiscard]] bool cut_by_peer() const;

    // Resolves when the socket has taken all of it. When the connection ends, a
    // write() beside a read() fails after it, so cut_by_peer() is known either
    // way. Whoever has both going therefore reads until read() has ended.
    [[nodiscard]] kj::Promise<void> write(Bytes data);
    // `data` has to stay where it is until the promise is gone.
    [[nodiscard]] kj::Promise<void> write(ByteView data);

    // close_notify, then the end of the TCP stream, behind whatever is already
    // on its way. Goes on without the promise being waited for, as long as the
    // stream lives, and never fails: a peer that is gone needs no goodbye. No
    // write() may follow it.
    kj::Promise<void> shutdown();

    // For the addresses at both ends. Reading or writing it breaks the stream.
    [[nodiscard]] kj::AsyncIoStream& socket();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace revenant::gateway
