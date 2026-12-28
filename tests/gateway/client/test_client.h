// A paired client for the tests: the other end of docs/gateway-protocol.md, on
// plain Winsock and OpenSSL and none of the gateway's own networking, so that a
// fault in tls.cpp cannot cancel itself out.
//
// Synchronous. Calls block up to the time they are given; a thread of the
// client's own receives, answers `ping`, and keeps everything that arrived with
// the time it came. All of it may be called from any one thread at a time.

#pragma once

#include <capnp/compat/json.h>
#include <capnp/message.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "tools/gateway/crypto.h"
#include "tools/gateway/frames.h"

namespace revenant::gateway::test {

using Clock = std::chrono::steady_clock;
using Millis = std::chrono::milliseconds;

// ---- JSON ----------------------------------------------------------------------

// A JSON value and the storage it lives in. A copy shares the storage. Reading
// something that is not there, or is of another kind, gives the fallback.
class Json {
public:
    Json() = default;  // missing
    [[nodiscard]] static Expected<Json> parse(std::string_view text);

    // By a path of member names and array indices: get("items.0.vrx"). A member
    // whose own name has a dot in it cannot be reached this way.
    [[nodiscard]] Json get(std::string_view path) const;
    [[nodiscard]] bool has(std::string_view path) const { return get(path).exists(); }

    [[nodiscard]] bool exists() const { return message_ != nullptr; }
    [[nodiscard]] bool is_null() const { return is(capnp::JsonValue::NULL_); }
    [[nodiscard]] bool is_number() const { return is(capnp::JsonValue::NUMBER); }
    [[nodiscard]] bool is_string() const { return is(capnp::JsonValue::STRING); }
    [[nodiscard]] bool is_boolean() const { return is(capnp::JsonValue::BOOLEAN); }
    [[nodiscard]] bool is_array() const { return is(capnp::JsonValue::ARRAY); }
    [[nodiscard]] bool is_object() const { return is(capnp::JsonValue::OBJECT); }

    [[nodiscard]] double number(double fallback = std::numeric_limits<double>::quiet_NaN()) const;
    [[nodiscard]] std::string string(std::string_view fallback = {}) const;
    [[nodiscard]] bool boolean(bool fallback = false) const;
    // A whole number, written as a number or, as the protocol does for the
    // large ones, as a decimal string.
    [[nodiscard]] std::optional<std::int64_t> integer() const;

    // Elements of an array or members of an object, 0 for anything else.
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] Json at(std::size_t index) const;
    [[nodiscard]] std::vector<Json> items() const;
    [[nodiscard]] std::vector<std::string> keys() const;

    // As capnp writes it, for a failure message.
    [[nodiscard]] std::string text() const;

private:
    using Storage = std::shared_ptr<capnp::MallocMessageBuilder>;
    Json(Storage message, capnp::JsonValue::Reader value)
        : message_(std::move(message)), value_(value) {}
    [[nodiscard]] bool is(capnp::JsonValue::Which kind) const
    {
        return exists() && value_.which() == kind;
    }

    Storage message_;
    capnp::JsonValue::Reader value_;
};

// ---- What arrives ------------------------------------------------------------------

struct Reply {
    bool ok = false;
    Json result;          // when ok
    std::string code;     // when not; "" when no reply came at all
    std::string message;  // when not
    Json error;           // the whole error object, for `version`'s v and min
};

struct Event {
    std::size_t index = 0;  // its place among all events of the connection
    Clock::time_point at;
    std::string name;
    Json json;
};

struct Hello {
    int v = 0;
    int min = 0;
    Bytes nonce;
};

template <class T>
struct Timed {
    Clock::time_point at;
    T value;
};

struct PairingUrl {
    int version = 0;
    std::vector<std::string> hosts;
    std::uint16_t port = 0;
    Digest fingerprint{};
    std::string code;  // as written, which is how `pair` sends it
};
// revenant://pair?v=1&h=...&p=...&f=...&c=... Strict: every part has to be there
// and well formed. A parameter it does not know is ignored.
[[nodiscard]] Expected<PairingUrl> parse_pairing_url(std::string_view url);

// ---- Recording ---------------------------------------------------------------------

// Asked about every string in every recorded message, at any depth, by its path:
// the op or event, then the members, as in "pair.args.code", "auth.result.resume"
// and "hello.nonce". A reply goes by the op it answers, and an element of an
// array by the array. A value given back is written in its place.
using Redact = std::function<std::optional<std::string>(std::string_view path,
                                                        std::string_view value)>;

// Replaces what hello, pair and auth say that identifies a client or lets it in:
// code, key, sig, nonce, resume, device, computer and name, each by the
// member's name in angle brackets. The addresses in `hosts` stay.
[[nodiscard]] std::optional<std::string> redact_opening(std::string_view path,
                                                        std::string_view value);

// ---- The client ----------------------------------------------------------------------

struct ConnectOptions {
    // Refuse a server whose certificate has another fingerprint, before
    // anything is sent to it.
    std::optional<Digest> pin;
    // Collect the bytes inside TLS as they come, for a server that does not
    // speak frames.
    bool raw = false;
    // Offer TLS 1.2 and nothing newer, which the gateway has to refuse.
    bool tls12_only = false;
    bool answer_pings = true;
    // Begin as after pause(true).
    bool paused = false;
    // SO_RCVBUF, set before connecting so the window follows it. 0 leaves
    // Windows to size it.
    int receive_buffer = 0;
    // The address to come from, such as 127.0.0.2. Empty leaves it to Windows.
    std::string from;
};

// What to get wrong on purpose while opening. An empty one is honest.
struct Forgery {
    std::optional<Bytes> nonce;        // signed in place of hello's
    std::optional<Digest> fingerprint;  // signed in place of the certificate's
    std::optional<std::string> purpose;
    std::optional<Bytes> signature;  // sent in place of any
    int version = 1;
};

class TestClient {
public:
    [[nodiscard]] static Expected<std::unique_ptr<TestClient>> connect(
        const std::string& address, std::uint16_t port, Millis timeout,
        const ConnectOptions& options = {});
    ~TestClient();
    TestClient(const TestClient&) = delete;
    TestClient& operator=(const TestClient&) = delete;

    [[nodiscard]] const Digest& fingerprint() const;
    [[nodiscard]] std::string tls_version() const;
    // Session tickets the server has sent, which the gateway never does.
    [[nodiscard]] int tickets() const;
    [[nodiscard]] Clock::time_point started() const;

    // ---- Opening

    [[nodiscard]] std::optional<Hello> hello(Millis timeout = Millis(5000));
    // Both wait for hello first and sign with the key. The reply's `result` has
    // `device` and `resume` for the next connection.
    [[nodiscard]] Reply pair(const PairingUrl& url, std::string_view name, const SigningKey& key,
                             const Forgery& forgery = {}, Millis timeout = Millis(5000));
    [[nodiscard]] Reply pair(std::string_view url, std::string_view name, const SigningKey& key,
                             const Forgery& forgery = {}, Millis timeout = Millis(5000));
    [[nodiscard]] Reply auth(std::string_view device, const SigningKey& key,
                             std::string_view resume = {}, const Forgery& forgery = {},
                             Millis timeout = Millis(5000));

    // ---- Commands

    [[nodiscard]] Reply call(std::string_view op, std::string_view args_json = "{}",
                             Millis timeout = Millis(5000));
    // The id to give wait_reply().
    std::uint64_t send_command(std::string_view op, std::string_view args_json = "{}");
    // Nothing when none came in time or the connection closed without one.
    [[nodiscard]] std::optional<Reply> wait_reply(std::uint64_t id, Millis timeout = Millis(5000));

    // ---- Anything at all. False once the connection cannot carry it.

    bool send_raw(ByteView bytes);  // inside TLS, with no frame around it
    bool send_raw(std::string_view bytes);
    bool send_frame(std::uint8_t type, ByteView body);
    bool send_json(std::string_view json);
    // A TLS key update that asks the server for one back.
    bool request_key_update();

    // ---- Events

    // The first event from place `from` on with this name that the predicate
    // accepts. An empty name matches any, an empty predicate accepts all.
    [[nodiscard]] std::optional<Event> wait_event(
        std::string_view name, const std::function<bool(const Json&)>& accept = {},
        Millis timeout = Millis(5000), std::size_t from = 0);
    // Where the next event will go. Taken before a command, it lets wait_event
    // see only what the command caused.
    [[nodiscard]] std::size_t event_mark() const;
    [[nodiscard]] std::vector<Event> events(std::string_view name = {}, std::size_t from = 0) const;

    // ---- Binary frames, oldest first

    [[nodiscard]] std::size_t frame_count(FrameType type) const;
    // Until `count` frames of this type have come in all.
    [[nodiscard]] bool wait_frames(FrameType type, std::size_t count,
                                   Millis timeout = Millis(5000)) const;
    [[nodiscard]] std::vector<Timed<SpectrumRow>> spectrum_rows(std::size_t from = 0) const;
    [[nodiscard]] std::vector<Timed<SoundPacket>> sound_packets(std::size_t from = 0) const;
    [[nodiscard]] std::vector<Timed<PassbandRow>> passband_rows(std::size_t from = 0) const;
    [[nodiscard]] std::vector<Timed<ImageRows>> image_rows(std::size_t from = 0) const;
    [[nodiscard]] std::optional<Timed<SpectrumRow>> latest_spectrum(std::uint8_t view = 0) const;
    [[nodiscard]] std::optional<Timed<PassbandRow>> latest_passband(std::uint32_t vrx) const;
    // Everything received that broke the protocol: JSON that does not parse, a
    // frame that does not decode or is too long. A good run leaves it empty.
    [[nodiscard]] std::vector<std::string> faults() const;

    // ---- With ConnectOptions::raw

    [[nodiscard]] std::size_t raw_size() const;
    [[nodiscard]] bool wait_raw(std::size_t size, Millis timeout = Millis(5000)) const;
    [[nodiscard]] Bytes raw() const;

    // ---- The connection

    void answer_pings(bool on);
    // Stops taking bytes from the socket, as a client that hangs does.
    void pause(bool on);
    // Bytes this end's TCP has received in all, the TLS around them included and
    // whether or not anybody has read them. What a server has sent beyond this is
    // still its own to hold. 0 when Windows cannot say.
    [[nodiscard]] std::uint64_t tcp_received() const;

    [[nodiscard]] bool closed() const;
    [[nodiscard]] bool wait_closed(Millis timeout = Millis(5000)) const;
    // The reason of the `bye` that came, empty when none did.
    [[nodiscard]] std::string bye_reason() const;
    // How it ended: "close_notify", "eof" for an end without one, "local", or
    // what went wrong. Empty while it is open.
    [[nodiscard]] std::string end() const;

    void close();  // close_notify, then the socket
    void drop();   // a reset, as from a client that crashed

    // Writes the exchange as JSON lines, from the first message on however late
    // this is called:
    //   {"t":ms,"from":"client"|"gateway","type":0,"json":{...}}
    //   {"t":ms,"from":"gateway","type":n,"bytes":length of the body}
    // JSON that does not parse is written as its length too. Without a hook of
    // the caller's own the secrets of the opening are replaced; call before the
    // connection carries anything the hook has to see.
    [[nodiscard]] Status record(const std::filesystem::path& path, Redact redact = redact_opening);

private:
    struct Impl;
    explicit TestClient(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Tries every address in the URL and pins its fingerprint.
[[nodiscard]] Expected<std::unique_ptr<TestClient>> connect(const PairingUrl& url, Millis timeout,
                                                            ConnectOptions options = {});

// Sends bytes on a bare TCP connection, without TLS, and gives back what came
// before the server closed it. An error when it cannot connect or the server
// has not closed in time.
[[nodiscard]] Expected<Bytes> send_without_tls(const std::string& address, std::uint16_t port,
                                               ByteView bytes, Millis timeout);

// ---- Sound -----------------------------------------------------------------------------

struct Pcm {
    int channels = 1;
    std::vector<float> samples;  // interleaved, 48 kHz
    std::size_t lost = 0;        // packets missing by their sequence, filled in by Opus

    [[nodiscard]] std::vector<float> channel(int index) const;
};

// In the order given, as one stream. The channel count is the first packet's.
[[nodiscard]] Expected<Pcm> decode_opus(std::span<const Timed<SoundPacket>> packets);

struct Tone {
    double hz = 0.0;  // the strongest component, 0 for silence
    double rms = 0.0;  // of everything, 1 being a full scale square wave
};
// Of one channel. The frequency comes from the last 1.4 s at 48 kHz, or all of a
// shorter piece, and is good to a small part of a hertz for a steady tone.
[[nodiscard]] Tone measure_tone(std::span<const float> samples, double rate_hz = 48000.0);
// The amplitude of one frequency among whatever else there is, which is how far
// one channel is kept out of the other.
[[nodiscard]] double amplitude_at(std::span<const float> samples, double hz,
                                  double rate_hz = 48000.0);

}  // namespace revenant::gateway::test
