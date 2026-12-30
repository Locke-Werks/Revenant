// The clients that are connected, which of them has the radio, and what each one
// has asked to see and hear.
//
// ONE HAS THE RADIO. The engine lets one program in at a time, so this gateway
// lets one client in at a time. Opening a connection asks for the radio and never
// takes it from anybody; `takeOver` does. A client whose connection drops keeps
// it for a while, so a phone that changes from Wi-Fi to ZeroTier goes on where
// it was. When another paired client takes over, the receivers pass to it.
//
// THE ENGINE GOES WITH THE CLIENT. One that sends `exit`, or stays away until its
// time is up, has the engine ended, if this gateway started it and nobody else
// has claimed it. While the client is away an engine that ends stays down, and
// the client that comes back asks for it again.
//
// THREADS. Everything here is called on the gateway's loop. Radio brings the
// engine's answers there.

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "tools/gateway/devices.h"
#include "tools/gateway/opening.h"
#include "tools/gateway/out_queue.h"
#include "tools/gateway/pictures.h"
#include "tools/gateway/radio.h"
#include "tools/gateway/sound.h"
#include "tools/gateway/base/desktop_settings.h"
#include "tools/gateway/base/display_sync.h"
#include "tools/gateway/base/engine_link.h"
#include "tools/gateway/base/voice_gain.h"

namespace revenant::gateway {

struct HubTiming {
    std::chrono::milliseconds linger{30'000};
    std::chrono::milliseconds linger_with_sound{60'000};
    // For a client whose app has ended, as far as can be told: at most the
    // above. Seat::app_ended says when that is.
    std::chrono::milliseconds linger_ended{10'000};
    std::chrono::milliseconds ping{15'000};
    // After `foreground` turns on, when nothing has been heard since.
    std::chrono::milliseconds early_ping{5'000};
    std::chrono::milliseconds silent{45'000};
    // Something waits for the client and it has taken nothing. Long enough for
    // the largest message on a poor connection.
    std::chrono::milliseconds stalled{120'000};
    std::chrono::milliseconds fast_reply{2'500};
    std::chrono::milliseconds slow_reply{60'000};
};

// One authenticated connection, as the hub sees it.
class Line {
public:
    virtual ~Line() = default;
    // Something was put in the queue.
    virtual void wake() = 0;
    // Send what waits, then `bye` with this reason, then close. The hub has let
    // go of the line when it calls this.
    virtual void finish(std::string_view reason) = 0;

    OutQueue queue;
};
using LineId = std::uint64_t;

class Hub final : private RadioEvents {
public:
    using Clock = std::chrono::steady_clock;

    Hub(RadioConfig radio, HubTiming timing, DeviceStore& devices, DesktopReaders desktop,
        Post post, Parts parts = {});
    ~Hub() override;
    Hub(const Hub&) = delete;
    Hub& operator=(const Hub&) = delete;

    // A client has authenticated. Queues the reply, which `reply` holds all of
    // but the session's part, and then the state. The line stays the caller's,
    // who calls detach() before it goes, unless the hub has finished it.
    LineId attach(const Opened& opened, OpenedReply reply, Line& line);
    // `cut` is TlsStream::cut_by_peer().
    void detach(LineId id, bool cut = false);
    // One message from the client. False when it cannot be answered and the
    // connection has to close.
    [[nodiscard]] bool message(LineId id, std::string_view json);
    // The client gave a sign of life.
    void heard(LineId id);

    // Moves everything that goes by the clock. Returns when to call it again.
    std::chrono::milliseconds tick(Clock::time_point now);

    // The engine link's state, brought to the loop.
    void on_link(base::LinkState state, const std::string& detail);
    // A device that is no longer paired.
    void revoked(const std::string& device);
    // One the desktop gave another name.
    void renamed(const std::string& device, const std::string& name);
    // Says goodbye to everybody, and to whoever still comes.
    void stop();
    // Ends the radio's threads. They may be inside the engine link and call
    // reopen() from there, so this comes before the hub is destroyed.
    void join() { radio_.join(); }

    [[nodiscard]] bool connected(const std::string& device) const;
    [[nodiscard]] bool controlling(const std::string& device) const;
    // Whoever has the radio, the desktop included. Nothing when nobody does.
    [[nodiscard]] std::optional<std::string> holder_name() const;
    // Whether somebody is looking at holder_name(), which then is asked for even
    // with no client connected.
    void watch(bool on) { watched_ = on; }
    // Called when one of the three above changes.
    void on_change(std::function<void()> callback) { changed_ = std::move(callback); }

    // For EngineLinkConfig::reopen.
    void reopen(rpc::Client& client) { radio_.reopen(client); }

private:
    using Respond = std::function<void(Answer<std::string>)>;

    struct Sound {
        bool on = false;
        bool stereo = false;
        std::uint32_t lead = 0;
        // Only while somebody is there to hear it.
        std::unique_ptr<SoundStream> stream;
        Radio::Rings rings;
        // The next packet's, for the stream made after an engine went away.
        std::uint32_t sequence = 0;
        Clock::time_point due{};

        void stop()
        {
            stream.reset();
            rings.clear();
        }
    };

    // What one device has asked for. Kept through a lost connection.
    struct Seat {
        std::string device;
        std::string name;
        std::string resume;
        Line* line = nullptr;
        LineId id = 0;
        bool foreground = true;
        Views views;
        RowRate rate;
        Sound sound;
        Radio::PassbandWishes passbands;
        std::optional<Clock::time_point> gone_since;
        // The connection was cut while the client was in the foreground. A phone
        // may take the connections of an app it has suspended, and the app then
        // comes back; one in the foreground is not suspended.
        bool app_ended = false;
        Clock::time_point heard{};
        std::uint64_t taken = 0;  // of the line's queue, and since when
        Clock::time_point taken_at{};
        Clock::time_point pinged{};
        std::optional<Clock::time_point> ping_at;
        // What this connection has been told, so that only changes are sent.
        std::string sent_lease;
        std::string sent_source;
        std::string sent_settings;
        std::string sent_mix;
        std::string sent_detections_error;
        std::map<std::uint32_t, std::string> sent_vrx;
        // Which of told_ this connection has.
        std::set<std::string> sent_told;
        std::map<std::uint32_t, Clock::time_point> passband_info_due;
        std::map<std::uint32_t, std::uint32_t> passband_sequence;
    };

    struct Pending {
        LineId line = 0;
        std::uint64_t command = 0;
        Clock::time_point deadline;
    };

    // ---- RadioEvents
    void on_held() override;
    void on_in_use(const std::string& holder, const std::string& since) override;
    void on_lost(const std::string& holder) override;
    void on_down(const std::string& detail) override;
    void on_seen(const rpc::LeaseStatus& lease) override;
    void on_source(const SourceState& source, const EngineSummary& engine) override;
    void on_receivers(const std::vector<Receiver>& receivers) override;
    void on_removed(std::uint32_t vrx, std::int64_t hz, std::string_view cause,
                    const std::string& reason) override;
    void on_sound_fault(std::uint32_t vrx, const std::string& fault) override;
    void on_meter(const std::vector<MeterItem>& items) override;
    void on_ready() override;
    void on_told(const std::string& key, const std::string& whole,
                 const std::optional<std::string>& change) override;
    void on_untold(const std::string& key) override;
    void on_said(const std::string& event) override;
    void on_image(const ImageRows& rows) override;
    void on_decoder_fault(std::uint32_t vrx, const std::string& decoder,
                          const std::string& fault) override;
    void on_stats(const rpc::SourceStats& stats, bool spur,
                  std::optional<std::uint64_t> frames_dropped) override;
    void on_detections(const Expected<rpc::DetectionList>& list, std::uint64_t now_index) override;
    void on_frame(const std::shared_ptr<const rpc::SpectrumFrame>& frame,
                  std::int64_t source_center_hz) override;
    void on_passband(std::uint32_t vrx, const std::shared_ptr<const rpc::PassbandFrame>& frame,
                     std::int64_t source_center_hz) override;

    // ---- Who has it
    [[nodiscard]] Seat* seat_of(LineId id);
    [[nodiscard]] Seat* holder();
    // The holder while it is connected, which is who everything is sent to.
    [[nodiscard]] Seat* listener();
    void claim(Seat& seat, rpc::LoginMode mode, bool keep);
    void let_go();
    // Ends the engine for the client that let_go() was for. `reply` gets the
    // result of `exit`.
    void end_engine(Respond reply);
    // Tells the engine link whether the holder is connected.
    void follow_holder();
    // Tells every connected client that does not have the radio who does.
    void announce();
    void set_engine(std::string state, std::string detail);
    void send(Seat& seat, const std::string& json);
    void send_state(Seat& seat);
    void send_receivers(Seat& seat);
    void send_settings(Seat& seat);
    void send_mix(Seat& seat);
    void close(Seat& seat, std::string_view reason);
    void forget(const std::string& device);
    void notify();

    // ---- Commands
    [[nodiscard]] Respond begin(const Seat& seat, const base::Command& command);
    void run(Seat& seat, const base::Command& command);
    void run_radio(const base::Command& command, Respond respond);
    void list_sources(const Seat& seat, Respond respond);
    [[nodiscard]] Answer<std::string> set_view(Seat& seat, const base::Command& command);
    [[nodiscard]] Answer<std::string> set_mix(Seat& seat, const base::Command& command);
    [[nodiscard]] Answer<std::string> set_audio(Seat& seat, const base::Command& command);
    [[nodiscard]] Answer<std::string> set_passband(Seat& seat, const base::Command& command);
    [[nodiscard]] Answer<std::string> set_setting(Seat& seat, const base::Command& command);
    [[nodiscard]] Answer<std::string> label_source(const Seat& seat,
                                                   const base::Command& command);
    [[nodiscard]] Receiver with_mix(Receiver receiver) const;
    [[nodiscard]] const Receiver* receiver(std::uint32_t vrx) const;
    [[nodiscard]] std::vector<MixItem> mix_items() const;

    // ---- Settings
    [[nodiscard]] std::vector<SettingItem> settings_of(const std::string& device);
    [[nodiscard]] double voice_gain(const std::string& device);
    void choose_audio_rate(const std::string& device);
    void remember_source();

    // ---- Keeping the radio at what the listener wants
    void sync();
    void sync_sound();
    void sync_strips();
    void make_sound(Seat& seat, Clock::time_point now);

    HubTiming timing_;
    DeviceStore& devices_;
    DesktopReaders desktop_;
    base::DisplaySettingsSource display_;
    base::VoiceGainSource voice_;
    std::function<void()> changed_;

    std::map<std::string, std::unique_ptr<Seat>> seats_;  // by device
    LineId next_line_ = 1;

    // The device that has the radio or is waiting for the answer to its claim.
    std::string holder_;
    // The holder text of the last claim. The device's name may have changed since,
    // and the lease keeps the text it was taken under.
    std::string claimed_as_;
    bool held_ = false;
    std::string held_since_;
    // Whose receivers the radio still keeps after it lost the engine.
    std::string kept_for_;
    // When to ask again for an engine that went away. Waits for the holder to be
    // connected.
    std::optional<Clock::time_point> reclaim_at_;
    // What follow_holder() said last, which is how EngineLink starts out.
    bool attended_ = true;
    // Whoever has it when it is none of this gateway's clients.
    rpc::LeaseStatus outside_;
    std::string engine_state_ = "down";
    std::string engine_detail_;

    SourceState source_;
    EngineSummary engine_;
    bool have_receivers_ = false;
    std::vector<Receiver> receivers_;
    std::map<std::uint32_t, Mix> mixes_;
    // The parts' state events in force, by key.
    std::map<std::string, std::string> told_;
    std::string source_seen_;
    std::string source_saved_;

    std::map<std::uint64_t, Pending> pending_;
    std::uint64_t next_pending_ = 1;
    // Answered once the radio is held and its state has been sent.
    std::vector<Respond> when_ready_;

    Radio::Interest interest_;
    Radio::PassbandWishes wished_;
    Clock::time_point radio_due_{};
    Clock::time_point rate_due_{};
    Clock::time_point second_due_{};
    bool stopping_ = false;
    bool watched_ = false;

    // Last, so its threads are gone before anything they report to.
    Radio radio_;
};

}  // namespace revenant::gateway
