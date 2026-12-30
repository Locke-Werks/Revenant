#include "tools/gateway/tls.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include <kj/debug.h>

// After kj, for the reason core/rpc/listen.cpp gives, and only for the names of
// the socket options.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace revenant::gateway {
namespace {

struct Free {
    void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
    void operator()(SSL* p) const { SSL_free(p); }
    void operator()(BIO* p) const { BIO_free(p); }
    void operator()(X509* p) const { X509_free(p); }
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
template <class T>
using Owned = std::unique_ptr<T, Free>;

// One record's worth of ciphertext: the header, the content type and the tag
// come to 22 bytes over the plaintext, and the standard allows 256.
constexpr std::size_t kCipherChunk = kTlsRecordBytes + 5 + 256;

// Answers to the peer's key updates may wait behind a write that is stalled.
// Past this many bytes of them read() waits as well, so a peer that asks for
// answers and never takes them stops being read instead of filling memory. An
// answer is under 30 bytes and an honest peer asks once in a long while.
constexpr std::size_t kMaxWaitingAnswers = 4 * 1024;

// The first error on OpenSSL's queue, in its own words, and an empty queue
// after it. Only the reason: the rest of an entry is file names and numbers.
[[nodiscard]] std::string openssl_reason()
{
    const unsigned long code = ERR_peek_error();
    const char* reason = code == 0 ? nullptr : ERR_reason_error_string(code);
    std::string out = reason != nullptr ? reason : "no reason given";
    ERR_clear_error();
    return out;
}

[[nodiscard]] kj::Exception failure(kj::Exception::Type type, const std::string& text)
{
    return kj::Exception(type, __FILE__, __LINE__, kj::heapString(text.data(), text.size()));
}

[[nodiscard]] kj::Exception disconnected(const std::string& text)
{
    return failure(kj::Exception::Type::DISCONNECTED, text);
}

// Whether a socket call failed because the peer sent a reset, and not because
// this computer gave the connection up (1236, 121 and their kin). kj has the
// number in the text only. An overlapped call reports 64,
// ERROR_NETNAME_DELETED, and one that fails at once 10054, WSAECONNRESET.
[[nodiscard]] bool is_reset(const kj::Exception& e)
{
    const std::string_view text = e.getDescription().cStr();
    for (const std::string_view code : {"#64 ", "#10054 ", "win32 error code: 10054"}) {
        if (text.find(code) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

// Refuses, where OpenSSL's default would ask at a console for the password of
// an encrypted key.
int no_password(char*, int, int, void*)
{
    return -1;
}

}  // namespace

// ---- The context ---------------------------------------------------------------

struct TlsServerContext::Impl {
    Owned<SSL_CTX> ctx;
};

TlsServerContext::TlsServerContext(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TlsServerContext::TlsServerContext(TlsServerContext&&) noexcept = default;
TlsServerContext& TlsServerContext::operator=(TlsServerContext&&) noexcept = default;
TlsServerContext::~TlsServerContext() = default;

Expected<TlsServerContext> TlsServerContext::create(const Identity& identity)
{
    ERR_clear_error();
    auto impl = std::make_unique<Impl>();
    impl->ctx.reset(SSL_CTX_new(TLS_server_method()));
    SSL_CTX* ctx = impl->ctx.get();
    if (ctx == nullptr) {
        return fail("could not set up TLS: " + openssl_reason());
    }

    // Tickets are off twice. SSL_OP_NO_TICKET alone still sends stateful ones
    // in TLS 1.3, and the count alone would leave the server accepting them.
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION |
                                 SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_num_tickets(ctx, 0) != 1 || SSL_CTX_set_max_early_data(ctx, 0) != 1 ||
        SSL_CTX_set_recv_max_early_data(ctx, 0) != 1 ||
        SSL_CTX_set_ciphersuites(ctx,
                                 "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:"
                                 "TLS_CHACHA20_POLY1305_SHA256") != 1) {
        return fail("could not set up TLS 1.3: " + openssl_reason());
    }

    const Owned<BIO> cert_text(BIO_new_mem_buf(identity.certificate_pem.data(),
                                               static_cast<int>(identity.certificate_pem.size())));
    const Owned<X509> cert(
        cert_text ? PEM_read_bio_X509(cert_text.get(), nullptr, no_password, nullptr) : nullptr);
    if (!cert || SSL_CTX_use_certificate(ctx, cert.get()) != 1) {
        return fail("could not load the gateway's certificate: " + openssl_reason());
    }
    const Owned<BIO> key_text(BIO_new_mem_buf(identity.private_key_pem.data(),
                                              static_cast<int>(identity.private_key_pem.size())));
    const Owned<EVP_PKEY> key(
        key_text ? PEM_read_bio_PrivateKey(key_text.get(), nullptr, no_password, nullptr)
                 : nullptr);
    if (!key || SSL_CTX_use_PrivateKey(ctx, key.get()) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
        ERR_clear_error();
        return fail("could not load the gateway's private key, or it is not the certificate's");
    }
    return TlsServerContext(std::move(impl));
}

// ---- The stream ------------------------------------------------------------------

struct TlsStream::Impl {
    Impl(SSL_CTX* ctx, kj::Own<kj::AsyncIoStream> stream)
        : socket(kj::mv(stream)), sending(nullptr), closing(nullptr)
    {
        ERR_clear_error();
        ssl.reset(SSL_new(ctx));
        Owned<BIO> in(BIO_new(BIO_s_mem()));
        Owned<BIO> out(BIO_new(BIO_s_mem()));
        if (!ssl || !in || !out) {
            broken = true;
            return;
        }
        // An empty BIO means "not yet", never "the end": the end is
        // socket_ended's to say.
        BIO_set_mem_eof_return(in.get(), -1);
        BIO_set_mem_eof_return(out.get(), -1);
        from_peer = in.release();
        to_peer = out.release();
        SSL_set_bio(ssl.get(), from_peer, to_peer);
        SSL_set_accept_state(ssl.get());
    }

    // ---- Ciphertext out ------------------------------------------------------
    //
    // SSL_write and SSL_read both put whole records in to_peer, in the order
    // they have to travel, and one pump takes them to the socket. So the answer
    // to a key update, which comes out of a read, waits its turn behind a
    // record being written instead of landing in the middle of it.

    // Resolves when everything now in to_peer has been taken by the socket.
    kj::Promise<void> flush()
    {
        KJ_IF_MAYBE(e, send_failure) {
            return kj::cp(*e);
        }
        if (!pumping) {
            if (BIO_ctrl_pending(to_peer) == 0) {
                return kj::READY_NOW;
            }
            pumping = true;
            // Forked so the stream owns it. A caller that drops its write must
            // not take half a record with it.
            sending = pump()
                          .then([this]() -> kj::Promise<void> {
                                    pumping = false;
                                    return kj::READY_NOW;
                                },
                                [this](kj::Exception&& e) -> kj::Promise<void> {
                                    return told_by_read(e).then(
                                        [this, e = kj::mv(e)]() mutable -> kj::Promise<void> {
                                            pumping = false;
                                            send_failure = kj::cp(e);
                                            return kj::mv(e);
                                        });
                                })
                          .fork();
        }
        return sending.addBranch();
    }

    // Resolves once it is known whether the peer ended the connection, which a
    // send cannot always say. One that meets the reset as it arrives fails with
    // 10053, WSAECONNABORTED, and so does one on a connection this computer gave
    // up. The read that is waiting on the socket says which. Measured 2026-12-30
    // on Windows 11 build 26300 over loopback: of 240 000 sends that met a reset
    // 157 said 10053, and the read said reset in every one.
    kj::Promise<void> told_by_read(const kj::Exception& e)
    {
        reset_by_peer = reset_by_peer || is_reset(e);
        // Any other failure need not be the end of the connection, and then the
        // read would go on.
        if (reset_by_peer || !receiving || e.getType() != kj::Exception::Type::DISCONNECTED) {
            return kj::READY_NOW;
        }
        auto paf = kj::newPromiseAndFulfiller<void>();
        read_over = kj::mv(paf.fulfiller);
        return kj::mv(paf.promise);
    }

    // There is no more to learn from reading.
    void end_of_reading()
    {
        receiving = false;
        if (read_over.get() != nullptr) {
            read_over->fulfill();
            read_over = nullptr;
        }
    }

    kj::Promise<void> pump()
    {
        const std::size_t pending = BIO_ctrl_pending(to_peer);
        if (pending == 0) {
            return kj::READY_NOW;
        }
        auto held = kj::heapArray<kj::byte>(pending);
        std::size_t taken = 0;
        if (BIO_read_ex(to_peer, held.begin(), held.size(), &taken) != 1 || taken != pending) {
            return failure(kj::Exception::Type::FAILED, "TLS lost its own output");
        }
        // evalNow, because kj throws a send that fails at once.
        return kj::evalNow([&] { return socket->write(held.begin(), held.size()); })
            .attach(kj::mv(held))
            .then([this] { return pump(); });
    }

    // ---- Ciphertext in ---------------------------------------------------------

    // One chunk, and only when OpenSSL has used up the last one, so what is held
    // undecrypted never passes one chunk and the part of a record before it.
    kj::Promise<void> receive()
    {
        if (socket_ended) {
            return disconnected("the peer closed the connection without ending TLS");
        }
        receiving = true;
        return kj::evalNow([&] { return socket->tryRead(cipher.data(), 1, cipher.size()); })
            .then([this](std::size_t count) -> kj::Promise<void> {
                if (count == 0) {
                    socket_ended = true;
                    end_of_reading();
                    return kj::READY_NOW;
                }
                // From before the end, which the next one meets.
                receiving = false;
                std::size_t stored = 0;
                if (BIO_write_ex(from_peer, cipher.data(), count, &stored) != 1 ||
                    stored != count) {
                    ERR_clear_error();
                    broken = true;
                    return failure(kj::Exception::Type::FAILED, "TLS could not hold its input");
                }
                return kj::READY_NOW;
            },
            [this](kj::Exception&& e) -> kj::Promise<void> {
                reset_by_peer = reset_by_peer || is_reset(e);
                end_of_reading();
                return kj::mv(e);
            })
            // Dropped before it ended.
            .attach(kj::defer([this] {
                if (receiving) {
                    end_of_reading();
                }
            }));
    }

    // What an OpenSSL call that did not finish means, beyond "more input". Takes
    // the reason off the queue, and lets the alert OpenSSL wrote go out.
    [[nodiscard]] kj::Exception give_up(const char* doing)
    {
        broken = true;
        end_of_reading();
        auto e = failure(kj::Exception::Type::FAILED, std::string(doing) + ": " + openssl_reason());
        static_cast<void>(flush());
        return e;
    }

    kj::Promise<void> accept()
    {
        ERR_clear_error();
        const int done = SSL_accept(ssl.get());
        if (done == 1) {
            return flush();
        }
        if (SSL_get_error(ssl.get(), done) != SSL_ERROR_WANT_READ) {
            return give_up("the TLS handshake failed");
        }
        return flush().then([this] { return receive(); }).then([this] { return accept(); });
    }

    kj::Promise<Bytes> read()
    {
        ERR_clear_error();
        Bytes out(kTlsRecordBytes);
        std::size_t count = 0;
        const int done = SSL_read_ex(ssl.get(), out.data(), out.size(), &count);
        const int why = done == 1 ? SSL_ERROR_NONE : SSL_get_error(ssl.get(), done);

        // The answer to a key update, if that is what was read. Not waited for:
        // the peer may be waiting for this side to read before it takes more.
        // The pump runs on without this promise, and a send that fails is told
        // to the next write.
        const bool answers_pile_up = BIO_ctrl_pending(to_peer) > kMaxWaitingAnswers;
        if (why != SSL_ERROR_SSL && why != SSL_ERROR_SYSCALL && !answers_pile_up) {
            static_cast<void>(flush());
        }

        switch (why) {
            case SSL_ERROR_NONE:
                out.resize(count);
                return kj::mv(out);
            case SSL_ERROR_ZERO_RETURN:
                end_of_reading();
                return Bytes{};
            case SSL_ERROR_WANT_READ: {
                if (answers_pile_up) {
                    // This read is about to wait for the send.
                    end_of_reading();
                }
                auto ready = answers_pile_up ? flush() : kj::Promise<void>(kj::READY_NOW);
                return ready.then([this] { return receive(); }).then([this] { return read(); });
            }
            default:
                return give_up("TLS could not read from the peer");
        }
    }

    // One record at a time, each taken by the socket before the next is made.
    kj::Promise<void> write(ByteView rest)
    {
        if (rest.empty()) {
            return kj::READY_NOW;
        }
        if (broken) {
            return disconnected("the TLS connection is no longer usable");
        }
        ERR_clear_error();
        const std::size_t size = std::min(rest.size(), kTlsRecordBytes);
        std::size_t written = 0;
        if (SSL_write_ex(ssl.get(), rest.data(), size, &written) != 1 || written != size) {
            return give_up("TLS could not write to the peer");
        }
        return flush().then([this, rest, size] { return write(rest.subspan(size)); });
    }

    kj::Own<kj::AsyncIoStream> socket;
    Owned<SSL> ssl;
    // Both belong to ssl.
    BIO* from_peer = nullptr;
    BIO* to_peer = nullptr;
    std::array<std::uint8_t, kCipherChunk> cipher{};

    bool broken = false;
    bool socket_ended = false;
    bool reset_by_peer = false;
    bool shut = false;
    bool pumping = false;
    // The socket has a read waiting on it.
    bool receiving = false;
    // Of a send that failed and waits for that read to say why.
    kj::Own<kj::PromiseFulfiller<void>> read_over;
    kj::Maybe<kj::Exception> send_failure;

    // Last, so they are cancelled before anything they use is gone.
    kj::ForkedPromise<void> sending;
    kj::ForkedPromise<void> closing;
};

TlsStream::TlsStream(const TlsServerContext& context, kj::Own<kj::AsyncIoStream> socket)
    : impl_(std::make_unique<Impl>(context.impl_->ctx.get(), kj::mv(socket)))
{
}

TlsStream::~TlsStream() = default;

// WHY THIS BOUNDS WHAT IS UNACKNOWLEDGED
//
// Windows completes an overlapped send as soon as the bytes are copied into the
// socket's send buffer, and gives that room back only when the peer's TCP has
// acknowledged them. A send that does not fit under SO_SNDBUF stays pending
// until enough has been acknowledged. So completed writes come to about
// SO_SNDBUF at most, and write(), which waits for each record, has at most one
// record more pending: 48 KiB and 16.
//
// Measured 2026-12-25 on Windows 11 build 26300 over loopback, with a peer that
// had stopped reading: completed sends the peer's TCP had not received came to
// about 48 KiB in 4 KiB writes and 34 KiB in 16 KiB writes, with one more
// pending in each case. test_tls.cpp measures it again on every run.
//
// Setting SO_SNDBUF at all is half of it: until a program does, Windows grows
// the buffer to suit the link, to megabytes on a fast one.
//
// TCP_NODELAY because the end of every message would otherwise wait for the
// acknowledgement of what went before it.
Status TlsStream::limit_send_buffer()
{
    try {
        const int bytes = static_cast<int>(kSendBufferBytes);
        impl_->socket->setsockopt(SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
        const BOOL on = TRUE;
        impl_->socket->setsockopt(IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    } catch (const kj::Exception& e) {
        return fail(std::string("could not limit the socket's send buffer: ") +
                    e.getDescription().cStr());
    }
    return {};
}

kj::Promise<void> TlsStream::handshake()
{
    if (impl_->broken) {
        return failure(kj::Exception::Type::FAILED, "TLS could not be started");
    }
    return impl_->accept();
}

kj::Promise<Bytes> TlsStream::read()
{
    if (impl_->broken) {
        return disconnected("the TLS connection is no longer usable");
    }
    return impl_->read();
}

bool TlsStream::cut_by_peer() const
{
    return (impl_->socket_ended || impl_->reset_by_peer) &&
           (SSL_get_shutdown(impl_->ssl.get()) & SSL_RECEIVED_SHUTDOWN) == 0;
}

kj::Promise<void> TlsStream::write(Bytes data)
{
    auto held = kj::heap<Bytes>(std::move(data));
    auto written = impl_->write(ByteView(*held));
    return written.attach(kj::mv(held));
}

kj::Promise<void> TlsStream::write(ByteView data)
{
    return impl_->write(data);
}

kj::Promise<void> TlsStream::shutdown()
{
    Impl& s = *impl_;
    if (!s.shut) {
        s.shut = true;
        if (!s.broken && SSL_is_init_finished(s.ssl.get()) == 1) {
            // 0 says the peer has not answered with its own, which nobody waits
            // for.
            ERR_clear_error();
            static_cast<void>(SSL_shutdown(s.ssl.get()));
            ERR_clear_error();
        }
        auto sent = s.to_peer == nullptr ? kj::Promise<void>(kj::READY_NOW) : s.flush();
        s.closing = sent.then([&s] { s.socket->shutdownWrite(); })
                        .catch_([](kj::Exception&&) {})
                        .fork();
    }
    return s.closing.addBranch();
}

kj::AsyncIoStream& TlsStream::socket()
{
    return *impl_->socket;
}

}  // namespace revenant::gateway
