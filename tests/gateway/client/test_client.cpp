#include "tests/gateway/client/test_client.h"

#include <kj/exception.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <numbers>
#include <thread>
#include <utility>

// After kj and capnp, whose names windows.h would otherwise redefine.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <opus.h>

#include "tools/gateway/base/protocol.h"

namespace revenant::gateway::test {
namespace {

using capnp::JsonValue;

// How long a wait on the socket lasts before the thread looks at its flags.
constexpr int kPollMs = 20;

[[nodiscard]] std::string_view view_of(capnp::Text::Reader text)
{
    return {text.begin(), text.size()};
}

[[nodiscard]] std::string openssl_reason()
{
    const unsigned long code = ERR_peek_error();
    const char* reason = code == 0 ? nullptr : ERR_reason_error_string(code);
    std::string out = reason != nullptr ? reason : "no reason given";
    ERR_clear_error();
    return out;
}

[[nodiscard]] ByteView bytes_of(std::string_view text)
{
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

[[nodiscard]] std::string_view text_of(const Bytes& bytes)
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void start_winsock()
{
    static const int started = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    static_cast<void>(started);
}

// ---- Sockets --------------------------------------------------------------------

class Socket {
public:
    Socket() = default;
    explicit Socket(SOCKET s) : s_(s) {}
    Socket(Socket&& other) noexcept : s_(std::exchange(other.s_, INVALID_SOCKET)) {}
    Socket& operator=(Socket&& other) noexcept
    {
        std::swap(s_, other.s_);
        return *this;
    }
    ~Socket() { reset(); }

    [[nodiscard]] SOCKET get() const { return s_; }
    void reset()
    {
        if (s_ != INVALID_SOCKET) {
            closesocket(std::exchange(s_, INVALID_SOCKET));
        }
    }

private:
    SOCKET s_ = INVALID_SOCKET;
};

// True when the socket is ready for `events` or has failed, which the call that
// follows then reports.
[[nodiscard]] bool wait_socket(SOCKET s, short events, int ms)
{
    WSAPOLLFD fd{};
    fd.fd = s;
    fd.events = events;
    return WSAPoll(&fd, 1, ms) != 0;
}

[[nodiscard]] int remaining_ms(Clock::time_point deadline)
{
    const auto left = std::chrono::ceil<Millis>(deadline - Clock::now()).count();
    return static_cast<int>(std::clamp<long long>(left, 0, 60'000));
}

[[nodiscard]] Expected<Socket> open_socket(const std::string& address, std::uint16_t port,
                                           Clock::time_point deadline, int receive_buffer,
                                           const std::string& from = {})
{
    start_winsock();
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &to.sin_addr) != 1) {
        return fail(address + " is not an IPv4 address");
    }
    Socket s(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (s.get() == INVALID_SOCKET) {
        return fail("could not make a socket", WSAGetLastError());
    }
    if (!from.empty()) {
        sockaddr_in own{};
        own.sin_family = AF_INET;
        if (inet_pton(AF_INET, from.c_str(), &own.sin_addr) != 1 ||
            ::bind(s.get(), reinterpret_cast<const sockaddr*>(&own), sizeof(own)) != 0) {
            return fail("could not connect from " + from, WSAGetLastError());
        }
    }
    if (receive_buffer > 0) {
        setsockopt(s.get(), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receive_buffer),
                   sizeof(receive_buffer));
    }
    const BOOL on = TRUE;
    setsockopt(s.get(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    u_long nonblocking = 1;
    ioctlsocket(s.get(), static_cast<long>(FIONBIO), &nonblocking);
    if (::connect(s.get(), reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) {
        if (const int code = WSAGetLastError(); code != WSAEWOULDBLOCK) {
            return fail(std::format("could not connect to {}:{}", address, port), code);
        }
        if (!wait_socket(s.get(), POLLWRNORM, remaining_ms(deadline))) {
            return fail(std::format("{}:{} did not answer in time", address, port),
                        ErrorCategory::TimedOut);
        }
        int error = 0;
        int length = sizeof(error);
        getsockopt(s.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
        if (error != 0) {
            return fail(std::format("could not connect to {}:{}", address, port), error);
        }
    }
    return s;
}

struct Free {
    void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
    void operator()(SSL* p) const { SSL_free(p); }
    void operator()(X509* p) const { X509_free(p); }
    void operator()(::OpusDecoder* p) const { opus_decoder_destroy(p); }
};
template <class T>
using Owned = std::unique_ptr<T, Free>;

// Counts the tickets a server sends. The pointer is the client's counter.
int on_new_session(SSL* ssl, SSL_SESSION*)
{
    auto* count = static_cast<std::atomic<int>*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
    count->fetch_add(1);
    return 0;  // OpenSSL keeps the session
}

// ---- Redaction -------------------------------------------------------------------

// True when anything in the value was replaced.
bool redact_value(JsonValue::Builder value, const std::string& path, const Redact& redact)
{
    bool changed = false;
    switch (value.which()) {
        case JsonValue::STRING: {
            const auto text = value.asReader().getString();
            if (const auto other = redact(path, view_of(text))) {
                value.setString(capnp::Text::Reader(other->c_str(), other->size()));
                changed = true;
            }
            break;
        }
        case JsonValue::ARRAY:
            for (auto item : value.getArray()) {
                changed = redact_value(item, path, redact) || changed;
            }
            break;
        case JsonValue::OBJECT:
            for (auto member : value.getObject()) {
                std::string inner = path + ".";
                inner += view_of(member.asReader().getName());
                changed = redact_value(member.getValue(), inner, redact) || changed;
            }
            break;
        default: break;
    }
    return changed;
}

// What the paths of one message begin with: its op, its event, or for a reply
// the op it answers, which `ops` remembers from the command.
[[nodiscard]] std::string message_name(const Json& json, std::map<std::int64_t, std::string>& ops)
{
    if (json.get("event").is_string()) {
        return json.get("event").string();
    }
    const auto id = json.get("id").integer();
    if (json.get("op").is_string()) {
        if (id) {
            ops[*id] = json.get("op").string();
        }
        return json.get("op").string();
    }
    const auto found = id ? ops.find(*id) : ops.end();
    return found == ops.end() ? "?" : found->second;
}

// Nothing when the text is not JSON. The text itself when nothing in it was
// replaced, so an untouched message is recorded exactly as it was sent.
[[nodiscard]] std::optional<std::string> redacted(std::string_view text, const Redact& redact,
                                                  std::map<std::int64_t, std::string>& ops)
{
    const auto json = Json::parse(text);
    if (!json) {
        return std::nullopt;
    }
    const std::string name = message_name(*json, ops);
    try {
        capnp::MallocMessageBuilder message;
        auto root = message.initRoot<JsonValue>();
        capnp::JsonCodec codec;
        codec.decodeRaw(kj::arrayPtr(text.data(), text.size()), root);
        if (!redact || !redact_value(root, name, redact)) {
            return std::string(text);
        }
        const auto out = codec.encodeRaw(root.asReader());
        return std::string(out.cStr(), out.size());
    } catch (const kj::Exception&) {
        return std::nullopt;
    }
}

}  // namespace

// ---- Json ------------------------------------------------------------------------

Expected<Json> Json::parse(std::string_view text)
{
    try {
        auto message = std::make_shared<capnp::MallocMessageBuilder>();
        auto root = message->initRoot<JsonValue>();
        capnp::JsonCodec codec;
        codec.decodeRaw(kj::arrayPtr(text.data(), text.size()), root);
        const JsonValue::Reader value = root.asReader();
        return Json(std::move(message), value);
    } catch (const kj::Exception& e) {
        return fail(std::string("invalid JSON: ") + e.getDescription().cStr());
    }
}

Json Json::get(std::string_view path) const
{
    Json at_now = *this;
    while (at_now.exists() && !path.empty()) {
        const std::size_t dot = path.find('.');
        const std::string_view step = path.substr(0, dot);
        path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        Json next;
        if (at_now.is_object()) {
            for (auto member : at_now.value_.getObject()) {
                if (view_of(member.getName()) == step) {
                    next = Json(message_, member.getValue());
                    break;
                }
            }
        } else if (at_now.is_array()) {
            std::size_t index = 0;
            const auto [end, error] = std::from_chars(step.data(), step.data() + step.size(), index);
            if (error == std::errc{} && end == step.data() + step.size()) {
                next = at_now.at(index);
            }
        }
        at_now = std::move(next);
    }
    return at_now;
}

double Json::number(double fallback) const
{
    return is_number() ? value_.getNumber() : fallback;
}

std::string Json::string(std::string_view fallback) const
{
    return std::string(is_string() ? view_of(value_.getString()) : fallback);
}

bool Json::boolean(bool fallback) const
{
    return is_boolean() ? value_.getBoolean() : fallback;
}

std::optional<std::int64_t> Json::integer() const
{
    if (is_number()) {
        const double value = value_.getNumber();
        if (value == std::floor(value) && std::fabs(value) <= 9007199254740992.0) {
            return static_cast<std::int64_t>(value);
        }
    } else if (is_string()) {
        const std::string_view text = view_of(value_.getString());
        std::int64_t value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error == std::errc{} && !text.empty() && end == text.data() + text.size()) {
            return value;
        }
    }
    return std::nullopt;
}

std::size_t Json::size() const
{
    return is_array() ? value_.getArray().size() : is_object() ? value_.getObject().size() : 0;
}

Json Json::at(std::size_t index) const
{
    if (index >= size()) {
        return {};
    }
    const auto place = static_cast<capnp::uint>(index);
    return is_array() ? Json(message_, value_.getArray()[place])
                      : Json(message_, value_.getObject()[place].getValue());
}

std::vector<Json> Json::items() const
{
    std::vector<Json> out;
    for (std::size_t i = 0; i < size(); ++i) {
        out.push_back(at(i));
    }
    return out;
}

std::vector<std::string> Json::keys() const
{
    std::vector<std::string> out;
    if (is_object()) {
        for (auto member : value_.getObject()) {
            out.emplace_back(view_of(member.getName()));
        }
    }
    return out;
}

std::string Json::text() const
{
    if (!exists()) {
        return "(missing)";
    }
    const auto out = capnp::JsonCodec().encodeRaw(value_);
    return std::string(out.cStr(), out.size());
}

// ---- The pairing URL ----------------------------------------------------------------

Expected<PairingUrl> parse_pairing_url(std::string_view url)
{
    constexpr std::string_view kStart = "revenant://pair?";
    if (!url.starts_with(kStart)) {
        return fail("not a pairing URL");
    }
    url.remove_prefix(kStart.size());

    const auto number = [](std::string_view text) -> std::optional<int> {
        int value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || text.empty() || end != text.data() + text.size()) {
            return std::nullopt;
        }
        return value;
    };

    PairingUrl out;
    bool has_fingerprint = false;
    while (!url.empty()) {
        const std::size_t end = url.find('&');
        const std::string_view part = url.substr(0, end);
        url = end == std::string_view::npos ? std::string_view{} : url.substr(end + 1);
        const std::size_t equals = part.find('=');
        if (equals == std::string_view::npos) {
            return fail("a part of the pairing URL has no value");
        }
        const std::string_view name = part.substr(0, equals);
        const std::string_view value = part.substr(equals + 1);
        if (name == "v") {
            out.version = number(value).value_or(0);
        } else if (name == "h") {
            in_addr parsed{};
            const std::string host(value);
            if (inet_pton(AF_INET, host.c_str(), &parsed) != 1) {
                return fail("the pairing URL has an address that is not IPv4");
            }
            out.hosts.push_back(host);
        } else if (name == "p") {
            const int port = number(value).value_or(0);
            if (port < 1 || port > 65535) {
                return fail("the pairing URL has a bad port");
            }
            out.port = static_cast<std::uint16_t>(port);
        } else if (name == "f") {
            const auto bytes = from_base64url(value);
            if (!bytes || bytes->size() != out.fingerprint.size()) {
                return fail("the pairing URL has a bad fingerprint");
            }
            std::ranges::copy(*bytes, out.fingerprint.begin());
            has_fingerprint = true;
        } else if (name == "c") {
            const auto bytes = from_base64url(value);
            if (!bytes || bytes->size() != 16) {
                return fail("the pairing URL has a bad code");
            }
            out.code = std::string(value);
        }
    }
    if (out.version < 1 || out.hosts.empty() || out.port == 0 || !has_fingerprint ||
        out.code.empty()) {
        return fail("the pairing URL is missing a part");
    }
    return out;
}

std::optional<std::string> redact_opening(std::string_view path, std::string_view)
{
    // Whole paths, because "code" is also what an error carries and "name" is
    // in half the messages there are.
    constexpr std::array<std::string_view, 14> kSecret = {
        "hello.nonce",          "pair.args.code",     "pair.args.name",
        "pair.args.key",        "pair.args.sig",      "pair.result.device",
        "pair.result.computer", "pair.result.resume", "auth.args.device",
        "auth.args.sig",        "auth.args.resume",   "auth.result.device",
        "auth.result.computer", "auth.result.resume"};
    if (std::ranges::find(kSecret, path) == kSecret.end()) {
        return std::nullopt;
    }
    return "<" + std::string(path.substr(path.rfind('.') + 1)) + ">";
}

// ---- The client ------------------------------------------------------------------------

struct TestClient::Impl {
    struct LogEntry {
        double ms = 0.0;
        bool from_client = false;
        std::uint8_t type = 0;
        std::size_t bytes = 0;
        std::string json;
    };

    Impl(const ConnectOptions& opts, Clock::time_point now)
        : options(opts), started(now), paused(opts.paused), pings(opts.answer_pings)
    {
    }

    ~Impl()
    {
        stop = true;
        if (receiver.joinable()) {
            receiver.join();
        }
    }

    // ---- Bytes to the server -----------------------------------------------------
    //
    // An SSL object is not safe for two threads, so ssl_mutex guards it, and is
    // never held while the socket blocks: the receiver has to be able to read
    // while a send waits, or two full directions would wait for each other for
    // ever. send_mutex keeps the ciphertext in the order OpenSSL made it.

    [[nodiscard]] bool send_all(const std::vector<char>& data)
    {
        std::size_t sent = 0;
        while (sent < data.size()) {
            if (stop || is_closed()) {
                return false;
            }
            const int count = ::send(socket.get(), data.data() + sent,
                                     static_cast<int>(data.size() - sent), 0);
            if (count >= 0) {
                sent += static_cast<std::size_t>(count);
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                static_cast<void>(wait_socket(socket.get(), POLLWRNORM, kPollMs));
            } else {
                finish(std::format("send failed with Winsock error {}", WSAGetLastError()));
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::vector<char> take_ciphertext()
    {
        const std::lock_guard hold(ssl_mutex);
        std::vector<char> out(BIO_ctrl_pending(to_server));
        if (!out.empty()) {
            BIO_read(to_server, out.data(), static_cast<int>(out.size()));
        }
        return out;
    }

    // The receiver passes wait = false: when a sender holds the socket, that
    // sender takes the receiver's bytes along, since it looks again after it
    // has let go.
    [[nodiscard]] bool pump(bool wait)
    {
        for (;;) {
            std::unique_lock own(send_mutex, std::defer_lock);
            if (wait) {
                own.lock();
            } else if (!own.try_lock()) {
                return true;
            }
            for (auto data = take_ciphertext(); !data.empty(); data = take_ciphertext()) {
                if (!send_all(data)) {
                    return false;
                }
            }
            own.unlock();
            const std::lock_guard hold(ssl_mutex);
            if (BIO_ctrl_pending(to_server) == 0) {
                return true;
            }
        }
    }

    [[nodiscard]] bool send_plain(ByteView data)
    {
        while (!data.empty()) {
            const std::size_t size = std::min<std::size_t>(data.size(), 16 * 1024);
            if (is_closed()) {
                return false;
            }
            {
                const std::lock_guard hold(ssl_mutex);
                ERR_clear_error();
                std::size_t written = 0;
                if (SSL_write_ex(ssl.get(), data.data(), size, &written) != 1) {
                    ERR_clear_error();
                    return false;
                }
            }
            if (!pump(true)) {
                return false;
            }
            data = data.subspan(size);
        }
        return true;
    }

    [[nodiscard]] bool send_frame(std::uint8_t type, ByteView body)
    {
        log(true, type, body);
        return send_plain(encode_frame(static_cast<FrameType>(type), body));
    }

    // ---- Bytes from the server ------------------------------------------------------

    void receive()
    {
        while (!stop && !is_closed()) {
            if (paused) {
                std::this_thread::sleep_for(Millis(2));
                continue;
            }
            Bytes plain;
            std::string why;
            {
                const std::lock_guard hold(ssl_mutex);
                why = decrypt(plain);
            }
            if (!pump(false)) {
                break;
            }
            if (!plain.empty()) {
                take(plain);
            }
            if (!why.empty()) {
                finish(why);
                break;
            }
            if (!wait_socket(socket.get(), POLLRDNORM, kPollMs)) {
                continue;
            }
            std::array<char, 16 * 1024> buffer;
            const int count = recv(socket.get(), buffer.data(), static_cast<int>(buffer.size()), 0);
            if (count > 0) {
                const std::lock_guard hold(ssl_mutex);
                BIO_write(from_server, buffer.data(), count);
            } else if (count == 0) {
                finish("eof");
            } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                finish(std::format("recv failed with Winsock error {}", WSAGetLastError()));
            }
        }
    }

    // Everything OpenSSL can give now, and how the stream ended if it has.
    [[nodiscard]] std::string decrypt(Bytes& plain)
    {
        std::array<std::uint8_t, 16 * 1024> buffer;
        for (;;) {
            ERR_clear_error();
            std::size_t count = 0;
            const int done = SSL_read_ex(ssl.get(), buffer.data(), buffer.size(), &count);
            if (done == 1) {
                plain.insert(plain.end(), buffer.begin(),
                             buffer.begin() + static_cast<std::ptrdiff_t>(count));
                continue;
            }
            switch (SSL_get_error(ssl.get(), done)) {
                case SSL_ERROR_WANT_READ: return {};
                case SSL_ERROR_ZERO_RETURN: return "close_notify";
                default: return "TLS: " + openssl_reason();
            }
        }
    }

    void take(const Bytes& plain)
    {
        if (options.raw) {
            const std::lock_guard hold(mutex);
            raw.insert(raw.end(), plain.begin(), plain.end());
            changed.notify_all();
            return;
        }
        reader.feed(plain);
        for (;;) {
            auto frame = reader.next();
            if (!frame) {
                fault(frame.error().message);
                finish("the server sent a frame that is not allowed: " + frame.error().message);
                return;
            }
            if (!*frame) {
                return;
            }
            take_frame(std::move(**frame));
        }
    }

    void take_frame(Frame frame)
    {
        const auto now = Clock::now();
        log(false, frame.type, frame.body);
        if (frame.type == static_cast<std::uint8_t>(FrameType::Json)) {
            take_json(text_of(frame.body), now);
            return;
        }
        const std::lock_guard hold(mutex);
        const auto keep = [&](auto decoded, auto& into) {
            if (decoded) {
                into.push_back({now, std::move(*decoded)});
            } else {
                faults.push_back(std::format("frame type {}: {}", frame.type,
                                             decoded.error().message));
            }
        };
        switch (static_cast<FrameType>(frame.type)) {
            case FrameType::Spectrum: keep(decode_spectrum(frame.body), spectrum); break;
            case FrameType::Sound: keep(decode_sound(frame.body), sound); break;
            case FrameType::Passband: keep(decode_passband(frame.body), passband); break;
            case FrameType::Image: keep(decode_image(frame.body), images); break;
            // The protocol says to skip a type one does not know.
            default: break;
        }
        changed.notify_all();
    }

    void take_json(std::string_view text, Clock::time_point now)
    {
        auto json = Json::parse(text);
        if (!json || !json->is_object()) {
            fault(json ? "a message that is not an object" : json.error().message);
            return;
        }
        if (json->get("event").is_string()) {
            const std::string name = json->get("event").string();
            {
                const std::lock_guard hold(mutex);
                if (name == "bye") {
                    bye = json->get("reason").string();
                }
                events.push_back({events.size(), now, name, *json});
                changed.notify_all();
            }
            if (name == "ping" && pings) {
                static_cast<void>(send_command("pong", "{}"));
            }
            return;
        }
        const auto id = json->get("id").integer();
        if (!id || *id < 0 || !json->get("ok").is_boolean()) {
            fault("neither an event nor a reply: " + std::string(text.substr(0, 200)));
            return;
        }
        Reply reply;
        reply.ok = json->get("ok").boolean();
        reply.result = json->get("result");
        reply.error = json->get("error");
        reply.code = reply.error.get("code").string();
        reply.message = reply.error.get("message").string();
        if (reply.ok) {
            // The first good reply is the opening's, and from it on the longer
            // frames are allowed.
            reader.set_limit(kMaxGatewayFrame);
        }
        const std::lock_guard hold(mutex);
        if (!replies.emplace(static_cast<std::uint64_t>(*id), std::move(reply)).second) {
            faults.push_back(std::format("a second reply to {}", *id));
        }
        changed.notify_all();
    }

    [[nodiscard]] std::uint64_t send_command(std::string_view op, std::string_view args)
    {
        const std::uint64_t id = next_id.fetch_add(1);
        const std::string text = std::format(R"({{"id":{},"op":{},"args":{}}})", id,
                                             base::json_string(op), args);
        static_cast<void>(send_frame(0, bytes_of(text)));
        return id;
    }

    // ---- State ---------------------------------------------------------------------------

    void fault(std::string text)
    {
        const std::lock_guard hold(mutex);
        faults.push_back(std::move(text));
        changed.notify_all();
    }

    // The first reason stands.
    void finish(std::string why)
    {
        const std::lock_guard hold(mutex);
        if (ended.empty()) {
            ended = std::move(why);
        }
        changed.notify_all();
    }

    [[nodiscard]] bool is_closed() const
    {
        const std::lock_guard hold(mutex);
        return !ended.empty();
    }

    // Waits for `ready`, which runs under the lock. Gives up early once the
    // connection has closed, since nothing more can come.
    template <class Ready>
    [[nodiscard]] bool wait(Millis timeout, Ready ready) const
    {
        std::unique_lock hold(mutex);
        changed.wait_for(hold, timeout, [&] { return ready() || !ended.empty(); });
        return ready();
    }

    void log(bool from_client, std::uint8_t type, ByteView body)
    {
        LogEntry entry;
        entry.from_client = from_client;
        entry.type = type;
        entry.bytes = body.size();
        if (type == 0) {
            entry.json.assign(reinterpret_cast<const char*>(body.data()), body.size());
        }
        const std::lock_guard hold(log_mutex);
        entry.ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
        if (recording.is_open()) {
            write_entry(entry);
        }
        entries.push_back(std::move(entry));
    }

    void write_entry(const LogEntry& entry)
    {
        recording << std::format(R"({{"t":{:.1f},"from":"{}","type":{},)", entry.ms,
                                 entry.from_client ? "client" : "gateway", entry.type);
        const auto json = entry.type == 0 ? redacted(entry.json, redact, ops) : std::nullopt;
        if (json) {
            recording << "\"json\":" << *json;
        } else {
            recording << "\"bytes\":" << entry.bytes;
        }
        recording << "}\n";
        recording.flush();
    }

    // ---- Opening -----------------------------------------------------------------------------

    [[nodiscard]] Status handshake(Clock::time_point deadline)
    {
        ctx.reset(SSL_CTX_new(TLS_client_method()));
        if (!ctx) {
            return fail("could not set up TLS: " + openssl_reason());
        }
        const int version = options.tls12_only ? TLS1_2_VERSION : TLS1_3_VERSION;
        SSL_CTX_set_min_proto_version(ctx.get(), version);
        SSL_CTX_set_max_proto_version(ctx.get(), version);
        // No chain to check: the fingerprint is the whole of the trust.
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_session_cache_mode(ctx.get(),
                                       SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
        SSL_CTX_set_app_data(ctx.get(), &tickets);
        SSL_CTX_sess_set_new_cb(ctx.get(), on_new_session);
        ssl.reset(SSL_new(ctx.get()));
        from_server = BIO_new(BIO_s_mem());
        to_server = BIO_new(BIO_s_mem());
        BIO_set_mem_eof_return(from_server, -1);
        BIO_set_mem_eof_return(to_server, -1);
        SSL_set_bio(ssl.get(), from_server, to_server);
        SSL_set_connect_state(ssl.get());

        for (;;) {
            ERR_clear_error();
            const int done = SSL_connect(ssl.get());
            if (done == 1) {
                break;
            }
            const int why = SSL_get_error(ssl.get(), done);
            const std::string reason = why == SSL_ERROR_WANT_READ ? "" : openssl_reason();
            static_cast<void>(send_all(take_ciphertext()));
            if (why != SSL_ERROR_WANT_READ) {
                return fail("the TLS handshake failed: " + reason);
            }
            if (!wait_socket(socket.get(), POLLRDNORM, remaining_ms(deadline))) {
                return fail("the TLS handshake took too long", ErrorCategory::TimedOut);
            }
            std::array<char, 16 * 1024> buffer;
            const int count = recv(socket.get(), buffer.data(), static_cast<int>(buffer.size()), 0);
            if (count > 0) {
                BIO_write(from_server, buffer.data(), count);
            } else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
                return fail("the server closed the connection during the TLS handshake",
                            ErrorCategory::Disconnected);
            }
        }

        const Owned<X509> cert(SSL_get1_peer_certificate(ssl.get()));
        unsigned char* der = nullptr;
        const int length = cert ? i2d_X509(cert.get(), &der) : -1;
        if (length <= 0) {
            return fail("the server showed no certificate");
        }
        fingerprint = sha256(ByteView(der, static_cast<std::size_t>(length)));
        OPENSSL_free(der);
        // Before the client's own last handshake message leaves.
        if (options.pin && *options.pin != fingerprint) {
            return fail("the server's certificate is not the one that was pinned",
                        ErrorCategory::Unauthenticated);
        }
        if (!send_all(take_ciphertext())) {
            return fail("the server closed the connection during the TLS handshake",
                        ErrorCategory::Disconnected);
        }
        return {};
    }

    // sig, over what the forgery says or the truth.
    [[nodiscard]] std::string sign(std::string_view purpose, const Bytes& nonce,
                                   const SigningKey& key, const Forgery& forgery) const
    {
        if (forgery.signature) {
            return base64(*forgery.signature);
        }
        const std::string said = forgery.purpose.value_or(std::string(purpose));
        return base64(key.sign(opening_message(said, forgery.nonce ? *forgery.nonce : nonce,
                                               forgery.fingerprint.value_or(fingerprint))));
    }

    const ConnectOptions options;
    const Clock::time_point started;
    Digest fingerprint{};
    std::atomic<int> tickets{0};

    Socket socket;
    Owned<SSL_CTX> ctx;
    Owned<SSL> ssl;
    // Both belong to ssl.
    BIO* from_server = nullptr;
    BIO* to_server = nullptr;
    std::mutex ssl_mutex;
    std::mutex send_mutex;

    std::atomic<bool> stop{false};
    std::atomic<bool> paused;
    std::atomic<bool> pings;
    std::atomic<std::uint64_t> next_id{1};

    // The receiver's alone.
    FrameReader reader{kMaxOpeningFrame};

    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    std::string ended;
    std::string bye;
    std::vector<Event> events;
    std::map<std::uint64_t, Reply> replies;
    std::vector<Timed<SpectrumRow>> spectrum;
    std::vector<Timed<SoundPacket>> sound;
    std::vector<Timed<PassbandRow>> passband;
    std::vector<Timed<ImageRows>> images;
    std::vector<std::string> faults;
    Bytes raw;

    std::mutex log_mutex;
    std::vector<LogEntry> entries;
    std::ofstream recording;
    Redact redact;
    std::map<std::int64_t, std::string> ops;

    std::thread receiver;
};

TestClient::TestClient(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TestClient::~TestClient() = default;

Expected<std::unique_ptr<TestClient>> TestClient::connect(const std::string& address,
                                                          std::uint16_t port, Millis timeout,
                                                          const ConnectOptions& options)
{
    const auto now = Clock::now();
    auto impl = std::make_unique<Impl>(options, now);
    auto socket = open_socket(address, port, now + timeout, options.receive_buffer, options.from);
    if (!socket) {
        return std::unexpected(socket.error());
    }
    impl->socket = std::move(*socket);
    if (auto done = impl->handshake(now + timeout); !done) {
        return std::unexpected(done.error());
    }
    Impl* running = impl.get();
    impl->receiver = std::thread([running] { running->receive(); });
    return std::unique_ptr<TestClient>(new TestClient(std::move(impl)));
}

const Digest& TestClient::fingerprint() const { return impl_->fingerprint; }

std::string TestClient::tls_version() const
{
    const std::lock_guard hold(impl_->ssl_mutex);
    return SSL_get_version(impl_->ssl.get());
}

int TestClient::tickets() const { return impl_->tickets; }

Clock::time_point TestClient::started() const { return impl_->started; }

std::optional<Hello> TestClient::hello(Millis timeout)
{
    const auto event = wait_event("hello", {}, timeout);
    if (!event) {
        return std::nullopt;
    }
    auto nonce = from_base64(event->json.get("nonce").string());
    if (!nonce) {
        impl_->fault("hello has no usable nonce");
        return std::nullopt;
    }
    return Hello{static_cast<int>(event->json.get("v").number(0)),
                 static_cast<int>(event->json.get("min").number(0)), std::move(*nonce)};
}

Reply TestClient::pair(const PairingUrl& url, std::string_view name, const SigningKey& key,
                       const Forgery& forgery, Millis timeout)
{
    const auto greeting = hello(timeout);
    if (!greeting) {
        return {.message = "no hello came"};
    }
    base::JsonObject args;
    args.add_i64("v", forgery.version)
        .add_string("code", url.code)
        .add_string("name", name)
        .add_string("key", base64(key.public_key()))
        .add_string("sig", impl_->sign("pair", greeting->nonce, key, forgery));
    return call("pair", args.str(), timeout);
}

Reply TestClient::pair(std::string_view url, std::string_view name, const SigningKey& key,
                       const Forgery& forgery, Millis timeout)
{
    const auto parsed = parse_pairing_url(url);
    if (!parsed) {
        return {.message = parsed.error().message};
    }
    return pair(*parsed, name, key, forgery, timeout);
}

Reply TestClient::auth(std::string_view device, const SigningKey& key, std::string_view resume,
                       const Forgery& forgery, Millis timeout)
{
    const auto greeting = hello(timeout);
    if (!greeting) {
        return {.message = "no hello came"};
    }
    base::JsonObject args;
    args.add_i64("v", forgery.version)
        .add_string("device", device)
        .add_string("sig", impl_->sign("auth", greeting->nonce, key, forgery));
    if (!resume.empty()) {
        args.add_string("resume", resume);
    }
    return call("auth", args.str(), timeout);
}

Reply TestClient::call(std::string_view op, std::string_view args_json, Millis timeout)
{
    const std::uint64_t id = send_command(op, args_json);
    auto reply = wait_reply(id, timeout);
    if (!reply) {
        return {.message = closed() ? "the connection closed without a reply: " + end()
                                    : "no reply came in time"};
    }
    return std::move(*reply);
}

std::uint64_t TestClient::send_command(std::string_view op, std::string_view args_json)
{
    return impl_->send_command(op, args_json);
}

std::optional<Reply> TestClient::wait_reply(std::uint64_t id, Millis timeout)
{
    std::optional<Reply> out;
    static_cast<void>(impl_->wait(timeout, [&] {
        const auto found = impl_->replies.find(id);
        if (found != impl_->replies.end()) {
            out = found->second;
        }
        return out.has_value();
    }));
    return out;
}

bool TestClient::send_raw(ByteView bytes) { return impl_->send_plain(bytes); }
bool TestClient::send_raw(std::string_view bytes) { return impl_->send_plain(bytes_of(bytes)); }

bool TestClient::send_frame(std::uint8_t type, ByteView body)
{
    return impl_->send_frame(type, body);
}

bool TestClient::send_json(std::string_view json) { return impl_->send_frame(0, bytes_of(json)); }

bool TestClient::request_key_update()
{
    {
        const std::lock_guard hold(impl_->ssl_mutex);
        ERR_clear_error();
        if (SSL_key_update(impl_->ssl.get(), SSL_KEY_UPDATE_REQUESTED) != 1 ||
            SSL_do_handshake(impl_->ssl.get()) != 1) {
            ERR_clear_error();
            return false;
        }
    }
    return impl_->pump(true);
}

std::optional<Event> TestClient::wait_event(std::string_view name,
                                            const std::function<bool(const Json&)>& accept,
                                            Millis timeout, std::size_t from)
{
    std::optional<Event> out;
    std::size_t next = from;
    static_cast<void>(impl_->wait(timeout, [&] {
        for (; !out && next < impl_->events.size(); ++next) {
            const Event& event = impl_->events[next];
            if ((name.empty() || event.name == name) && (!accept || accept(event.json))) {
                out = event;
            }
        }
        return out.has_value();
    }));
    return out;
}

std::size_t TestClient::event_mark() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->events.size();
}

std::vector<Event> TestClient::events(std::string_view name, std::size_t from) const
{
    const std::lock_guard hold(impl_->mutex);
    std::vector<Event> out;
    for (std::size_t i = from; i < impl_->events.size(); ++i) {
        if (name.empty() || impl_->events[i].name == name) {
            out.push_back(impl_->events[i]);
        }
    }
    return out;
}

namespace {

template <class T>
[[nodiscard]] std::vector<T> tail(const std::vector<T>& all, std::size_t from)
{
    return {all.begin() + static_cast<std::ptrdiff_t>(std::min(from, all.size())), all.end()};
}

template <class T, class Match>
[[nodiscard]] std::optional<T> last(const std::vector<T>& all, Match match)
{
    const auto found = std::find_if(all.rbegin(), all.rend(), match);
    return found == all.rend() ? std::nullopt : std::optional<T>(*found);
}

}  // namespace

std::size_t TestClient::frame_count(FrameType type) const
{
    const std::lock_guard hold(impl_->mutex);
    switch (type) {
        case FrameType::Spectrum: return impl_->spectrum.size();
        case FrameType::Sound: return impl_->sound.size();
        case FrameType::Passband: return impl_->passband.size();
        case FrameType::Image: return impl_->images.size();
        case FrameType::Json: return impl_->events.size() + impl_->replies.size();
    }
    return 0;
}

bool TestClient::wait_frames(FrameType type, std::size_t count, Millis timeout) const
{
    const auto deadline = Clock::now() + timeout;
    while (frame_count(type) < count) {
        if (closed() || Clock::now() > deadline) {
            return frame_count(type) >= count;
        }
        std::this_thread::sleep_for(Millis(2));
    }
    return true;
}

std::vector<Timed<SpectrumRow>> TestClient::spectrum_rows(std::size_t from) const
{
    const std::lock_guard hold(impl_->mutex);
    return tail(impl_->spectrum, from);
}

std::vector<Timed<SoundPacket>> TestClient::sound_packets(std::size_t from) const
{
    const std::lock_guard hold(impl_->mutex);
    return tail(impl_->sound, from);
}

std::vector<Timed<PassbandRow>> TestClient::passband_rows(std::size_t from) const
{
    const std::lock_guard hold(impl_->mutex);
    return tail(impl_->passband, from);
}

std::vector<Timed<ImageRows>> TestClient::image_rows(std::size_t from) const
{
    const std::lock_guard hold(impl_->mutex);
    return tail(impl_->images, from);
}

std::optional<Timed<SpectrumRow>> TestClient::latest_spectrum(std::uint8_t view) const
{
    const std::lock_guard hold(impl_->mutex);
    return last(impl_->spectrum, [&](const auto& row) { return row.value.view == view; });
}

std::optional<Timed<PassbandRow>> TestClient::latest_passband(std::uint32_t vrx) const
{
    const std::lock_guard hold(impl_->mutex);
    return last(impl_->passband, [&](const auto& row) { return row.value.vrx == vrx; });
}

std::vector<std::string> TestClient::faults() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->faults;
}

std::size_t TestClient::raw_size() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->raw.size();
}

bool TestClient::wait_raw(std::size_t size, Millis timeout) const
{
    return impl_->wait(timeout, [&] { return impl_->raw.size() >= size; });
}

Bytes TestClient::raw() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->raw;
}

void TestClient::answer_pings(bool on) { impl_->pings = on; }
void TestClient::pause(bool on) { impl_->paused = on; }

std::uint64_t TestClient::tcp_received() const
{
    DWORD version = 0;
    TCP_INFO_v0 info{};
    DWORD length = 0;
    if (WSAIoctl(impl_->socket.get(), SIO_TCP_INFO, &version, sizeof(version), &info, sizeof(info),
                 &length, nullptr, nullptr) != 0) {
        return 0;
    }
    return info.BytesIn;
}

bool TestClient::closed() const { return impl_->is_closed(); }

bool TestClient::wait_closed(Millis timeout) const
{
    return impl_->wait(timeout, [&] { return !impl_->ended.empty(); });
}

std::string TestClient::bye_reason() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->bye;
}

std::string TestClient::end() const
{
    const std::lock_guard hold(impl_->mutex);
    return impl_->ended;
}

void TestClient::close()
{
    if (!impl_->is_closed()) {
        {
            const std::lock_guard hold(impl_->ssl_mutex);
            ERR_clear_error();
            SSL_shutdown(impl_->ssl.get());
            ERR_clear_error();
        }
        static_cast<void>(impl_->pump(true));
    }
    impl_->finish("local");
    impl_->stop = true;
    if (impl_->receiver.joinable()) {
        impl_->receiver.join();
    }
    // Closing with bytes unread would send a reset, which can overtake the
    // close_notify. So the server gets a moment to finish.
    ::shutdown(impl_->socket.get(), SD_SEND);
    const auto deadline = Clock::now() + Millis(250);
    std::array<char, 4096> rest;
    while (wait_socket(impl_->socket.get(), POLLRDNORM, remaining_ms(deadline))) {
        if (recv(impl_->socket.get(), rest.data(), static_cast<int>(rest.size()), 0) <= 0) {
            break;
        }
    }
    impl_->socket.reset();
}

void TestClient::drop()
{
    impl_->finish("local");
    impl_->stop = true;
    if (impl_->receiver.joinable()) {
        impl_->receiver.join();
    }
    // A linger of zero is what makes closesocket send a reset.
    const linger none{1, 0};
    setsockopt(impl_->socket.get(), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&none),
               sizeof(none));
    impl_->socket.reset();
}

Status TestClient::record(const std::filesystem::path& path, Redact redact)
{
    const std::lock_guard hold(impl_->log_mutex);
    if (impl_->recording.is_open()) {
        return fail("this connection is already being recorded");
    }
    impl_->recording.open(path, std::ios::binary | std::ios::trunc);
    if (!impl_->recording) {
        return fail("could not write " + path.string());
    }
    impl_->redact = std::move(redact);
    for (const auto& entry : impl_->entries) {
        impl_->write_entry(entry);
    }
    return {};
}

Expected<std::unique_ptr<TestClient>> connect(const PairingUrl& url, Millis timeout,
                                              ConnectOptions options)
{
    options.pin = url.fingerprint;
    Error last("the pairing URL has no address");
    for (const auto& host : url.hosts) {
        auto client = TestClient::connect(host, url.port, timeout, options);
        if (client) {
            return client;
        }
        last = client.error();
    }
    return std::unexpected(last);
}

Expected<Bytes> send_without_tls(const std::string& address, std::uint16_t port, ByteView bytes,
                                 Millis timeout)
{
    const auto deadline = Clock::now() + timeout;
    auto socket = open_socket(address, port, deadline, 0);
    if (!socket) {
        return std::unexpected(socket.error());
    }
    Bytes out;
    while (Clock::now() < deadline) {
        if (!bytes.empty()) {
            const int sent = ::send(socket->get(), reinterpret_cast<const char*>(bytes.data()),
                                    static_cast<int>(std::min<std::size_t>(bytes.size(), 65536)), 0);
            if (sent > 0) {
                bytes = bytes.subspan(static_cast<std::size_t>(sent));
            } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
                bytes = {};  // closed on us; what it said first is still to read
            }
        }
        if (!wait_socket(socket->get(), POLLRDNORM, bytes.empty() ? remaining_ms(deadline) : 1)) {
            continue;
        }
        std::array<char, 4096> buffer;
        const int count = recv(socket->get(), buffer.data(), static_cast<int>(buffer.size()), 0);
        if (count > 0) {
            out.insert(out.end(), buffer.begin(), buffer.begin() + count);
        } else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
            return out;
        }
    }
    return fail("the server did not close the connection in time", ErrorCategory::TimedOut);
}

// ---- Sound --------------------------------------------------------------------------------

std::vector<float> Pcm::channel(int index) const
{
    std::vector<float> out;
    if (index < 0 || index >= channels) {
        return out;
    }
    out.reserve(samples.size() / static_cast<std::size_t>(channels));
    for (std::size_t i = static_cast<std::size_t>(index); i < samples.size();
         i += static_cast<std::size_t>(channels)) {
        out.push_back(samples[i]);
    }
    return out;
}

Expected<Pcm> decode_opus(std::span<const Timed<SoundPacket>> packets)
{
    constexpr int kPacketSamples = 960;
    constexpr int kLongestSamples = 5760;  // 120 ms, the most a packet can hold
    // A longer gap is the stream starting again, not loss to be covered up.
    constexpr std::uint32_t kLongestGap = 50;

    Pcm out;
    if (packets.empty()) {
        return out;
    }
    out.channels = packets.front().value.channels;
    int error = OPUS_OK;
    const Owned<::OpusDecoder> decoder(opus_decoder_create(48000, out.channels, &error));
    if (!decoder || error != OPUS_OK) {
        return fail(std::string("could not make an Opus decoder: ") + opus_strerror(error));
    }
    std::vector<float> pcm(static_cast<std::size_t>(kLongestSamples) *
                           static_cast<std::size_t>(out.channels));
    const auto decode = [&](const Bytes* packet) -> Status {
        const int count = opus_decode_float(
            decoder.get(), packet != nullptr ? packet->data() : nullptr,
            packet != nullptr ? static_cast<opus_int32>(packet->size()) : 0, pcm.data(),
            packet != nullptr ? kLongestSamples : kPacketSamples, 0);
        if (count < 0) {
            return fail(std::string("Opus could not decode a packet: ") + opus_strerror(count));
        }
        out.samples.insert(out.samples.end(), pcm.begin(),
                           pcm.begin() + static_cast<std::ptrdiff_t>(count) * out.channels);
        return {};
    };

    std::uint32_t expected = packets.front().value.sequence;
    for (const auto& packet : packets) {
        const std::uint32_t gap = packet.value.sequence - expected;
        if (gap <= kLongestGap) {
            for (std::uint32_t i = 0; i < gap; ++i) {
                if (auto done = decode(nullptr); !done) {
                    return std::unexpected(done.error());
                }
                ++out.lost;
            }
        }
        if (auto done = decode(&packet.value.opus); !done) {
            return std::unexpected(done.error());
        }
        expected = packet.value.sequence + 1;
    }
    return out;
}

double amplitude_at(std::span<const float> samples, double hz, double rate_hz)
{
    // Windowed, so a strong tone elsewhere does not leak into the answer.
    std::complex<double> sum = 0.0;
    double weight = 0.0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double window =
            0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * (static_cast<double>(i) + 0.5) /
                                  static_cast<double>(samples.size())));
        sum += samples[i] * window *
               std::polar(1.0, -2.0 * std::numbers::pi * hz * static_cast<double>(i) / rate_hz);
        weight += window;
    }
    return weight > 0.0 ? 2.0 * std::abs(sum) / weight : 0.0;
}

Tone measure_tone(std::span<const float> samples, double rate_hz)
{
    Tone out;
    if (samples.empty()) {
        return out;
    }
    double power = 0.0;
    for (const float s : samples) {
        power += static_cast<double>(s) * s;
    }
    out.rms = std::sqrt(power / static_cast<double>(samples.size()));
    if (out.rms == 0.0) {
        return out;
    }

    // Padded to a fixed length so a short piece still gets finely spaced bins.
    constexpr std::size_t kLength = 65536;
    const std::size_t used = std::min(samples.size(), kLength);
    const auto piece = samples.last(used);
    std::vector<std::complex<double>> x(kLength);
    for (std::size_t i = 0; i < used; ++i) {
        const double phase = 2.0 * std::numbers::pi * (static_cast<double>(i) + 0.5) /
                             static_cast<double>(used);
        x[i] = piece[i] * 0.5 * (1.0 - std::cos(phase));
    }
    for (std::size_t i = 1, j = 0; i < kLength; ++i) {
        std::size_t bit = kLength >> 1U;
        for (; (j & bit) != 0; bit >>= 1U) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(x[i], x[j]);
        }
    }
    for (std::size_t size = 2; size <= kLength; size <<= 1U) {
        for (std::size_t k = 0; k < size / 2; ++k) {
            const auto turn = std::polar(
                1.0, -2.0 * std::numbers::pi * static_cast<double>(k) / static_cast<double>(size));
            for (std::size_t i = k; i < kLength; i += size) {
                const auto even = x[i];
                const auto odd = x[i + size / 2] * turn;
                x[i] = even + odd;
                x[i + size / 2] = even - odd;
            }
        }
    }

    // From the bin the window's skirt of a constant offset no longer reaches.
    const std::size_t first = 3 * kLength / used + 1;
    std::size_t best = 0;
    double most = 0.0;
    for (std::size_t i = first; i + 1 < kLength / 2; ++i) {
        if (const double p = std::norm(x[i]); p > most) {
            most = p;
            best = i;
        }
    }
    if (best == 0) {
        return out;
    }
    // The peak of a parabola through the logarithms of the three bins around it.
    const auto level = [&](std::size_t i) { return std::log(std::norm(x[i]) + 1e-300); };
    const double below = level(best - 1);
    const double here = level(best);
    const double above = level(best + 1);
    const double bend = below - 2.0 * here + above;
    const double offset = bend == 0.0 ? 0.0 : std::clamp(0.5 * (below - above) / bend, -0.5, 0.5);
    out.hz = (static_cast<double>(best) + offset) * rate_hz / static_cast<double>(kLength);
    return out;
}

}  // namespace revenant::gateway::test
