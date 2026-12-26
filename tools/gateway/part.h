// One group of features of the gateway: its commands, its events and the work
// behind them. tools/gateway/parts/ has them and make_parts() lists them.
//
// A part is called on the radio's lane, the one thread that talks to the
// engine, and on no other. So it needs no locks, and anything it asks of the
// engine holds up every other command: it keeps to the deadline that is set
// around each call, and gives what takes longer to a Job.
//
// A part goes on working while its client's screen is off or its connection is
// lost, for as long as the client keeps the radio. That is why it says what
// changed through Bench::tell(), which remembers it for a client that comes
// back, instead of sending it.

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/client.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"
#include "tools/gateway/frames.h"
#include "tools/gateway/wire.h"
#include "tools/webgate/desktop_settings.h"
#include "tools/webgate/display_sync.h"

namespace revenant::gateway {

// What a command came to. One of: a receiver; a new centre and the receivers
// that went with the old one; or JSON.
struct Outcome {
    std::optional<Receiver> receiver;
    std::optional<std::int64_t> granted_hz;
    std::vector<Receiver> removed;
    std::string json = "{}";
};

// What a client adds to an address in openSource, for a recording whose file
// does not state it.
struct StatedValues {
    std::optional<std::int64_t> center_hz;
    std::optional<std::int64_t> rate;
    std::string format;

    [[nodiscard]] bool any() const { return center_hz || rate || !format.empty(); }
};

// What the desktop has set, read and never written. An empty reader is a
// desktop that has set nothing, which is what the tests give.
struct DesktopReaders {
    webgate::DisplayValueReader display;
    webgate::DisplayValueReader audio;
    webgate::DesktopValueReader settings;
};

// What the lane offers a part.
class Bench {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~Bench() = default;

    // The connection to the engine. Not null inside run(), started(), tick()
    // and the calls that bring something from the engine; null in reset().
    // Never kept: it is another one after a restart.
    [[nodiscard]] virtual rpc::Client* client() = 0;
    [[nodiscard]] virtual const SourceState& radio() const = 0;

    // ---- Receivers, by the client's number. The engine's own number changes
    // under a receiver whose mode or filter does.
    struct Placed {
        std::uint64_t engine = 0;
        const Receiver* receiver = nullptr;  // until the next change
    };
    [[nodiscard]] virtual std::vector<Placed> all() const = 0;
    [[nodiscard]] virtual std::optional<Placed> receiver(std::uint32_t vrx) const = 0;
    [[nodiscard]] virtual std::optional<std::uint32_t> vrx_of(std::uint64_t engine) const = 0;
    // Changes what `edit` changes, in place where the engine can and by putting
    // another receiver in its stead where it cannot. Same vrx either way.
    [[nodiscard]] virtual Answer<Receiver> change(
        std::uint32_t vrx, const std::function<void(rpc::VrxParams&)>& edit) = 0;
    // One more receiver, the client's own. params.center is ignored; hz is absolute.
    [[nodiscard]] virtual Answer<Receiver> open(rpc::VrxParams params, std::int64_t hz) = 0;
    // cause is `callEnded` or `engine`.
    virtual Status close(std::uint32_t vrx, std::string_view cause, std::string reason) = 0;
    // The fields of a receiver that the gateway itself keeps: aft, auto_filter,
    // decoders. Sends `vrx` when they differ.
    virtual void mark(std::uint32_t vrx, const std::function<void(Receiver&)>& edit) = 0;
    // Asks the engine how a receiver stands, after a change made past change().
    virtual void refresh(std::uint32_t vrx) = 0;
    // The same for the source.
    virtual void refresh_source() = 0;
    // What the engine does not report, so that what it was last told is known:
    // `spur` in sourceStats and `loop` in source.
    virtual void remember(std::optional<bool> spur, std::optional<bool> loop) = 0;
    // Tracks below these are left out of what the client is sent. The parts get
    // them all.
    virtual void show_detections(double min_confidence, double min_margin) = 0;

    // ---- What a part wants from the engine for a receiver, for as long as it
    // says so and the receiver is there, through a change of its mode too. `who`
    // is the part's name; the same thing wanted by two parts is asked for once
    // and brought to every part.
    virtual void want_passband(std::string_view who, std::uint32_t vrx, bool on) = 0;
    // The refusal when the engine has no such decoder or the receiver does not
    // suit it. One that ends by itself is reported to decoder_ended() and tried
    // again only when the receiver changes or it is wanted anew.
    virtual Status want_decoder(std::string_view who, std::uint32_t vrx, const std::string& decoder,
                                bool on) = 0;
    // For a part that subscribes to a decoder itself, which only one on the whole
    // band is for: what it gives the engine, so that the messages come through
    // decoded() and the rest like any other's, with 0 for the receiver.
    struct Feed {
        rpc::Client::DecodedCallback message;
        rpc::Client::DecodedEndedCallback ended;
        rpc::Client::DecodedImageCallback image;
    };
    [[nodiscard]] virtual Feed wideband_feed(const std::string& decoder) = 0;
    // Brings a transcript to every part's transcript().
    virtual void pass_transcript(const rpc::Transcript& transcript) = 0;
    // The decoders `who` wants for a receiver.
    [[nodiscard]] virtual std::vector<std::string> wanted_decoders(std::string_view who,
                                                                   std::uint32_t vrx) const = 0;

    // ---- To the client
    // A state: `event` is the whole of it, sent if it is not what the client was
    // last told under this key, and again to a client that opens a connection.
    // `change` is what to send instead to a client that has the last one.
    virtual void tell(std::string_view key, std::string event,
                      std::optional<std::string> change = {}) = 0;
    // The state is no more, and nothing is sent about it.
    virtual void untell(std::string_view key) = 0;
    // Something that happened: sent once, and to nobody when no client is
    // connected.
    virtual void say(std::string event) = 0;
    // Rows of a picture, under the same rule, and none while the client is in
    // the background.
    virtual void image(ImageRows rows) = 0;
    // Bytes of image rows the client had not taken a moment ago.
    [[nodiscard]] virtual std::size_t images_waiting() const = 0;

    // ---- Time
    // Runs a task on the lane, from any thread, unless this session has ended
    // by then. Taken anew in each started(), and never called later than the
    // Bench is there.
    using Later = std::function<void(std::function<void()>)>;
    [[nodiscard]] virtual Later later() = 0;

    // ---- What is kept for this client beside its key, JSON values by name.
    // The name starts with the part's own and a colon. On disk before keep()
    // returns.
    [[nodiscard]] virtual std::optional<std::string> kept(std::string_view name) const = 0;
    virtual Status keep(std::string_view name, std::optional<std::string> json) = 0;
    [[nodiscard]] virtual const DesktopReaders& desktop() const = 0;
};

class Part {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~Part() = default;

    // Also what `who` is.
    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual std::span<const Operation> operations() const = 0;

    // One of operations() that is not slow, its arguments already checked.
    [[nodiscard]] virtual Answer<Outcome> run(const webgate::Command&, Bench&)
    {
        return refuse(code::kUnknownOp, "This gateway does not know that command.");
    }

    // One that is slow. begin() is on the lane; `work` on a thread for slow
    // calls, with a connection of its own in the same lease; `after` on the lane
    // again, if the session is still the same. A job may work a minute and must
    // touch nothing of the part.
    struct Job {
        std::function<Answer<std::string>(rpc::Client&)> work;
        // Empty: what `work` returned is the reply.
        std::function<Answer<Outcome>(Answer<std::string>, Bench&)> after;
    };
    [[nodiscard]] virtual Answer<Job> begin(const webgate::Command&, Bench&)
    {
        return refuse(code::kUnknownOp, "This gateway does not know that command.");
    }

    // A client has the radio and the engine is there, with the receivers that
    // could be put back. Again after an engine restart, and after a takeover by
    // another paired client. State events are told from here.
    virtual void started(Bench&) {}
    // The client gives the radio up, or loses it to another paired one, and the
    // engine is still there: undo what would go on without it.
    virtual void leaving(Bench&) {}
    // The engine is gone, and every subscription with it. The client may be back.
    virtual void stopped() {}
    // Another client's turn begins, or nobody's: forget what this one chose.
    // Follows stopped(). What is in kept() stays.
    virtual void reset() {}

    // About ten times a second while there is an engine.
    virtual void tick(Bench&, Clock::time_point) {}
    // Another source, centre or rate, or it opened or closed.
    virtual void source_changed(Bench&) {}
    // A receiver came or changed.
    virtual void receivers_changed(Bench&) {}
    virtual void receiver_gone(Bench&, std::uint32_t /*vrx*/, std::string_view /*cause*/) {}
    // The client's own command, or another part's, has been carried out.
    virtual void commanded(Bench&, const webgate::Command&, const Outcome&) {}

    // openSource with an address that names no radio. Nothing when this part does
    // not know such addresses either; else what to give the engine, or why not.
    [[nodiscard]] virtual std::optional<Answer<std::string>> source_address(
        Bench&, const std::string& /*uri*/, const StatedValues& /*stated*/)
    {
        return std::nullopt;
    }

    // Every detection in the whole band twice a second while a part wants them,
    // whether or not the client is looking. now_index is the sample the source
    // was at.
    [[nodiscard]] virtual bool wants_detections() const { return false; }
    virtual void detections(Bench&, const rpc::DetectionList&, std::uint64_t /*now_index*/) {}
    // Newest only. source_center_hz is what the frame's bins are counted from.
    virtual void passband(Bench&, std::uint32_t /*vrx*/, const rpc::PassbandFrame&,
                          std::int64_t /*source_center_hz*/)
    {
    }
    // From a decoder any part wants. message.dropped_before includes what the
    // gateway itself had to drop.
    virtual void decoded(Bench&, std::uint32_t /*vrx*/, const rpc::DecodedMessage&,
                         std::int64_t /*arrived_unix_ns*/)
    {
    }
    virtual void decoded_image(Bench&, std::uint32_t /*vrx*/, const rpc::DecodedImageEvent&) {}
    virtual void decoder_ended(Bench&, std::uint32_t /*vrx*/, const std::string& /*decoder*/,
                               const std::string& /*reason*/)
    {
    }
    // vrx is 0 when the receiver has gone since.
    virtual void transcript(Bench&, std::uint32_t /*vrx*/, const rpc::Transcript&) {}
};

using Parts = std::vector<std::unique_ptr<Part>>;

}  // namespace revenant::gateway
