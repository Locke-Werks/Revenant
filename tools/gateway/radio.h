// The gateway's hold on the engine: one lease, the source, and the receivers
// under ids of the gateway's own.
//
// THREADS. The engine's calls block, so they run on two threads of this
// object's: a lane that takes commands in order and answers within two seconds,
// and a slow one for what may take a minute, which holds up nothing on the lane.
// Everything about the source and the receivers belongs to the lane. The caller
// lives on the gateway's loop, and every callback reaches it through `post`.
//
// IDS. The engine cannot change a receiver's mode or width in place, and one
// that was restarted has none at all, so a receiver is made again under a new
// engine id. The id a client sees stays the same through both.
//
// THE RECEIVERS OUTLIVE THE CONNECTION. What was open is kept until release(),
// and put back when an engine comes back, or when another paired client takes
// over.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "audio/audio_ring.h"
#include "core/rpc/client.h"
#include "tools/gateway/devices.h"
#include "tools/gateway/events.h"
#include "tools/gateway/part.h"
#include "tools/gateway/wire.h"
#include "tools/gateway/base/engine_link.h"

namespace revenant::gateway {

using Post = std::function<void(std::function<void()>)>;
using ClientPtr = std::unique_ptr<rpc::Client>;

struct RadioConfig {
    // A connection holding the lease, under this holder text. May wait for an
    // engine to start.
    std::function<Expected<ClientPtr>(rpc::LoginMode mode, const std::string& holder)> connect;
    // One that only looks, and fails at once when no engine runs.
    std::function<Expected<ClientPtr>()> observe;
    // Whether the engine running was started by this gateway, and ending it so
    // that the link starts it again.
    std::function<bool()> owns_engine;
    std::function<void()> restart_engine;
    // EngineLink's. May be empty, which is an engine nobody here can end.
    std::function<void(bool connected)> attend;
    std::function<void(std::string holder, std::function<void(base::EngineEnd)> done)> end_engine;
    // Whether an engine started from now on makes 96 kHz audio: the client's own
    // choice, or nothing for the desktop's at that moment. The engine that runs
    // is left alone. May be empty.
    std::function<void(std::optional<bool> own)> choose_high_rate_audio;
    // What the engine running was started with, when this gateway started it.
    std::function<std::optional<bool>()> high_rate_audio;
    // What to open on an engine with nothing open when no radio has been used
    // yet: the desktop's last. Empty for nothing.
    std::function<std::string()> first_source;
};

using Reply = std::function<void(Answer<Outcome>)>;

// Called on the loop.
class RadioEvents {
public:
    virtual ~RadioEvents() = default;

    // The lease is held. Everything the source and receivers are follows.
    virtual void on_held() = 0;
    // The claim was refused: somebody else has it.
    virtual void on_in_use(const std::string& holder, const std::string& since) = 0;
    // It was held and somebody took it.
    virtual void on_lost(const std::string& holder) = 0;
    // No engine, or the one there was went away.
    virtual void on_down(const std::string& detail) = 0;
    // Who holds the engine, asked with look(). Held by nobody when none runs.
    virtual void on_seen(const rpc::LeaseStatus& lease) = 0;

    virtual void on_source(const SourceState& source, const EngineSummary& engine) = 0;
    // Every receiver, whenever one of them changes. `mix` is not filled in.
    virtual void on_receivers(const std::vector<Receiver>& receivers) = 0;
    // Sent after the reply of the command that caused it.
    virtual void on_removed(std::uint32_t vrx, std::int64_t hz, std::string_view cause,
                            const std::string& reason) = 0;
    // Everything the session has to say about itself has been told.
    virtual void on_ready() = 0;
    // Bench::tell, untell, say and image.
    virtual void on_told(const std::string& key, const std::string& whole,
                         const std::optional<std::string>& change) = 0;
    virtual void on_untold(const std::string& key) = 0;
    virtual void on_said(const std::string& event) = 0;
    virtual void on_image(const ImageRows& rows) = 0;
    virtual void on_decoder_fault(std::uint32_t vrx, const std::string& decoder,
                                  const std::string& fault) = 0;
    // An empty fault is a recovery.
    virtual void on_sound_fault(std::uint32_t vrx, const std::string& fault) = 0;

    virtual void on_meter(const std::vector<MeterItem>& items) = 0;
    // frames_dropped: source_stats_event()'s.
    virtual void on_stats(const rpc::SourceStats& stats, bool spur,
                          std::optional<std::uint64_t> frames_dropped) = 0;
    // now_index is the sample the source was at when the list was made.
    virtual void on_detections(const Expected<rpc::DetectionList>& list,
                               std::uint64_t now_index) = 0;
    virtual void on_frame(const std::shared_ptr<const rpc::SpectrumFrame>& frame,
                          std::int64_t source_center_hz) = 0;
    virtual void on_passband(std::uint32_t vrx,
                             const std::shared_ptr<const rpc::PassbandFrame>& frame,
                             std::int64_t source_center_hz) = 0;
};

class Radio {
public:
    // Nothing is called on `events` after the destructor returns, as long as
    // `post` drops what is still waiting.
    Radio(RadioConfig config, Post post, RadioEvents& events, Parts parts, DeviceStore& devices,
          DesktopReaders desktop);
    ~Radio();
    // Ends the threads. Nothing given to them afterwards is done.
    void join();
    Radio(const Radio&) = delete;
    Radio& operator=(const Radio&) = delete;

    // Asks for the engine. `keep` puts back the receivers there were; without
    // it they are forgotten first. Answers with on_held, on_in_use or on_down.
    // `device` is the paired client it is for.
    void claim(rpc::LoginMode mode, std::string holder, std::string device, bool keep);
    // Gives it up and forgets the receivers.
    void release();
    void look();

    // The command with this name, its own or a part's. Null when there is none.
    [[nodiscard]] const Operation* operation(std::string_view op) const;

    // One of the radio, receiver and parts' commands, already checked by
    // check_args().
    // Replies once, on the loop. A tune that is still waiting when the next one
    // for its receiver comes takes the newer frequency and both are answered
    // with it; setCenter the same. One not begun when the claim it was given
    // under ends is refused, and so is one past kMostWaiting.
    void command(base::Command command, Reply reply);
    void list_sources(
        std::function<void(Answer<std::vector<rpc::SourceDescriptor>>)> reply);
    // Refused unless the gateway started the engine. The reply says the engine
    // was ended; on_down and on_held follow.
    void restart_engine(Reply reply);
    // Ends the engine for the client that had it under this holder text and has
    // just given it up. Not a task of the lane or the slow thread, which may be
    // waiting for that very engine. A claim made after this gets a new one.
    void end_engine(std::string holder, std::function<void(const base::EngineEnd&)> reply);
    // Whether the client that has the radio is connected.
    void attend(bool connected);
    // RadioConfig's, any time.
    void choose_high_rate_audio(std::optional<bool> own);
    [[nodiscard]] std::optional<bool> high_rate_audio() const;
    // JSON lists.
    struct StreamStats {
        std::string audio = "[]";
        std::string decoders = "[]";
    };
    void stream_stats(std::function<void(Answer<StreamStats>)> reply);

    // Bench::images_waiting().
    void set_images_waiting(std::size_t bytes);

    // What the client in the foreground wants to see, taken up by the next
    // tick.
    struct Interest {
        bool spectrum = false;
        bool meter = false;
        bool detections = false;
        std::uint32_t lead = 0;
        friend bool operator==(const Interest&, const Interest&) = default;
    };
    void set_interest(const Interest& interest);

    // The receivers to hear and where their sound goes. All of them, or none.
    using Rings = std::map<std::uint32_t, std::shared_ptr<ui::AudioRing>>;
    void set_sound(Rings rings);

    struct PassbandWish {
        bool raw = false;
        bool audio = false;
        bool symbols = false;
        friend bool operator==(const PassbandWish&, const PassbandWish&) = default;
    };
    using PassbandWishes = std::map<std::uint32_t, PassbandWish>;
    void set_passbands(PassbandWishes wishes);

    // Ten times a second. One still running is not joined by another.
    void tick();

    // For EngineLinkConfig::reopen, on whichever thread is in `connect`: opens
    // the radio last used on an engine that has just been started.
    void reopen(rpc::Client& client);

    // The address that opens this radio as it is now, not as it was opened.
    [[nodiscard]] static std::string address_of(const SourceState& source);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// "in use: <holder> since <time>", in whatever words are around it.
struct InUse {
    std::string holder;
    std::string since;
};
[[nodiscard]] std::optional<InUse> parse_in_use(std::string_view message);

// Nothing when a client may open this. Files and captures are refused: they are
// paths on this computer, and no folder has been allowed for them.
[[nodiscard]] std::optional<Refusal> check_source_uri(std::string_view uri);

}  // namespace revenant::gateway
