// tls.cpp against a client that shares nothing with it but OpenSSL, over real
// sockets on 127.0.0.1. The server side runs on an event loop of its own
// thread, as the gateway's does.

#include <kj/async-io.h>
#include <kj/thread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <opus.h>

#include "tests/gateway/client/test_client.h"
#include "tools/gateway/tls.h"
#include "tools/gateway/base/protocol.h"

namespace {

using namespace std::chrono_literals;
using namespace revenant::gateway;
namespace client = revenant::gateway::test;
using client::TestClient;

// What a server does with its one connection, after the handshake.
using Handler = std::function<kj::Promise<void>(TlsStream&)>;

// Accepts one connection, shakes hands, runs the handler, says goodbye.
class Server {
public:
    explicit Server(Handler handler)
    {
        auto made = make_identity();
        REQUIRE(made);
        identity = std::move(*made);
        std::promise<std::uint16_t> ready;
        auto bound = ready.get_future();
        thread_ = std::thread([this, handler = std::move(handler), &ready] { run(handler, ready); });
        port = bound.get();
        REQUIRE(port != 0);
    }

    ~Server()
    {
        stop();
        thread_.join();
    }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    void stop()
    {
        if (!stopped_.exchange(true)) {
            stopper_->fulfill();
        }
    }

    // How the connection ended: "" for well, else the exception's text.
    [[nodiscard]] std::string outcome(std::chrono::seconds timeout = 20s)
    {
        if (result_.wait_for(timeout) != std::future_status::ready) {
            return "(still running)";
        }
        return result_.get();
    }

    [[nodiscard]] std::unique_ptr<TestClient> connect(client::ConnectOptions options = {})
    {
        options.raw = true;
        auto made = TestClient::connect("127.0.0.1", port, 10s, options);
        INFO((made ? std::string() : made.error().message));
        REQUIRE(made);
        return std::move(*made);
    }

    Identity identity;
    std::uint16_t port = 0;
    // The stream's, once there is an outcome().
    std::atomic<bool> cut_by_peer{false};

private:
    void run(const Handler& handler, std::promise<std::uint16_t>& ready)
    {
        auto io = kj::setupAsyncIo();
        auto stopping = kj::newPromiseAndCrossThreadFulfiller<void>();
        stopper_ = kj::mv(stopping.fulfiller);
        auto context = TlsServerContext::create(identity);
        if (!context) {
            ready.set_value(0);
            return;
        }
        auto listener = io.provider->getNetwork()
                            .parseAddress("127.0.0.1", 0)
                            .wait(io.waitScope)
                            ->listen();
        ready.set_value(static_cast<std::uint16_t>(listener->getPort()));

        std::unique_ptr<TlsStream> stream;
        auto serving =
            listener->accept()
                .then([&](kj::Own<kj::AsyncIoStream> socket) {
                    stream = std::make_unique<TlsStream>(*context, kj::mv(socket));
                    return stream->handshake();
                })
                .then([&] { return handler(*stream); })
                .then([&] { return stream->shutdown(); })
                .then([&] {
                          cut_by_peer = stream->cut_by_peer();
                          finished_.set_value({});
                      },
                      [&](kj::Exception&& e) {
                          cut_by_peer = stream != nullptr && stream->cut_by_peer();
                          finished_.set_value(std::string("error: ") + e.getDescription().cStr());
                      })
                .eagerlyEvaluate(nullptr);
        stopping.promise.wait(io.waitScope);
        // The connection's promises before the stream they use.
        serving = nullptr;
        stream = nullptr;
    }

    std::promise<std::string> finished_;
    std::future<std::string> result_ = finished_.get_future();
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> stopper_;
    std::atomic<bool> stopped_{false};
    std::thread thread_;
};

[[nodiscard]] kj::Promise<void> echo(TlsStream& stream)
{
    return stream.read().then([&stream](Bytes data) -> kj::Promise<void> {
        if (data.empty()) {
            return kj::READY_NOW;
        }
        return stream.write(std::move(data)).then([&stream] { return echo(stream); });
    });
}

[[nodiscard]] kj::Promise<void> read_into(TlsStream& stream, Bytes& into, std::size_t until)
{
    if (into.size() >= until) {
        return kj::READY_NOW;
    }
    return stream.read().then([&stream, &into, until](Bytes data) -> kj::Promise<void> {
        if (data.empty()) {
            return kj::READY_NOW;
        }
        into.insert(into.end(), data.begin(), data.end());
        return read_into(stream, into, until);
    });
}

// Bytes whose place in the stream shows, so a lost or swapped record does too.
[[nodiscard]] Bytes pattern(std::size_t size, std::uint32_t seed)
{
    Bytes out(size);
    std::uint32_t state = seed;
    for (auto& b : out) {
        state = state * 1664525U + 1013904223U;
        b = static_cast<std::uint8_t>(state >> 24U);
    }
    return out;
}

constexpr std::size_t kFiveMiB = 5 * 1024 * 1024;

}  // namespace

TEST_CASE("a client and the gateway talk over TLS 1.3", "[gateway][tls]")
{
    Server server(echo);
    auto phone = server.connect();
    CHECK(phone->tls_version() == "TLSv1.3");
    CHECK(phone->fingerprint() == server.identity.fingerprint);

    REQUIRE(phone->send_raw("hello"));
    REQUIRE(phone->wait_raw(5));
    CHECK(phone->raw() == Bytes{'h', 'e', 'l', 'l', 'o'});

    // Several records long, so it comes back in pieces.
    const Bytes more = pattern(100'000, 1);
    REQUIRE(phone->send_raw(more));
    REQUIRE(phone->wait_raw(5 + more.size()));
    const Bytes all = phone->raw();
    CHECK(std::equal(more.begin(), more.end(), all.begin() + 5, all.end()));

    // Whatever a server has to say about resuming comes after its handshake, so
    // by now it would have been here.
    CHECK(phone->tickets() == 0);

    phone->close();
    CHECK(server.outcome().empty());
}

TEST_CASE("the gateway ends a connection with close_notify", "[gateway][tls]")
{
    Server server([](TlsStream& stream) { return stream.write(Bytes{'b', 'y', 'e'}); });
    auto phone = server.connect();
    REQUIRE(phone->wait_closed());
    CHECK(phone->end() == "close_notify");
    CHECK(phone->raw() == Bytes{'b', 'y', 'e'});
    CHECK(server.outcome().empty());
}

TEST_CASE("5 MiB go each way at once", "[gateway][tls]")
{
    const Bytes down = pattern(kFiveMiB, 2);
    const Bytes up = pattern(kFiveMiB, 3);
    Bytes got;
    Server server([&](TlsStream& stream) {
        KJ_ASSERT(stream.limit_send_buffer().has_value());
        kj::Vector<kj::Promise<void>> both;
        both.add(stream.write(ByteView(down)));
        both.add(read_into(stream, got, up.size()));
        return kj::joinPromises(both.releaseAsArray());
    });
    auto phone = server.connect();
    // The client asks for new keys on the way, and the gateway has to answer
    // each from its read while its write is under way.
    constexpr std::size_t kPiece = 256 * 1024;
    for (std::size_t at = 0; at < up.size(); at += kPiece) {
        REQUIRE(phone->send_raw(ByteView(up).subspan(at, std::min(kPiece, up.size() - at))));
        REQUIRE(phone->request_key_update());
    }
    REQUIRE(phone->wait_raw(down.size(), 60s));
    CHECK(server.outcome(60s).empty());
    server.stop();
    CHECK(phone->raw() == down);
    CHECK(got == up);
}

TEST_CASE("a client that only speaks TLS 1.2 is refused", "[gateway][tls]")
{
    Server server(echo);
    client::ConnectOptions options;
    options.tls12_only = true;
    const auto made = TestClient::connect("127.0.0.1", server.port, 10s, options);
    REQUIRE_FALSE(made);
    // The gateway's alert, not merely a closed socket.
    CHECK(made.error().message.find("protocol version") != std::string::npos);
    const std::string outcome = server.outcome();
    CHECK(outcome.find("the TLS handshake failed: unsupported protocol") != std::string::npos);
}

TEST_CASE("a client refuses a certificate it has not pinned", "[gateway][tls]")
{
    Server server(echo);
    client::ConnectOptions options;
    options.pin = Digest{};
    const auto made = TestClient::connect("127.0.0.1", server.port, 10s, options);
    REQUIRE_FALSE(made);
    CHECK(made.error().category == revenant::ErrorCategory::Unauthenticated);
    CHECK_FALSE(server.outcome().empty());
}

TEST_CASE("bytes that are not TLS are an error and nothing worse", "[gateway][tls]")
{
    SECTION("text")
    {
        Server server(echo);
        std::thread sender([&] {
            const std::string text = "GET / HTTP/1.1\r\nHost: radio\r\n\r\n";
            const ByteView bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
            static_cast<void>(client::send_without_tls("127.0.0.1", server.port, bytes, 1s));
        });
        const std::string outcome = server.outcome();
        sender.join();
        CHECK(outcome.find("the TLS handshake failed") != std::string::npos);
    }
    SECTION("noise")
    {
        Server server(echo);
        std::thread sender([&] {
            static_cast<void>(
                client::send_without_tls("127.0.0.1", server.port, pattern(100'000, 4), 1s));
        });
        const std::string outcome = server.outcome();
        sender.join();
        CHECK(outcome.find("the TLS handshake failed") != std::string::npos);
    }
    SECTION("nothing, then gone")
    {
        Server server(echo);
        static_cast<void>(client::send_without_tls("127.0.0.1", server.port, {}, 50ms));
        CHECK(server.outcome().find("error: ") == 0);
    }
}

TEST_CASE("a peer that disappears ends a write under way", "[gateway][tls]")
{
    const Bytes endless = pattern(kFiveMiB, 5);
    Server server([&](TlsStream& stream) {
        KJ_ASSERT(stream.limit_send_buffer().has_value());
        return stream.write(ByteView(endless));
    });
    client::ConnectOptions options;
    options.receive_buffer = 8 * 1024;
    auto phone = server.connect(options);
    REQUIRE(phone->wait_raw(64 * 1024));
    phone->drop();
    const std::string outcome = server.outcome();
    CHECK(outcome.find("error: ") == 0);
    CHECK(outcome.find("still running") == std::string::npos);
}

TEST_CASE("a write that is dropped leaves the stream whole", "[gateway][tls]")
{
    Server server([](TlsStream& stream) {
        {
            const auto dropped = stream.write(Bytes(100'000, 'a'));
        }
        return stream.write(Bytes{'e', 'n', 'd'});
    });
    auto phone = server.connect();
    REQUIRE(phone->wait_closed());
    CHECK(phone->end() == "close_notify");
    // The one record that had been made, and nothing after it.
    Bytes expected(kTlsRecordBytes, 'a');
    expected.insert(expected.end(), {'e', 'n', 'd'});
    CHECK(phone->raw() == expected);
}

TEST_CASE("an end without close_notify is not a clean one", "[gateway][tls]")
{
    Server server(echo);
    auto phone = server.connect();
    phone->drop();
    CHECK(server.outcome().find("error: ") == 0);
    CHECK(server.cut_by_peer);
}

// What tells an app that was ended from one that hangs up.
TEST_CASE("only an end without close_notify is a cut", "[gateway][tls]")
{
    SECTION("a goodbye")
    {
        Server server(echo);
        server.connect()->close();
        static_cast<void>(server.outcome());
        CHECK_FALSE(server.cut_by_peer);
    }
    SECTION("a reset while the gateway writes")
    {
        const Bytes endless = pattern(kFiveMiB, 7);
        Server server([&](TlsStream& stream) {
            KJ_ASSERT(stream.limit_send_buffer().has_value());
            return stream.write(ByteView(endless));
        });
        client::ConnectOptions options;
        options.receive_buffer = 8 * 1024;
        auto phone = server.connect(options);
        REQUIRE(phone->wait_raw(64 * 1024));
        phone->drop();
        CHECK(server.outcome().find("error: ") == 0);
        CHECK(server.cut_by_peer);
    }
}

namespace {

// A socket that works until break_with(), and after that does what Windows does
// now and then: the write fails first and with its own reason, and the read
// that was waiting ends later.
class BreakingSocket final : public kj::AsyncIoStream {
public:
    explicit BreakingSocket(kj::Own<kj::AsyncIoStream> inner) : inner_(kj::mv(inner)) {}

    void break_with(const char* send)
    {
        send_ = send;
        inner_read_ = false;
    }
    void end_read(const char* why)
    {
        reading_->reject(kj::Exception(kj::Exception::Type::DISCONNECTED, __FILE__, __LINE__,
                                       kj::heapString(why)));
    }

    kj::Promise<std::size_t> tryRead(void* buffer, std::size_t min, std::size_t max) override
    {
        if (inner_read_) {
            return inner_->tryRead(buffer, min, max);
        }
        auto paf = kj::newPromiseAndFulfiller<std::size_t>();
        reading_ = kj::mv(paf.fulfiller);
        return kj::mv(paf.promise);
    }
    kj::Promise<std::size_t> read(void* buffer, std::size_t min, std::size_t max) override
    {
        return tryRead(buffer, min, max);
    }
    kj::Promise<void> write(const void* buffer, std::size_t size) override
    {
        if (send_ != nullptr) {
            return kj::Exception(kj::Exception::Type::DISCONNECTED, __FILE__, __LINE__,
                                 kj::heapString(send_));
        }
        return inner_->write(buffer, size);
    }
    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override
    {
        return inner_->write(pieces);
    }
    kj::Promise<void> whenWriteDisconnected() override { return kj::NEVER_DONE; }
    void shutdownWrite() override { inner_->shutdownWrite(); }

private:
    kj::Own<kj::AsyncIoStream> inner_;
    const char* send_ = nullptr;
    bool inner_read_ = true;
    kj::Own<kj::PromiseFulfiller<std::size_t>> reading_;
};

}  // namespace

// 10053 is what a send says of a reset it meets as it arrives, and of a network
// that went away. A client whose app was ended kept the engine for the first,
// and one that comes back must not lose it for the second.
TEST_CASE("a write that fails before the read waits to hear why", "[gateway][tls]")
{
    constexpr const char* kAborted =
        "WSASend(): #10053 An established connection was aborted by the software in your host "
        "machine.";
    const auto [read_says, cut] = GENERATE(
        std::pair{"WSARecv(): #64 The specified network name is no longer available.", true},
        std::pair{"WSARecv(): #1236 The network connection was aborted by the local system.",
                  false});
    INFO(read_says);

    auto identity = make_identity();
    REQUIRE(identity);
    auto context = TlsServerContext::create(*identity);
    REQUIRE(context);
    auto io = kj::setupAsyncIo();
    auto listener =
        io.provider->getNetwork().parseAddress("127.0.0.1", 0).wait(io.waitScope)->listen();
    const auto port = static_cast<std::uint16_t>(listener->getPort());
    auto dialled = std::async(std::launch::async, [port] {
        client::ConnectOptions options;
        options.raw = true;
        return TestClient::connect("127.0.0.1", port, 10s, options);
    });
    auto broken = kj::heap<BreakingSocket>(listener->accept().wait(io.waitScope));
    BreakingSocket& socket = *broken;
    TlsStream stream(*context, kj::mv(broken));
    stream.handshake().wait(io.waitScope);
    const auto phone = dialled.get();
    REQUIRE(phone);

    socket.break_with(kAborted);
    bool read_failed = false;
    bool write_failed = false;
    bool cut_at_write = false;
    auto reading = stream.read()
                       .then([](Bytes) {}, [&](kj::Exception&&) { read_failed = true; })
                       .eagerlyEvaluate(nullptr);
    auto writing = stream.write(Bytes{'x'})
                       .then([] {},
                             [&](kj::Exception&&) {
                                 write_failed = true;
                                 cut_at_write = stream.cut_by_peer();
                             })
                       .eagerlyEvaluate(nullptr);
    const auto turn = [&] {
        io.provider->getTimer().afterDelay(20 * kj::MILLISECONDS).wait(io.waitScope);
    };
    turn();
    CHECK_FALSE(write_failed);
    SECTION("the read ends")
    {
        socket.end_read(read_says);
        turn();
        CHECK(read_failed);
        CHECK(write_failed);
        CHECK(cut_at_write == cut);
    }
    SECTION("nobody reads any more")
    {
        reading = nullptr;
        turn();
        CHECK(write_failed);
        CHECK_FALSE(cut_at_write);
    }
}

TEST_CASE("a write waits once 64 KiB are in the socket", "[gateway][tls]")
{
    constexpr std::size_t kTotal = 1024 * 1024;
    constexpr int kReceiveBuffer = 16 * 1024;
    const Bytes all = pattern(kTotal, 6);
    const std::size_t piece = GENERATE(std::size_t{4096}, kTlsRecordBytes);
    std::atomic<std::size_t> taken{0};

    std::function<kj::Promise<void>(TlsStream&)> send_on = [&](TlsStream& stream) {
        const std::size_t at = taken.load();
        if (at >= kTotal) {
            return kj::Promise<void>(kj::READY_NOW);
        }
        const std::size_t size = std::min(piece, kTotal - at);
        return stream.write(ByteView(all).subspan(at, size)).then([&, size] {
            taken += size;
            return send_on(stream);
        });
    };
    Server server([&](TlsStream& stream) {
        KJ_ASSERT(stream.limit_send_buffer().has_value());
        return send_on(stream);
    });
    client::ConnectOptions options;
    options.receive_buffer = kReceiveBuffer;
    options.paused = true;
    auto phone = server.connect(options);

    // Settled when half a second goes by without another write getting through.
    std::size_t before = 0;
    do {
        before = taken.load();
        std::this_thread::sleep_for(500ms);
    } while (taken.load() != before);

    // What the client's TCP has is acknowledged, whoever has read it. The rest of
    // what was sent, and the record still waiting, is what the gateway has in
    // its socket. Each record is 22 bytes longer than what it carries, and the
    // handshake, which the client's count includes, is under 2 KiB.
    const std::size_t sent = (before / piece + 1) * (piece + 22);
    const std::size_t received = static_cast<std::size_t>(phone->tcp_received());
    INFO("writes of " << piece << ": sent " << sent << ", received " << received);
    REQUIRE(received > 0);
    CHECK(before < kTotal);
    CHECK(sent + 2048 <= received + 64 * 1024);

    phone->pause(false);
    REQUIRE(phone->wait_raw(kTotal, 30s));
    CHECK(phone->raw() == all);
    CHECK(server.outcome().empty());
}

// ---- The test client itself ---------------------------------------------------------

TEST_CASE("the test client opens, calls, and keeps what arrives", "[gateway][client]")
{
    // A server just good enough: it checks the signature, answers, and sends one
    // of each thing the client sorts.
    const SigningKey key = SigningKey::generate();
    const Bytes nonce = random_bytes(32);
    Digest fingerprint{};
    bool signature_good = false;
    bool ponged = false;
    FrameReader reader(kMaxClientFrame);

    const auto json = [](TlsStream& stream, const std::string& text) {
        return stream.write(encode_json_frame(text));
    };
    const auto answer = [&](TlsStream& stream, const client::Json& command) -> kj::Promise<void> {
        const std::string op = command.get("op").string();
        const auto id = static_cast<std::uint64_t>(command.get("id").integer().value_or(0));
        if (op == "pong") {
            ponged = true;
            return json(stream, R"({"event":"bye","reason":"stopping"})");
        }
        if (op == "auth") {
            const auto sig = from_base64(command.get("args.sig").string());
            signature_good = sig && verify_signature(key.public_key(),
                                                     opening_message("auth", nonce, fingerprint),
                                                     *sig);
            SpectrumRow row;
            row.sequence = 7;
            row.px = {1, 2, 3};
            // An event between the command and its reply, and a frame longer
            // than the opening allows straight after it.
            Bytes out = encode_json_frame(R"({"event":"lease","state":"held"})");
            for (const Bytes& next :
                 {encode_json_frame(revenant::gateway::base::ok_reply(id, R"({"resume":"secret"})")),
                  encode_json_frame(R"({"event":"long","text":")" + std::string(8000, 'x') + "\"}"),
                  encode_frame(FrameType::Spectrum, encode_spectrum(row))}) {
                out.insert(out.end(), next.begin(), next.end());
            }
            return stream.write(std::move(out));
        }
        return json(stream, "{\"id\":" + std::to_string(id) +
                                R"(,"ok":false,"error":{"code":"refused","message":"No."}})")
            .then([&stream, json] { return json(stream, R"({"event":"ping"})"); });
    };
    std::function<kj::Promise<void>(TlsStream&)> serve = [&](TlsStream& stream) {
        return stream.read().then([&](Bytes data) -> kj::Promise<void> {
            reader.feed(data);
            auto frame = reader.next();
            if (!frame || !*frame) {
                return data.empty() ? kj::Promise<void>(kj::READY_NOW) : serve(stream);
            }
            const std::string text((*frame)->body.begin(), (*frame)->body.end());
            const auto command = client::Json::parse(text);
            KJ_ASSERT(command.has_value());
            return answer(stream, *command).then([&] {
                return ponged ? kj::Promise<void>(kj::READY_NOW) : serve(stream);
            });
        });
    };
    Server server([&](TlsStream& stream) {
        return json(stream, R"({"event":"hello","v":1,"min":1,"nonce":")" + base64(nonce) + "\"}")
            .then([&] { return serve(stream); });
    });
    fingerprint = server.identity.fingerprint;

    auto made = TestClient::connect("127.0.0.1", server.port, 10s);
    REQUIRE(made);
    TestClient& phone = **made;
    const auto reply = phone.auth("device-1", key);
    REQUIRE(reply.ok);
    CHECK(reply.result.get("resume").string() == "secret");

    const auto path = std::filesystem::temp_directory_path() /
                      ("revenant-gateway-client-" + std::to_string(server.port) + ".jsonl");
    REQUIRE(phone.record(path));

    const auto refused = phone.call("tune", R"({"vrx":1})");
    CHECK_FALSE(refused.ok);
    CHECK(refused.code == "refused");
    CHECK(refused.message == "No.");

    CHECK(phone.wait_event("lease", [](const client::Json& e) {
        return e.get("state").string() == "held";
    }));
    CHECK(phone.wait_event("long"));
    REQUIRE(phone.latest_spectrum(0));
    CHECK(phone.latest_spectrum(0)->value.sequence == 7);
    CHECK_FALSE(phone.latest_spectrum(1));
    REQUIRE(phone.wait_closed());
    CHECK(phone.bye_reason() == "stopping");
    CHECK(phone.end() == "close_notify");
    CHECK(phone.faults().empty());
    CHECK(server.outcome().empty());
    server.stop();
    CHECK(signature_good);
    CHECK(ponged);

    made->reset();
    std::ifstream in(path, std::ios::binary);
    std::string recorded((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(path);
    CHECK(recorded.find("secret") == std::string::npos);
    CHECK(recorded.find("device-1") == std::string::npos);
    CHECK(recorded.find(base64(nonce)) == std::string::npos);
    CHECK(recorded.find("<resume>") != std::string::npos);
    CHECK(recorded.find(R"("code":"refused")") != std::string::npos);
    CHECK(recorded.find(R"("type":1,"bytes":)") != std::string::npos);
    std::size_t lines = 0;
    for (std::size_t at = 0; at < recorded.size(); ++lines) {
        const std::size_t end = recorded.find('\n', at);
        CHECK(client::Json::parse(recorded.substr(at, end - at)));
        at = end + 1;
    }
    // hello, auth, lease, reply, long, row, tune, refusal, ping, pong, bye.
    CHECK(lines == 11);
}

TEST_CASE("the test client reads a pairing URL", "[gateway][client]")
{
    Digest fingerprint{};
    fingerprint.fill(0xA5);
    const Bytes code(16, 0x3C);
    const std::string tail = "&f=" + base64url(fingerprint) + "&c=" + base64url(code);
    const auto url = client::parse_pairing_url(
        "revenant://pair?v=1&h=192.0.2.24&h=198.51.100.24&p=17702" + tail);
    REQUIRE(url);
    CHECK(url->hosts == std::vector<std::string>{"192.0.2.24", "198.51.100.24"});
    CHECK(url->port == 17702);
    CHECK(url->fingerprint == fingerprint);
    CHECK(url->code == base64url(code));

    CHECK_FALSE(client::parse_pairing_url("https://pair?v=1&h=192.0.2.24&p=17702" + tail));
    CHECK_FALSE(client::parse_pairing_url("revenant://pair?v=1&p=17702" + tail));
    CHECK_FALSE(client::parse_pairing_url("revenant://pair?v=1&h=192.0.2.24&p=99999" + tail));
    CHECK_FALSE(client::parse_pairing_url("revenant://pair?v=1&h=192.0.2.24&p=17702&c=AAAA"));
}

TEST_CASE("the test client reads JSON by path", "[gateway][client]")
{
    const auto json =
        client::Json::parse(R"({"items":[{"vrx":3,"ns":"1700000000000000001"},{"on":true}],"n":null})");
    REQUIRE(json);
    CHECK(json->get("items").size() == 2);
    CHECK(json->get("items.0.vrx").number() == 3.0);
    CHECK(json->get("items.0.ns").integer() == 1700000000000000001);
    CHECK(json->get("items.1.on").boolean());
    CHECK(json->get("n").is_null());
    CHECK_FALSE(json->has("items.2.vrx"));
    CHECK_FALSE(json->has("nothing.at.all"));
    CHECK(std::isnan(json->get("items").number()));
    CHECK_FALSE(client::Json::parse("{"));
}

TEST_CASE("the test client decodes sound and finds its tone", "[gateway][client]")
{
    constexpr int kSamples = 960;
    int error = OPUS_OK;
    OpusEncoder* encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, &error);
    REQUIRE(encoder != nullptr);
    std::vector<client::Timed<SoundPacket>> packets;
    for (int n = 0; n < 100; ++n) {
        std::vector<float> pcm(kSamples);
        for (int i = 0; i < kSamples; ++i) {
            pcm[static_cast<std::size_t>(i)] = static_cast<float>(
                0.5 * std::sin(2.0 * std::numbers::pi * 700.0 * (n * kSamples + i) / 48000.0));
        }
        SoundPacket packet;
        packet.sequence = static_cast<std::uint32_t>(n);
        packet.opus.resize(1275);
        const int size = opus_encode_float(encoder, pcm.data(), kSamples, packet.opus.data(),
                                           static_cast<opus_int32>(packet.opus.size()));
        REQUIRE(size > 0);
        packet.opus.resize(static_cast<std::size_t>(size));
        if (n != 50) {
            packets.push_back({client::Clock::now(), packet});
        }
    }
    opus_encoder_destroy(encoder);

    const auto pcm = client::decode_opus(packets);
    REQUIRE(pcm);
    CHECK(pcm->channels == 1);
    CHECK(pcm->lost == 1);
    CHECK(pcm->samples.size() == 100 * kSamples);
    const auto tone = client::measure_tone(pcm->channel(0));
    CHECK(std::abs(tone.hz - 700.0) < 0.5);
    CHECK(std::abs(tone.rms - 0.5 / std::numbers::sqrt2) < 0.02);
}
