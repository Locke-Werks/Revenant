#include "tools/gateway/radio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <variant>

#include "models/radio_memory.h"
#include "models/receiver_rack.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/pictures.h"
#include "tools/gateway/sound.h"
#include "tools/gateway/worker.h"
#include "tools/gateway/base/spectrum_reducer.h"

namespace revenant::gateway {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using base::Command;

// What the protocol gives an ordinary command.
constexpr std::chrono::milliseconds kFastDeadline{2'000};
constexpr double kMostFrames = 60.0;
// Until the first frames say how many samples each one covers.
constexpr double kAssumedBlock = 65'536.0;
// Commands given and not finished. A drag is far below it even when the engine
// takes its whole deadline for each.
constexpr std::size_t kMostWaiting = 256;
// What a client may ask a synthetic source for. The engine builds each of them
// before it answers.
constexpr std::uint64_t kMostEmitters = 1'000;
// Decoded messages and image rows waiting for the lane.
constexpr std::size_t kMostArrived = 4'096;

// Whether a synthetic source's address asks for more than kMostEmitters of
// anything the engine makes one by one.
[[nodiscard]] bool too_many(std::string_view uri)
{
    // Left to the engine to decode, an escape could hide the name.
    if (uri.find('%') != std::string_view::npos) {
        return true;
    }
    const auto query = uri.find('?');
    std::string_view rest = query == std::string_view::npos ? "" : uri.substr(query + 1);
    while (!rest.empty()) {
        const std::string_view item = rest.substr(0, rest.find('&'));
        rest.remove_prefix(std::min(rest.size(), item.size() + 1));
        const auto equals = item.find('=');
        const std::string_view name = item.substr(0, equals);
        if (equals == std::string_view::npos || (name != "emitters" && name != "bursts")) {
            continue;
        }
        const std::string_view value = item.substr(equals + 1);
        std::uint64_t number = 0;
        const auto [end, error] =
            std::from_chars(value.data(), value.data() + value.size(), number);
        if (error != std::errc() || end != value.data() + value.size() || number > kMostEmitters) {
            return true;
        }
    }
    return false;
}

// The newest of what an engine thread hands over faster than the loop may take
// it.
template <class T>
struct Newest {
    std::mutex mutex;
    std::shared_ptr<const T> value;

    // Whether the loop has to be woken for it.
    [[nodiscard]] bool put(const T& next)
    {
        auto copy = std::make_shared<const T>(next);
        const std::lock_guard lock(mutex);
        const bool waiting = value != nullptr;
        value = std::move(copy);
        return !waiting;
    }
    [[nodiscard]] std::shared_ptr<const T> take()
    {
        const std::lock_guard lock(mutex);
        return std::exchange(value, nullptr);
    }
};

[[nodiscard]] std::string opened_by(rpc::VrxOwnerKind kind, const std::string& name)
{
    switch (kind) {
    case rpc::VrxOwnerKind::ThisSession:
        return "client";
    case rpc::VrxOwnerKind::OtherSession:
        return "other";
    case rpc::VrxOwnerKind::Plugin:
        return name.empty() ? "plugin" : name;
    case rpc::VrxOwnerKind::Engine:
        break;
    }
    return "engine";
}

[[nodiscard]] std::string megahertz(std::int64_t hz)
{
    return std::format("{:.6g} MHz", static_cast<double>(hz) / 1e6);
}

[[nodiscard]] bool same_filter(const rpc::VrxParams& a, const rpc::VrxParams& b)
{
    return a.demod == b.demod && a.bandwidth == b.bandwidth && a.passband_low == b.passband_low &&
           a.passband_high == b.passband_high && a.audio_rate == b.audio_rate &&
           a.timeshift_replay == b.timeshift_replay;
}

[[nodiscard]] std::int64_t unix_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

template <class T>
[[nodiscard]] std::unexpected<Refusal> refused(const Expected<T>& failed)
{
    return std::unexpected(engine_refusal(failed.error()));
}

}  // namespace

std::optional<InUse> parse_in_use(std::string_view message)
{
    constexpr std::string_view kMark = "in use: ";
    constexpr std::string_view kSince = " since ";
    const auto at = message.find(kMark);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view rest = message.substr(at + kMark.size());
    // The last one, because a holder's own name may have the word in it.
    const auto since = rest.rfind(kSince);
    if (since == std::string_view::npos) {
        return std::nullopt;
    }
    return InUse{std::string(rest.substr(0, since)), std::string(rest.substr(since + kSince.size()))};
}

std::optional<Refusal> check_source_uri(std::string_view uri)
{
    constexpr std::string_view kAllowed[] = {"rtlsdr", "hackrf", "synthetic"};
    const std::string_view scheme = uri.substr(0, uri.find(':'));
    if (scheme.size() < uri.size() && std::ranges::find(kAllowed, scheme) != std::end(kAllowed)) {
        if (scheme == "synthetic" && too_many(uri)) {
            return Refusal{code::kRefused,
                           std::format("A synthetic source can have {} emitters and bursts here.",
                                       kMostEmitters)};
        }
        return std::nullopt;
    }
    return Refusal{code::kRefused, "Only a radio from the list can be opened from here."};
}

// ---- The lane ------------------------------------------------------------------------

struct Radio::Impl final : Bench {
    struct Held {
        Receiver r;
        std::uint64_t engine = 0;  // 0 while the engine has none
        bool hearing = false;
        std::uint32_t buffer_ms = 0;  // granted with the sound
        std::string fault;
        std::optional<PassbandWish> showing;
        std::shared_ptr<Newest<rpc::PassbandFrame>> frames;
        // Decoders the engine runs for it, and those it would not or that ended.
        std::set<std::string> decoding;
        std::set<std::string> not_decoding;
    };

    // What a decoder handed over, waiting for the lane.
    struct Arrived {
        std::uint32_t vrx = 0;     // 0 for the whole band's
        std::uint64_t engine = 0;  // the receiver it was subscribed for
        std::string decoder;
        std::int64_t at_ns = 0;
        std::variant<rpc::DecodedMessage, rpc::DecodedImageEvent, std::string> what;
    };
    struct Inbox {
        std::mutex mutex;
        std::deque<Arrived> items;
        std::map<std::pair<std::uint64_t, std::string>, std::uint64_t> dropped;

        // Whether the lane has to be woken for it. The end of a decoder is
        // always kept.
        [[nodiscard]] bool put(Arrived next)
        {
            const std::lock_guard lock(mutex);
            const bool some = !items.empty();
            if (items.size() >= kMostArrived && next.what.index() != 2) {
                ++dropped[{next.engine, next.decoder}];
                return false;
            }
            if (auto* m = std::get_if<rpc::DecodedMessage>(&next.what)) {
                const auto lost = dropped.find({next.engine, next.decoder});
                if (lost != dropped.end()) {
                    m->dropped_before += lost->second;
                    dropped.erase(lost);
                }
            }
            items.push_back(std::move(next));
            return !some;
        }
        [[nodiscard]] std::deque<Arrived> take()
        {
            const std::lock_guard lock(mutex);
            return std::exchange(items, {});
        }
    };

    // Numbers the claims, so what an earlier one still says after a later one
    // was made is dropped.
    struct Ticket {
        // Changed on the loop, and read on the threads by what is about to act
        // under a claim.
        std::atomic<std::uint64_t> now = 0;
        bool alive = true;
    };

    RadioConfig config;
    Post post;
    RadioEvents& events;
    Parts parts;
    DeviceStore& devices;
    DesktopReaders readers;

    // Loop only.
    std::shared_ptr<Ticket> ticket = std::make_shared<Ticket>();
    bool looking = false;
    std::shared_ptr<std::atomic<bool>> ticking = std::make_shared<std::atomic<bool>>(false);
    // The newest wishes the lane has not taken up. A claim starts new ones, so
    // that what is wished under it is not taken up before it.
    std::shared_ptr<Newest<Interest>> next_interest = std::make_shared<Newest<Interest>>();
    std::shared_ptr<Newest<Rings>> next_rings = std::make_shared<Newest<Rings>>();
    std::shared_ptr<Newest<PassbandWishes>> next_wishes =
        std::make_shared<Newest<PassbandWishes>>();
    // Replies owed.
    std::atomic<std::size_t> owed = 0;
    std::atomic<std::size_t> image_bytes = 0;
    // Commands not started yet that a newer one may replace, by what they act
    // on.
    struct Waiting {
        Command command;
        std::vector<Reply> replies;
    };
    std::mutex waiting_mutex;
    std::map<std::string, std::shared_ptr<Waiting>> waiting;

    // The lane only, from here on.
    std::uint64_t claim = 0;
    std::string holder;
    std::string device;
    ClientPtr connection;
    SourceState source;
    // Whoever's engine it is now, this gateway starts one when there is none.
    EngineSummary engine{.startable = true};
    std::string source_sent;
    std::map<std::uint32_t, Held> receivers;
    // Engine ids of receivers this gateway took away. An event from before that
    // may still come and is not of a new one.
    std::set<std::uint64_t> dropped;
    std::string receivers_sent;
    std::uint32_t next_vrx = 1;
    bool closing = false;
    std::vector<std::function<void()>> after_reply;
    Interest interest;
    Rings rings;
    PassbandWishes wishes;
    // Whether the parts have been told of this connection.
    bool started = false;
    bool settling = false;
    // What the parts have still to hear.
    bool receivers_new = false;
    bool decoders_due = false;
    bool importing = false;  // on the loop
    bool receivers_dirty = false;
    std::string source_seen;
    std::vector<std::pair<std::uint32_t, std::string>> gone;
    // By receiver, and who of the parts wants it.
    std::map<std::uint32_t, std::set<std::string>> passband_wanted;
    std::map<std::uint32_t, std::map<std::string, std::set<std::string>>> decoders_wanted;
    std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
    // What the engine was last told of the two things it does not report.
    bool spur_on = true;
    bool looping = false;
    double least_confidence = 0.0;
    double least_margin = 0.0;
    std::uint32_t every_nth = 0;  // 0 while not subscribed
    std::shared_ptr<Newest<rpc::SpectrumFrame>> frames;
    std::shared_ptr<std::atomic<double>> frame_samples;
    // Spectrum frames the engine dropped since the source opened, counted from
    // the gaps in what came: Client::frames_dropped() is always 0. Null until
    // one is subscribed.
    std::shared_ptr<std::atomic<std::uint64_t>> frames_dropped;
    Clock::time_point meters_due{};
    Clock::time_point detections_due{};
    Clock::time_point second_due{};

    // Read on the loop for each frame: what its bins are counted from, and the
    // first sample that is true for.
    struct Tuning {
        std::atomic<std::int64_t> center_hz{0};
        std::atomic<std::uint64_t> from{0};
        std::atomic<bool> moving{false};
    };
    std::shared_ptr<Tuning> tuning = std::make_shared<Tuning>();

    // What to open on an engine that has nothing open.
    std::mutex last_mutex;
    std::optional<std::string> last_uri;

    // The slow thread only.
    ClientPtr slow_client;
    // The parts' jobs, apart from the radio's own so that a long search does not
    // keep a radio from being opened.
    ClientPtr jobs_client;

    Worker lane;
    Worker slow;
    Worker jobs;

    Impl(RadioConfig c, Post p, RadioEvents& e, Parts all, DeviceStore& store, DesktopReaders d)
        : config(std::move(c)),
          post(std::move(p)),
          events(e),
          parts(std::move(all)),
          devices(store),
          readers(std::move(d))
    {
    }

    // The threads first, while everything they use is here, and the
    // connections after them: a connection's own thread may still be posting to
    // the lane, which is stopped by then but has not gone.
    ~Impl() override
    {
        lane.stop();
        slow.stop();
        jobs.stop();
        slow_client.reset();
        jobs_client.reset();
        connection.reset();
    }

    // From the lane to the loop, unless a later claim has been made since.
    void emit(std::function<void(RadioEvents&)> what)
    {
        post([this, t = ticket, at = claim, what = std::move(what)] {
            if (t->alive && t->now == at) {
                what(events);
            }
        });
    }

    void answer(const Reply& reply, Answer<Outcome> outcome)
    {
        post([t = ticket, reply, outcome = std::move(outcome)] {
            if (t->alive) {
                reply(outcome);
            }
        });
    }

    // Under the claim numbered so, whether that still holds.
    [[nodiscard]] bool holds(std::uint64_t number) const { return ticket->now == number; }

    // Whether one more reply can be owed. Says so itself when not.
    template <class To>
    [[nodiscard]] bool owe(const To& reply)
    {
        if (owed >= kMostWaiting) {
            reply(refuse(code::kBusy, "Too many commands are waiting."));
            return false;
        }
        ++owed;
        return true;
    }

    void new_wishes()
    {
        next_interest = std::make_shared<Newest<Interest>>();
        next_rings = std::make_shared<Newest<Rings>>();
        next_wishes = std::make_shared<Newest<PassbandWishes>>();
    }

    // ---- Connecting

    void drop_client()
    {
        connection.reset();
        dropped.clear();
        every_nth = 0;
        frames.reset();
        frames_dropped.reset();
        inbox = std::make_shared<Inbox>();
        for (auto& [vrx, held] : receivers) {
            held.engine = 0;
            held.hearing = false;
            held.showing.reset();
            held.frames.reset();
            held.decoding.clear();
            held.not_decoding.clear();
        }
        if (std::exchange(started, false)) {
            for (const auto& part : parts) {
                part->stopped();
            }
        }
        slow.post([this] { slow_client.reset(); });
        jobs.post([this] { jobs_client.reset(); });
    }

    // The client has done with the radio, and the engine is still there.
    void leave()
    {
        if (!connection || !started) {
            return;
        }
        const rpc::CallDeadline deadline(kFastDeadline, true);
        settling = true;  // nobody is told of what this changes
        for (const auto& part : parts) {
            part->leaving(*this);
        }
        settling = false;
    }

    void forget_choices()
    {
        for (const auto& part : parts) {
            part->reset();
        }
        passband_wanted.clear();
        decoders_wanted.clear();
        gone.clear();
        source_seen.clear();
        least_confidence = least_margin = 0.0;
    }

    void do_claim(std::uint64_t number, rpc::LoginMode mode, std::string who, std::string id,
                  bool keep)
    {
        const bool another = !keep || id != device;
        if (another) {
            leave();
        }
        claim = number;
        holder = std::move(who);
        device = std::move(id);
        source_sent.clear();
        receivers_sent.clear();
        // The new holder says what it wants once it has the radio.
        interest = {};
        rings.clear();
        wishes.clear();
        if (!keep) {
            receivers.clear();
        }
        // The next holder opens these again under its own name. Left to the
        // engine they would be there twice for as long as it takes to close
        // this connection.
        if (connection) {
            const rpc::CallDeadline deadline(kFastDeadline, true);
            for (const auto& [vrx, held] : receivers) {
                if (held.engine != 0 && held.r.opened_by == "client") {
                    static_cast<void>(connection->remove_vrx(held.engine));
                }
            }
        }
        std::erase_if(receivers,
                      [](const auto& entry) { return entry.second.r.opened_by != "client"; });
        // Not closed first: the engine would be free for anybody in between.
        const ClientPtr before = std::move(connection);
        drop_client();
        if (another) {
            forget_choices();
            for (auto& [vrx, held] : receivers) {
                held.r.aft = held.r.auto_filter = false;
                held.r.decoders.clear();
            }
        }

        auto made = config.connect(mode, holder);
        if (!made) {
            if (const auto held_by = parse_in_use(made.error().message)) {
                emit([held_by](RadioEvents& e) { e.on_in_use(held_by->holder, held_by->since); });
            } else {
                emit([why = engine_sentence(made.error(), "The engine could not be reached.")](
                         RadioEvents& e) { e.on_down(why); });
            }
            return;
        }
        connection = std::move(*made);
        connection->on_lease_lost([this, number](const std::string& by) {
            lane.post([this, number, by] {
                if (claim == number && connection) {
                    drop_client();
                    emit([by](RadioEvents& e) { e.on_lost(by); });
                }
            });
        });
        static_cast<void>(connection->subscribe_vrx_events(
            [this, number](const rpc::VrxEvent& event) {
                lane.post([this, number, event] {
                    if (claim == number && connection) {
                        on_engine_event(event);
                    }
                });
            },
            {}));
        const rpc::CallDeadline deadline(rpc::kPollDeadline);
        read_source();
        emit([](RadioEvents& e) { e.on_held(); });
        send_source();
        put_back();
        send_receivers();
        apply_sound();
        apply_passbands();
        apply_decoders();
        started = true;
        source_seen = source_key();
        settling = true;
        for (const auto& part : parts) {
            part->started(*this);
        }
        settling = false;
        settle();
        emit([](RadioEvents& e) { e.on_ready(); });
    }

    // The receivers there were, on an engine that has none of them.
    void put_back()
    {
        std::vector<std::uint32_t> lost;
        for (auto& [vrx, held] : receivers) {
            rpc::VrxParams params = held.r.params;
            params.center = held.r.hz - source.center_hz;
            params.timeshift_replay = false;  // this engine has nothing to replay
            const auto id = source.open ? add(params) : fail("No radio is open.");
            if (!id) {
                lost.push_back(vrx);
                const bool outside =
                    source.open && std::abs(params.center) * 2 > std::int64_t{source.rate_hz};
                removed_later(vrx, held.r.hz, outside ? "outsideSpan" : "engine",
                              engine_sentence(id.error()));
                continue;
            }
            held.engine = *id;
            held.r.params = params;
            refill(held);
        }
        for (const std::uint32_t vrx : lost) {
            receivers.erase(vrx);
        }
    }

    // The engine stopped answering for good.
    void on_gone()
    {
        drop_client();
        source = {};
        source_sent.clear();
        emit([](RadioEvents& e) { e.on_down("The engine stopped."); });
    }

    // ---- The source

    void read_source()
    {
        const auto info = connection->info();
        if (!info) {
            return;
        }
        const auto descriptor = connection->source_descriptor();
        const auto running = connection->running();
        const auto can = connection->source_can_retune();
        engine.running = true;
        engine.started_by_gateway = config.owns_engine && config.owns_engine();
        engine.info = *info;

        SourceState now;
        if (descriptor && descriptor->has_value()) {
            const rpc::SourceDescriptor& d = **descriptor;
            now.open = true;
            now.uri = d.uri;
            now.name = d.display_name;
            now.backend = d.backend;
            now.live = d.flow == rpc::FlowControl::Paced;
            now.gains = d.gain_stages;
            now.native_format = rpc::sample_format_name(d.native_format);
            now.length_samples = d.length_samples;
            now.center_hz = info->source_center;
            now.rate_hz = info->source_rate;
            now.epoch = info->source_epoch;
            now.pace = info->source_paced_by;
            now.loop = looping;
            now.running = running.value_or(false);
            if (can) {
                now.can_retune = can->can_retune;
                now.low_hz = can->low_hz;
                now.high_hz = can->high_hz;
            }
            // It moves in the third decimal all the time, which is no change.
            const double factor = std::round(info->realtime_factor * 100.0) / 100.0;
            now.realtime_factor = std::abs(factor - source.realtime_factor) < 0.05
                                      ? source.realtime_factor
                                      : factor;
        }
        if (now.epoch != source.epoch) {
            tuning->from = 0;
            // The switch belonged to the source before. The parts hear of this
            // one only after a client has been told of it.
            looping = asks_for_loop(now.uri);
            now.loop = looping;
            // The engine ended the subscription with the source before and has
            // no way to say so. This side may never have seen it closed.
            every_nth = 0;
            frames_dropped.reset();
            if (frame_samples) {
                *frame_samples = 0.0;
            }
        }
        tuning->center_hz = now.center_hz;
        source = std::move(now);
        if (source.open) {
            const std::lock_guard lock(last_mutex);
            last_uri = address_of(source);
        }
    }

    void send_source()
    {
        std::string key = source_event(source);
        if (key == source_sent) {
            return;
        }
        source_sent = std::move(key);
        emit([s = source, e2 = engine](RadioEvents& e) { e.on_source(s, e2); });
    }

    // ---- Receivers

    // A receiver on the engine. Wide FM is asked for as the whole multiplex, so
    // that the mix can decode stereo, and as plain sound where the channel is
    // too narrow for that.
    [[nodiscard]] Expected<std::uint64_t> add(rpc::VrxParams& params)
    {
        if (params.demod != rpc::Demod::Wfm) {
            params.audio_rate = 0;
            return connection->add_vrx(params);
        }
        params.audio_rate = kMultiplexAudioRate;
        auto id = connection->add_vrx(params);
        if (!id && id.error().category == ErrorCategory::Unclassified) {
            params.audio_rate = 0;
            id = connection->add_vrx(params);
        }
        return id;
    }

    void fill(Held& held, const rpc::VrxStatus& s)
    {
        held.r.params = s.params;
        held.r.hz = source.center_hz + s.params.center;
        held.r.placement = s.placement;
        held.r.demod_rate = s.demod_rate;
        held.r.audio_rate = s.resolved_audio_rate;
        held.r.transcribe = s.transcribe;
        held.r.transcribing = s.transcribing;
    }

    // From the engine. A read that fails leaves what was asked for, because the
    // change itself is done.
    void refill(Held& held)
    {
        if (const auto status = connection->vrx_status(held.engine)) {
            fill(held, *status);
        } else {
            held.r.hz = source.center_hz + held.r.params.center;
        }
    }

    [[nodiscard]] Held* find(std::uint32_t vrx)
    {
        const auto it = receivers.find(vrx);
        return it == receivers.end() || it->second.engine == 0 ? nullptr : &it->second;
    }
    [[nodiscard]] Held* by_engine(std::uint64_t id)
    {
        const auto it = std::ranges::find_if(
            receivers, [id](const auto& entry) { return entry.second.engine == id; });
        return it == receivers.end() ? nullptr : &it->second;
    }

    [[nodiscard]] std::uint32_t free_number(std::optional<std::uint32_t> wanted) const
    {
        const auto taken = [this](std::uint32_t n) {
            return std::ranges::any_of(receivers,
                                       [n](const auto& entry) { return entry.second.r.n == n; });
        };
        if (wanted && *wanted != 0 && !taken(*wanted)) {
            return *wanted;
        }
        std::uint32_t n = 1;
        while (taken(n)) {
            ++n;
        }
        return n;
    }

    [[nodiscard]] Held& learn(std::uint64_t id, std::string by, std::optional<std::uint32_t> n)
    {
        Held held;
        held.engine = id;
        held.r.vrx = next_vrx++;
        held.r.n = free_number(n);
        held.r.opened_by = std::move(by);
        return receivers.emplace(held.r.vrx, std::move(held)).first->second;
    }

    void send_receivers()
    {
        std::vector<Receiver> list;
        std::string key;
        for (const auto& [vrx, held] : receivers) {
            list.push_back(held.r);
            key += receiver_fields(held.r).str();
        }
        if (key == receivers_sent && !receivers_sent.empty()) {
            return;
        }
        receivers_sent = std::move(key);
        receivers_new = true;
        emit([list = std::move(list)](RadioEvents& e) { e.on_receivers(list); });
    }

    // Said after the reply of the command that did it, so a client reads the
    // whole receiver in the reply before it hears that it is gone.
    void removed_later(std::uint32_t vrx, std::int64_t hz, std::string_view cause,
                       std::string reason)
    {
        gone.emplace_back(vrx, std::string(cause));
        after_reply.push_back([this, vrx, hz, cause, reason = std::move(reason)] {
            emit([vrx, hz, cause, reason](RadioEvents& e) { e.on_removed(vrx, hz, cause, reason); });
        });
    }
    void flush_after()
    {
        for (const auto& task : std::exchange(after_reply, {})) {
            task();
        }
    }

    // What the parts look at of a source.
    [[nodiscard]] std::string source_key() const
    {
        return std::format("{} {} {} {} {}", source.open, source.uri, source.epoch,
                           source.center_hz, source.rate_hz);
    }

    // Ends whatever was done on the lane: the client hears of it, and the parts
    // do, whose own changes then go the same way.
    void settle()
    {
        if (settling) {
            return;
        }
        settling = true;
        // More rounds than parts could need. One that answers its own change
        // with another goes on at the next tick.
        for (int round = 0; round < 8; ++round) {
            if (std::exchange(receivers_dirty, false)) {
                send_receivers();
            }
            flush_after();
            if (!connection || !started) {
                break;
            }
            const auto left = std::exchange(gone, {});
            const std::string now = source_key();
            const bool other_source = now != source_seen;
            source_seen = now;
            const bool changed = std::exchange(receivers_new, false);
            if (left.empty() && !other_source && !changed) {
                break;
            }
            for (const auto& [vrx, cause] : left) {
                passband_wanted.erase(vrx);
                decoders_wanted.erase(vrx);
                for (const auto& part : parts) {
                    part->receiver_gone(*this, vrx, cause);
                }
            }
            for (const auto& part : parts) {
                if (other_source) {
                    part->source_changed(*this);
                }
                if (changed) {
                    part->receivers_changed(*this);
                }
            }
        }
        if (std::exchange(decoders_due, false)) {
            apply_decoders();
        }
        settling = false;
    }

    void on_engine_event(const rpc::VrxEvent& event)
    {
        if (dropped.contains(event.vrx)) {
            if (event.kind == rpc::VrxEventKind::Removed) {
                dropped.erase(event.vrx);
            }
            return;
        }
        const rpc::CallDeadline deadline(rpc::kPollDeadline);
        Held* held = by_engine(event.vrx);
        if (event.kind == rpc::VrxEventKind::Removed) {
            // One this gateway took away itself is unknown here already.
            if (held != nullptr) {
                const std::uint32_t vrx = held->r.vrx;
                const bool of_a_call =
                    held->r.opened_by != "client" && held->r.opened_by != "other";
                removed_later(vrx, held->r.hz,
                              closing || !source.open ? "sourceClosed"
                              : of_a_call             ? "callEnded"
                                                      : "engine",
                              engine_sentence(event.reason, "The engine removed it."));
                receivers.erase(vrx);
            }
        } else {
            if (held == nullptr) {
                held = &learn(event.vrx, opened_by(event.owner, event.owner_name), {});
            }
            if (event.status) {
                fill(*held, *event.status);
            } else {
                refill(*held);
            }
        }
        send_receivers();
        settle();
    }

    // Changes what the engine can change in place.
    template <class Edit>
    [[nodiscard]] Answer<Outcome> change(Held& held, Edit&& edit)
    {
        rpc::VrxParams params = held.r.params;
        edit(params);
        if (const auto set = connection->set_vrx_params(held.engine, params); !set) {
            return std::unexpected(engine_refusal(set.error()));
        }
        held.r.params = params;
        refill(held);
        return Outcome{.receiver = held.r};
    }

    // Changes what it cannot. The new one goes in first: if the engine refuses
    // it, the old one is still there and still heard.
    [[nodiscard]] Answer<Outcome> recreate(Held& held, rpc::VrxParams params)
    {
        if (same_filter(params, held.r.params)) {
            return Outcome{.receiver = held.r};
        }
        const auto id = add(params);
        if (!id) {
            return refused(id);
        }
        const auto undo = [&](const Error& why) -> Answer<Outcome> {
            static_cast<void>(connection->remove_vrx(*id));
            return std::unexpected(engine_refusal(why));
        };
        if (held.r.transcribe != rpc::TranscribeChoice::Auto) {
            if (const auto set = connection->set_vrx_transcribe(*id, held.r.transcribe); !set) {
                return undo(set.error());
            }
        }
        // One on a replay that ended is gone already.
        const bool was_replay = held.r.params.timeshift_replay && !params.timeshift_replay;
        if (const auto removed = connection->remove_vrx(held.engine);
            !removed && (!was_replay || rpc::timed_out(removed.error()))) {
            return undo(removed.error());
        }
        dropped.insert(held.engine);
        held.engine = *id;
        held.hearing = false;
        held.showing.reset();
        held.decoding.clear();
        held.not_decoding.clear();
        held.r.params = params;
        // Whoever opened it, it is this session's now.
        held.r.opened_by = "client";
        refill(held);
        apply_sound();
        apply_passbands();
        // Not before the parts have seen the new mode: they may no longer want
        // a decoder that cannot read it.
        decoders_due = true;
        receivers_dirty = true;
        return Outcome{.receiver = held.r};
    }

    // ---- Sound and pictures

    void apply_sound()
    {
        if (!connection) {
            return;
        }
        for (auto& [vrx, held] : receivers) {
            if (held.engine == 0) {
                continue;
            }
            const auto ring = rings.find(vrx);
            if (ring == rings.end()) {
                if (held.hearing) {
                    connection->unsubscribe_audio(held.engine);
                    held.hearing = false;
                }
                continue;
            }
            if (held.hearing) {
                continue;
            }
            const auto granted = connection->subscribe_audio(
                held.engine, 0,
                [to = ring->second](const rpc::AudioChunk& chunk) {
                    to->write(chunk, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         Clock::now().time_since_epoch())
                                         .count());
                },
                [this, id = held.engine, number = claim](const std::string& why) {
                    lane.post([this, id, number, why] {
                        if (Held* ended = claim == number ? by_engine(id) : nullptr) {
                            ended->hearing = false;
                            sound_fault(*ended,
                                        engine_sentence(why, "The engine stopped the sound."));
                        }
                    });
                });
            held.hearing = granted.has_value();
            held.buffer_ms = granted.value_or(0);
            sound_fault(held, granted ? std::string() : engine_sentence(granted.error()));
        }
    }

    void sound_fault(Held& held, const std::string& fault)
    {
        if (held.fault != fault) {
            held.fault = fault;
            emit([vrx = held.r.vrx, fault](RadioEvents& e) { e.on_sound_fault(vrx, fault); });
        }
    }

    [[nodiscard]] std::uint32_t wanted_every_nth() const
    {
        const double samples = frame_samples ? frame_samples->load() : 0.0;
        return base::every_nth_at_most(
            static_cast<double>(source.rate_hz) / (samples > 0.0 ? samples : kAssumedBlock),
            kMostFrames);
    }

    void apply_spectrum()
    {
        if (!connection) {
            return;
        }
        if (!interest.spectrum || !source.open) {
            if (every_nth != 0) {
                connection->unsubscribe_spectrum();
                every_nth = 0;
            }
            return;
        }
        const std::uint32_t wanted = wanted_every_nth();
        if (wanted == every_nth) {
            return;
        }
        if (!frames) {
            frames = std::make_shared<Newest<rpc::SpectrumFrame>>();
            frame_samples = std::make_shared<std::atomic<double>>(0.0);
        }
        if (!frames_dropped) {
            frames_dropped = std::make_shared<std::atomic<std::uint64_t>>(0);
        }
        struct Mark {
            std::uint64_t sequence = 0;
            std::uint64_t start = 0;
        };
        const auto subscribed = connection->subscribe_spectrum(
            wanted, [this, t = ticket, at = claim, live = frames,
                     // Beside the live ones, which go on: neither may replace the other.
                     replay = std::make_shared<Newest<rpc::SpectrumFrame>>(),
                     samples = frame_samples, tuned = tuning, dropped_count = frames_dropped, wanted,
                     last = std::optional<std::uint64_t>(),
                     mark = Mark{}](const rpc::SpectrumFrame& frame) mutable {
                const auto& box = frame.timeshift_replay ? replay : live;
                if (!frame.timeshift_replay) {
                    // The engine offers each `wanted`th of what it makes, so
                    // more than one step between two is what it dropped.
                    if (last && frame.sequence > *last + wanted) {
                        *dropped_count += (frame.sequence - *last) / wanted - 1;
                    }
                    last = frame.sequence;
                }
                if (!frame.timeshift_replay && mark.sequence != 0 && frame.sequence > mark.sequence &&
                    frame.start > mark.start) {
                    *samples = static_cast<double>(frame.start - mark.start) /
                               static_cast<double>(frame.sequence - mark.sequence);
                }
                if (!frame.timeshift_replay) {
                    mark = {frame.sequence, frame.start};
                }
                if (!box->put(frame)) {
                    return;
                }
                post([this, t, at, box, tuned] {
                    const auto newest = box->take();
                    // A frame from before the centre moved, or while nobody
                    // knows where it is, would be drawn in the wrong place. A
                    // replay counts its samples from 0 and ends when it moves.
                    if (newest && t->alive && t->now == at && !tuned->moving &&
                        (newest->timeshift_replay || newest->start >= tuned->from)) {
                        events.on_frame(newest, tuned->center_hz);
                    }
                });
            });
        every_nth = subscribed ? wanted : 0;
    }

    void apply_passbands()
    {
        if (!connection) {
            return;
        }
        for (auto& [vrx, held] : receivers) {
            if (held.engine == 0) {
                continue;
            }
            const auto wish = wishes.find(vrx);
            const PassbandWish wanted = wish == wishes.end() ? PassbandWish{} : wish->second;
            if (wish == wishes.end() && !passband_wanted.contains(vrx)) {
                if (held.showing) {
                    connection->unsubscribe_passband(held.engine);
                    held.showing.reset();
                    held.frames.reset();
                }
                continue;
            }
            // The engine makes both of these only for a receiver that asks.
            if ((wanted.raw && !held.r.params.display_split) ||
                (wanted.audio && !held.r.params.display_audio_spectrum) ||
                (wanted.symbols && !held.r.params.display_symbols)) {
                static_cast<void>(change(held, [&](rpc::VrxParams& p) {
                    p.display_split = p.display_split || wanted.raw;
                    p.display_audio_spectrum = p.display_audio_spectrum || wanted.audio;
                    p.display_symbols = p.display_symbols || wanted.symbols;
                }));
            }
            if (held.showing) {
                held.showing = wanted;
                continue;
            }
            auto box = std::make_shared<Newest<rpc::PassbandFrame>>();
            const auto subscribed = connection->subscribe_passband(
                held.engine, wanted_every_nth(),
                [this, t = ticket, at = claim, box, tuned = tuning, vrx,
                 replay = held.r.params.timeshift_replay,
                 aside = std::make_shared<Newest<rpc::PassbandFrame>>(),
                 id = held.engine](const rpc::PassbandFrame& frame) {
                    if (aside->put(frame)) {
                        lane.post([this, at, aside, vrx, id] {
                            const auto newest = aside->take();
                            if (newest && claim == at) {
                                passband_to_parts(vrx, id, *newest);
                            }
                        });
                    }
                    if (!box->put(frame)) {
                        return;
                    }
                    post([this, t, at, box, tuned, vrx, replay] {
                        const auto newest = box->take();
                        if (newest && t->alive && t->now == at && !tuned->moving &&
                            (replay || newest->start >= tuned->from)) {
                            events.on_passband(vrx, newest, tuned->center_hz);
                        }
                    });
                });
            if (subscribed) {
                held.showing = wanted;
                held.frames = std::move(box);
            }
        }
    }

    void passband_to_parts(std::uint32_t vrx, std::uint64_t id, const rpc::PassbandFrame& frame)
    {
        const Held* held = find(vrx);
        if (!started || held == nullptr || held->engine != id || !passband_wanted.contains(vrx) ||
            (!held->r.params.timeshift_replay && frame.start < tuning->from)) {
            return;
        }
        const rpc::CallDeadline deadline(rpc::kPollDeadline, true);
        for (const auto& part : parts) {
            part->passband(*this, vrx, frame, source.center_hz);
        }
        settle();
    }

    // ---- Decoders

    [[nodiscard]] Feed feed(std::uint32_t vrx, std::uint64_t id, const std::string& decoder)
    {
        const auto put = [this, number = claim, box = inbox, vrx, id, decoder](auto what) {
            if (box->put({vrx, id, decoder, unix_ns(), std::move(what)})) {
                lane.post([this, number, box] {
                    const auto items = box->take();
                    if (claim == number && connection && started) {
                        arrived(items);
                    }
                });
            }
        };
        return {[put](const rpc::DecodedMessage& m) { put(m); },
                [put](const std::string& why) { put(why); },
                [put](const rpc::DecodedImageEvent& e) { put(e); }};
    }

    void arrived(const std::deque<Arrived>& items)
    {
        const rpc::CallDeadline deadline(rpc::kPollDeadline, true);
        for (const Arrived& a : items) {
            if (a.vrx != 0) {
                Held* held = find(a.vrx);
                if (held == nullptr || held->engine != a.engine ||
                    !held->decoding.contains(a.decoder)) {
                    continue;
                }
                if (a.what.index() == 2) {
                    held->decoding.erase(a.decoder);
                    held->not_decoding.insert(a.decoder);
                }
            }
            for (const auto& part : parts) {
                if (const auto* m = std::get_if<rpc::DecodedMessage>(&a.what)) {
                    part->decoded(*this, a.vrx, *m, a.at_ns);
                } else if (const auto* e = std::get_if<rpc::DecodedImageEvent>(&a.what)) {
                    part->decoded_image(*this, a.vrx, *e);
                } else {
                    part->decoder_ended(*this, a.vrx, a.decoder, std::get<std::string>(a.what));
                }
            }
            if (a.vrx != 0 && a.what.index() == 2) {
                decoder_fault(a.vrx, a.decoder, std::get<std::string>(a.what));
            }
        }
        settle();
    }

    void decoder_fault(std::uint32_t vrx, const std::string& decoder, const std::string& why)
    {
        emit([vrx, decoder, said = engine_sentence(why, "The decoder stopped.")](RadioEvents& e) {
            e.on_decoder_fault(vrx, decoder, said);
        });
    }

    [[nodiscard]] Status start_decoder(Held& held, const std::string& decoder)
    {
        Feed to = feed(held.r.vrx, held.engine, decoder);
        // First, because messages may come before the answer.
        held.decoding.insert(decoder);
        held.not_decoding.erase(decoder);
        const auto granted = connection->subscribe_decoded(held.engine, decoder, std::move(to.message),
                                                           std::move(to.ended), std::move(to.image));
        if (granted) {
            return {};
        }
        held.decoding.erase(decoder);
        held.not_decoding.insert(decoder);
        return std::unexpected(granted.error());
    }

    void apply_decoders()
    {
        if (!connection) {
            return;
        }
        for (auto& [vrx, held] : receivers) {
            if (held.engine == 0) {
                continue;
            }
            const auto wanted = decoders_wanted.find(vrx);
            std::erase_if(held.decoding, [&](const std::string& name) {
                if (wanted != decoders_wanted.end() && wanted->second.contains(name)) {
                    return false;
                }
                connection->unsubscribe_decoded(held.engine, name);
                return true;
            });
            if (wanted == decoders_wanted.end()) {
                continue;
            }
            for (const auto& [name, who] : wanted->second) {
                if (held.decoding.contains(name) || held.not_decoding.contains(name)) {
                    continue;
                }
                if (const auto done = start_decoder(held, name); !done) {
                    decoder_fault(vrx, name, engine_sentence(done.error()));
                }
            }
        }
    }

    // ---- What the parts are offered

    rpc::Client* client() override { return connection.get(); }
    const SourceState& radio() const override { return source; }

    std::vector<Placed> all() const override
    {
        std::vector<Placed> out;
        for (const auto& [vrx, held] : receivers) {
            if (held.engine != 0) {
                out.push_back({held.engine, &held.r});
            }
        }
        return out;
    }
    std::optional<Placed> receiver(std::uint32_t vrx) const override
    {
        const auto it = receivers.find(vrx);
        return it == receivers.end() || it->second.engine == 0
                   ? std::nullopt
                   : std::optional(Placed{it->second.engine, &it->second.r});
    }
    std::optional<std::uint32_t> vrx_of(std::uint64_t id) const override
    {
        for (const auto& [vrx, held] : receivers) {
            if (id != 0 && held.engine == id) {
                return vrx;
            }
        }
        return std::nullopt;
    }
    Answer<Receiver> change(std::uint32_t vrx,
                            const std::function<void(rpc::VrxParams&)>& edit) override
    {
        Held* held = find(vrx);
        if (held == nullptr) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        rpc::VrxParams params = held->r.params;
        edit(params);
        const auto done = same_filter(params, held->r.params)
                              ? change(*held, [&](rpc::VrxParams& p) { p = params; })
                              : recreate(*held, params);
        if (!done) {
            return std::unexpected(done.error());
        }
        receivers_dirty = true;
        return *done->receiver;
    }
    Answer<Receiver> open(rpc::VrxParams params, std::int64_t hz) override
    {
        params.center = hz - source.center_hz;
        const auto done = add_receiver(params, {});
        if (!done) {
            return std::unexpected(done.error());
        }
        return *done->receiver;
    }
    Status close(std::uint32_t vrx, std::string_view cause, std::string reason) override
    {
        Held* held = find(vrx);
        if (held == nullptr) {
            return fail("That receiver is gone.");
        }
        if (auto removed = connection->remove_vrx(held->engine); !removed) {
            return removed;
        }
        removed_later(vrx, held->r.hz, cause == "callEnded" ? "callEnded" : "engine",
                      std::move(reason));
        dropped.insert(held->engine);
        receivers.erase(vrx);
        receivers_dirty = true;
        return {};
    }
    void mark(std::uint32_t vrx, const std::function<void(Receiver&)>& edit) override
    {
        if (const auto it = receivers.find(vrx); it != receivers.end()) {
            edit(it->second.r);
            receivers_dirty = true;
        }
    }
    void refresh(std::uint32_t vrx) override
    {
        if (Held* held = find(vrx)) {
            refill(*held);
            receivers_dirty = true;
        }
    }
    void refresh_source() override
    {
        read_source();
        send_source();
    }
    void remember(std::optional<bool> spur, std::optional<bool> loop) override
    {
        spur_on = spur.value_or(spur_on);
        looping = loop.value_or(looping);
    }
    void show_detections(double min_confidence, double min_margin) override
    {
        least_confidence = min_confidence;
        least_margin = min_margin;
    }
    void want_passband(std::string_view who, std::uint32_t vrx, bool on) override
    {
        if (on) {
            passband_wanted[vrx].emplace(who);
        } else if (const auto it = passband_wanted.find(vrx); it != passband_wanted.end()) {
            it->second.erase(std::string(who));
            if (it->second.empty()) {
                passband_wanted.erase(it);
            }
        }
        apply_passbands();
    }
    Status want_decoder(std::string_view who, std::uint32_t vrx, const std::string& decoder,
                        bool on) override
    {
        Held* held = find(vrx);
        if (held == nullptr) {
            return fail("That receiver is gone.");
        }
        if (!on) {
            if (const auto it = decoders_wanted.find(vrx); it != decoders_wanted.end()) {
                it->second[decoder].erase(std::string(who));
                std::erase_if(it->second, [](const auto& entry) { return entry.second.empty(); });
                if (it->second.empty()) {
                    decoders_wanted.erase(it);
                }
            }
            apply_decoders();
            return {};
        }
        if (!held->decoding.contains(decoder)) {
            if (auto done = start_decoder(*held, decoder); !done) {
                return done;
            }
        }
        decoders_wanted[vrx][decoder].emplace(who);
        return {};
    }
    Feed wideband_feed(const std::string& decoder) override { return feed(0, 0, decoder); }
    void pass_transcript(const rpc::Transcript& transcript) override
    {
        const auto vrx = vrx_of(transcript.vrx);
        for (const auto& part : parts) {
            part->transcript(*this, vrx.value_or(0), transcript);
        }
    }
    std::vector<std::string> wanted_decoders(std::string_view who,
                                             std::uint32_t vrx) const override
    {
        std::vector<std::string> out;
        if (const auto it = decoders_wanted.find(vrx); it != decoders_wanted.end()) {
            for (const auto& [name, wanting] : it->second) {
                if (wanting.contains(std::string(who))) {
                    out.push_back(name);
                }
            }
        }
        return out;
    }
    void tell(std::string_view key, std::string whole, std::optional<std::string> change) override
    {
        emit([k = std::string(key), w = std::move(whole), c = std::move(change)](RadioEvents& e) {
            e.on_told(k, w, c);
        });
    }
    void untell(std::string_view key) override
    {
        emit([k = std::string(key)](RadioEvents& e) { e.on_untold(k); });
    }
    void say(std::string text) override
    {
        emit([t = std::move(text)](RadioEvents& e) { e.on_said(t); });
    }
    void image(ImageRows rows) override
    {
        emit([r = std::move(rows)](RadioEvents& e) { e.on_image(r); });
    }
    std::size_t images_waiting() const override { return image_bytes; }
    Later later() override
    {
        return [this, number = claim](std::function<void()> task) {
            lane.post([this, number, task = std::move(task)] {
                if (claim == number && connection && started) {
                    const rpc::CallDeadline deadline(kFastDeadline, true);
                    task();
                    settle();
                }
            });
        };
    }
    std::optional<std::string> kept(std::string_view name) const override
    {
        const auto known = devices.find(device);
        if (!known) {
            return std::nullopt;
        }
        const auto it = known->settings.find(std::string(name));
        return it == known->settings.end() ? std::nullopt : std::optional(it->second);
    }
    Status keep(std::string_view name, std::optional<std::string> json) override
    {
        return devices.set_setting(device, std::string(name), std::move(json));
    }
    const DesktopReaders& desktop() const override { return readers; }

    // ---- Commands

    [[nodiscard]] Part* part_of(std::string_view op) const
    {
        for (const auto& part : parts) {
            const auto operations = part->operations();
            if (std::ranges::find(operations, op, &Operation::op) != operations.end()) {
                return part.get();
            }
        }
        return nullptr;
    }

    [[nodiscard]] Answer<Outcome> run_any(const Command& c)
    {
        Part* part = part_of(c.op);
        if (part == nullptr) {
            return run(c);
        }
        if (!connection || !started) {
            return refuse(code::kNoEngine, "The engine is not running.");
        }
        return part->run(c, *this);
    }

    // On the lane, then on the jobs' thread, then here again.
    void do_job(std::uint64_t number, const Command& c, const Reply& reply)
    {
        const auto end = [this, reply](Answer<Outcome> outcome) {
            --owed;
            answer(reply, std::move(outcome));
        };
        if (!holds(number)) {
            end(refuse(code::kNoLease, "This device does not have the radio."));
            return;
        }
        if (!connection || !started) {
            end(refuse(code::kNoEngine, "The engine is not running."));
            return;
        }
        Answer<Part::Job> job = std::unexpected(Refusal{});
        {
            const rpc::CallDeadline deadline(kFastDeadline);
            job = part_of(c.op)->begin(c, *this);
        }
        settle();
        if (!job) {
            end(std::unexpected(job.error()));
            return;
        }
        jobs.post([this, number, c, end, who = holder, job = std::move(*job)] {
            Answer<std::string> done = refuse(code::kNoLease, "This device does not have the radio.");
            if (holds(number)) {
                const auto link = slow_connection(jobs_client, who);
                done = link ? job.work(**link)
                            : std::unexpected(engine_refusal(link.error()));
            }
            lane.post([this, number, c, end, done = std::move(done), after = job.after] {
                if (claim != number || !connection || !started) {
                    end(refuse(code::kNoEngine, "The engine is not running."));
                    return;
                }
                const rpc::CallDeadline deadline(kFastDeadline);
                Answer<Outcome> outcome =
                    after  ? after(done, *this)
                    : done ? Answer<Outcome>(Outcome{.json = *done})
                           : std::unexpected(done.error());
                end(outcome);
                if (outcome) {
                    for (const auto& part : parts) {
                        part->commanded(*this, c, *outcome);
                    }
                }
                settle();
            });
        });
    }

    [[nodiscard]] Answer<Outcome> run(const Command& c)
    {
        const std::string& op = c.op;
        if (!connection) {
            return refuse(code::kNoEngine, "The engine is not running.");
        }
        if (op == "engineInfo") {
            if (const auto info = connection->info()) {
                engine.info = *info;
            } else {
                return refused(info);
            }
            return Outcome{.json = engine_info_json(engine)};
        }
        if (!source.open) {
            return refuse(code::kNoSource, "No radio is open.");
        }
        if (op == "setCenter") {
            return set_center(*c.get_i64("hz"));
        }
        if (op == "setGain") {
            const std::string stage = *c.get_string("stage");
            const auto granted = connection->set_source_gain(stage, *c.get_double("db"));
            if (!granted) {
                return refused(granted);
            }
            read_source();
            return Outcome{.json = JsonObject()
                                       .add_string("stage", stage)
                                       .add_double("grantedDb", *granted)
                                       .str()};
        }
        if (op == "setGainAuto") {
            const std::string stage = *c.get_string("stage");
            const bool on = *c.get_bool("on");
            if (const auto set = connection->set_source_gain_auto(stage, on); !set) {
                return std::unexpected(engine_refusal(set.error()));
            }
            read_source();
            return Outcome{
                .json = JsonObject().add_string("stage", stage).add_bool("on", on).str()};
        }
        if (op == "addVrx") {
            return add_receiver(c);
        }

        const auto vrx = static_cast<std::uint32_t>(*c.get_i64("vrx"));
        Held* held = find(vrx);
        if (held == nullptr) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        if (op == "removeVrx") {
            if (const auto removed = connection->remove_vrx(held->engine); !removed) {
                return std::unexpected(engine_refusal(removed.error()));
            }
            Outcome out{.receiver = held->r};
            removed_later(vrx, held->r.hz, "client", {});
            dropped.insert(held->engine);
            receivers.erase(vrx);
            return out;
        }
        if (op == "tune") {
            const std::int64_t hz = *c.get_i64("hz");
            return change(*held,
                          [&](rpc::VrxParams& p) { p.center = hz - source.center_hz; });
        }
        if (op == "setSquelch") {
            const double dbfs = *c.get_double("dbfs");
            return change(*held, [&](rpc::VrxParams& p) { p.squelch_dbfs = dbfs; });
        }
        if (op == "setAgc") {
            return change(*held, [&](rpc::VrxParams& p) {
                p.agc_enabled = *c.get_bool("on");
                p.agc_attack_ms =
                    given(c, "attackMs") ? *c.get_double("attackMs") : p.agc_attack_ms;
                p.agc_decay_ms = given(c, "decayMs") ? *c.get_double("decayMs") : p.agc_decay_ms;
            });
        }
        rpc::VrxParams params = held->r.params;
        if (op == "setMode") {
            const rpc::Demod mode = *mode_from(*c.get_string("mode"));
            if (mode != params.demod) {
                params.demod = mode;
                params.bandwidth = 0;
                params.passband_low = params.passband_high = 0;
            }
            return recreate(*held, params);
        }
        if (op == "setBandwidth") {
            params.bandwidth = *c.get_i64("hz");
            params.passband_low = params.passband_high = 0;
            return recreate(*held, params);
        }
        if (op == "setEdges") {
            params.passband_low = *c.get_i64("lowHz");
            params.passband_high = *c.get_i64("highHz");
            return recreate(*held, params);
        }
        return refuse(code::kUnknownOp, "This gateway does not know that command.");
    }

    [[nodiscard]] Answer<Outcome> add_receiver(const Command& c)
    {
        rpc::VrxParams params;
        params.timeshift_replay = c.get_bool("replay").value_or(false);
        params.center = *c.get_i64("hz") - source.center_hz;
        params.bandwidth = 0;
        if (given(c, "mode")) {
            params.demod = *mode_from(*c.get_string("mode"));
        }
        if (given(c, "bandwidthHz")) {
            params.bandwidth = *c.get_i64("bandwidthHz");
        }
        if (given(c, "lowHz") && given(c, "highHz")) {
            params.passband_low = *c.get_i64("lowHz");
            params.passband_high = *c.get_i64("highHz");
        }
        if (given(c, "squelchDbfs")) {
            params.squelch_dbfs = *c.get_double("squelchDbfs");
        }
        if (const auto noise = object_arg(c, "noise")) {
            if (auto wrong = apply_noise(*noise, params)) {
                return std::unexpected(std::move(*wrong));
            }
        }
        std::optional<std::uint32_t> n;
        if (given(c, "n")) {
            n = static_cast<std::uint32_t>(*c.get_i64("n"));
        }
        if (params.timeshift_replay && source.open) {
            const auto shift = connection->timeshift(std::nullopt);
            if (!shift) {
                return refused(shift);
            }
            if (!shift->replaying) {
                return refuse(code::kRefused, "There is no replay to put a receiver on.");
            }
        }
        return add_receiver(params, n);
    }

    [[nodiscard]] Answer<Outcome> add_receiver(rpc::VrxParams params, std::optional<std::uint32_t> n)
    {
        if (!source.open) {
            return refuse(code::kNoSource, "No radio is open.");
        }
        if (receivers.size() >= ui::kMaxReceivers) {
            return refuse(code::kRefused,
                          std::format("There are {} receivers, which is the most there can be.",
                                      receivers.size()));
        }
        const auto id = add(params);
        if (!id) {
            return refused(id);
        }
        Held& held = learn(*id, "client", n);
        held.r.params = params;
        refill(held);
        receivers_dirty = true;
        return Outcome{.receiver = held.r};
    }

    [[nodiscard]] Answer<Outcome> set_center(std::int64_t hz)
    {
        if (!source.can_retune) {
            return refuse(code::kRefused, "This source cannot be tuned.");
        }
        if (source.high_hz > source.low_hz && (hz < source.low_hz || hz > source.high_hz)) {
            return refuse(code::kRefused,
                          std::format("The tuner goes from {} to {}.", megahertz(source.low_hz),
                                      megahertz(source.high_hz)));
        }
        tuning->moving = true;
        const auto moved = connection->retune_source(hz);
        // Asked after the move, so everything from this sample on was received
        // at the new centre.
        if (const auto stats = connection->source_stats()) {
            tuning->from = stats->write_index;
        }
        read_source();
        tuning->moving = false;
        if (!moved) {
            return refused(moved);
        }

        Outcome out;
        out.granted_hz = moved->granted_hz;
        for (const rpc::RetuneRemoval& r : moved->removed) {
            if (Held* held = by_engine(r.id)) {
                out.removed.push_back(held->r);
                removed_later(held->r.vrx, held->r.hz,
                              r.cause == rpc::RetuneCause::OutsideSpan ? "outsideSpan" : "engine",
                              engine_sentence(r.reason, "The engine removed it."));
                dropped.insert(r.id);
                receivers.erase(held->r.vrx);
            }
        }
        // The rest kept their frequency, so their offsets are new.
        for (auto& [vrx, held] : receivers) {
            if (held.engine != 0) {
                refill(held);
            }
        }
        return out;
    }

    void do_command(std::uint64_t number, const Command& c, const std::vector<Reply>& replies)
    {
        owed -= replies.size();
        if (!holds(number)) {
            for (const Reply& reply : replies) {
                answer(reply, refuse(code::kNoLease, "This device does not have the radio."));
            }
            return;
        }
        const rpc::CallDeadline deadline(kFastDeadline);
        auto outcome = run_any(c);
        if (connection) {
            send_source();
            send_receivers();
        }
        for (const Reply& reply : replies) {
            answer(reply, outcome);
        }
        flush_after();
        if (connection && started && outcome) {
            for (const auto& part : parts) {
                part->commanded(*this, c, *outcome);
            }
        }
        settle();
        if (connection && connection->disconnected()) {
            on_gone();
        }
    }

    // ---- Polling

    void do_tick()
    {
        if (!connection) {
            return;
        }
        if (connection->disconnected()) {
            on_gone();
            return;
        }
        // One stalled call costs one deadline, not one for each thing asked.
        const rpc::CallDeadline deadline(rpc::kPollDeadline, true);
        const auto now = Clock::now();
        const auto due = [now](Clock::time_point& next, std::chrono::milliseconds every) {
            if (now < next) {
                return false;
            }
            next = now + every - 20ms;  // the ticks are not exact
            return true;
        };

        apply_spectrum();
        const bool second = due(second_due, 1000ms);
        if (interest.meter || second) {
            const bool all = due(meters_due, 250ms) || second;
            std::vector<MeterItem> items;
            for (auto& [vrx, held] : receivers) {
                if (held.engine == 0 || (!all && vrx != interest.lead)) {
                    continue;
                }
                if (const auto s = connection->vrx_status(held.engine)) {
                    fill(held, *s);
                    items.push_back({vrx, s->level_dbfs, s->squelch_open, s->audio_dropped});
                }
            }
            if (interest.meter && !items.empty()) {
                emit([items = std::move(items)](RadioEvents& e) { e.on_meter(items); });
            }
            send_receivers();
        }
        if (second) {
            read_source();
            send_source();
            apply_sound();
            apply_passbands();
            apply_decoders();
            if (source.open) {
                if (const auto stats = connection->source_stats()) {
                    emit([s = *stats, on = spur_on,
                          lost = frames_dropped ? std::optional(frames_dropped->load())
                                                : std::nullopt](RadioEvents& e) {
                        e.on_stats(s, on, lost);
                    });
                }
            }
        }
        const bool parts_want =
            started && std::ranges::any_of(parts, [](const auto& p) { return p->wants_detections(); });
        if ((interest.detections || parts_want) && source.open && due(detections_due, 500ms)) {
            auto list = connection->detections(0.0, 0.0);
            if (list) {
                place_in_band(*list, source.center_hz, source.rate_hz);
            }
            const auto stats = connection->source_stats();
            const std::uint64_t at = stats ? stats->write_index : 0;
            if (list && parts_want) {
                for (const auto& part : parts) {
                    if (part->wants_detections()) {
                        part->detections(*this, *list, at);
                    }
                }
            }
            if (interest.detections && (list || !rpc::timed_out(list.error()))) {
                auto shown = list;
                if (shown) {
                    const auto cut = std::erase_if(shown->detections, [&](const rpc::Detection& d) {
                        return d.confidence < least_confidence ||
                               d.margin_confidence < least_margin;
                    });
                    shown->total -= static_cast<decltype(shown->total)>(
                        std::min<std::uint64_t>(shown->total, cut));
                }
                emit([shown, at](RadioEvents& e) { e.on_detections(shown, at); });
            }
        }
        if (started) {
            for (const auto& part : parts) {
                part->tick(*this, now);
            }
        }
        settle();
    }

    // ---- The slow thread

    // Its own connection, under the same name, so it is in the same lease and
    // a call that takes a minute holds nobody up.
    [[nodiscard]] Expected<rpc::Client*> slow_connection(ClientPtr& mine, const std::string& who)
    {
        if (!mine || mine->disconnected()) {
            mine.reset();
            auto made = config.connect(rpc::LoginMode::Claim, who);
            if (!made) {
                return std::unexpected(made.error());
            }
            mine = std::move(*made);
        }
        return mine.get();
    }

    // Closes what is open and opens uri, or nothing when it is empty.
    // What to give the engine for an address a client named.
    [[nodiscard]] Answer<std::string> address_for(std::uint64_t number, const std::string& uri,
                                                  const StatedValues& stated)
    {
        auto wrong = check_source_uri(uri);
        if (!wrong) {
            if (stated.any()) {
                return refuse(code::kRefused,
                              "centerHz, sampleRate and format are for a recording only.");
            }
            return uri;
        }
        if (holds(number) && connection && started) {
            for (const auto& part : parts) {
                if (auto address = part->source_address(*this, uri, stated)) {
                    return std::move(*address);
                }
            }
        }
        return std::unexpected(std::move(*wrong));
    }

    void do_open(std::uint64_t number, const std::string& who, const std::string& uri,
                 const Reply& reply)
    {
        // It may have waited a minute behind another one, and whoever asked may
        // have lost the radio since.
        Status done = fail("This device does not have the radio.");
        bool closed = false;
        if (holds(number)) {
            const auto link = slow_connection(slow_client, who);
            if (!link) {
                done = std::unexpected(link.error());
            } else {
                done = (*link)->close_source();
                closed = done.has_value();
                if (closed && !uri.empty()) {
                    done = holds(number) ? (*link)->open_source(uri)
                                         : fail("This device does not have the radio.");
                }
            }
        }
        lane.post([this, number, uri, done, closed, reply] {
            --owed;
            closing = false;
            if (claim != number || !connection) {
                answer(reply, refuse(code::kNoEngine, "The engine is not running."));
                return;
            }
            if (!closed) {
                // The radio and its receivers are as they were.
                answer(reply, std::unexpected(engine_refusal(done.error())));
                return;
            }
            const rpc::CallDeadline deadline(kFastDeadline);
            // The engine takes them all with the source, and says so in its own
            // time.
            for (const auto& [vrx, held] : receivers) {
                if (held.engine != 0) {
                    dropped.insert(held.engine);
                }
                removed_later(vrx, held.r.hz, "sourceClosed", "The radio was closed.");
            }
            receivers.clear();
            read_source();
            if (uri.empty() && done) {
                const std::lock_guard lock(last_mutex);
                last_uri = std::string();
            }
            // One the engine opened by itself while the source was new.
            if (const auto ids = connection->vrx_ids()) {
                for (const std::uint64_t id : *ids) {
                    if (const auto status = connection->vrx_status(id)) {
                        dropped.erase(id);
                        fill(learn(id, opened_by(status->owner_kind, status->owner_name), {}),
                             *status);
                    }
                }
            }
            send_source();
            send_receivers();
            if (done) {
                answer(reply,
                       Outcome{.json = uri.empty() ? "{}" : source_fields(source).str()});
            } else {
                answer(reply, std::unexpected(engine_refusal(done.error())));
            }
            settle();
        });
    }
};

// ---- The loop's side ---------------------------------------------------------------------

Radio::Radio(RadioConfig config, Post post, RadioEvents& events, Parts parts, DeviceStore& devices,
             DesktopReaders desktop)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(post), events, std::move(parts),
                                   devices, std::move(desktop)))
{
}

Radio::~Radio()
{
    impl_->ticket->alive = false;
}

void Radio::join()
{
    impl_->lane.stop();
    impl_->slow.stop();
    impl_->jobs.stop();
}

const Operation* Radio::operation(std::string_view op) const
{
    const auto in = [op](std::span<const Operation> operations) -> const Operation* {
        const auto it = std::ranges::find(operations, op, &Operation::op);
        return it == operations.end() ? nullptr : &*it;
    };
    const Part* part = impl_->part_of(op);
    return in(part != nullptr ? part->operations() : base_operations());
}

void Radio::claim(rpc::LoginMode mode, std::string holder, std::string device, bool keep)
{
    const std::uint64_t number = ++impl_->ticket->now;
    impl_->new_wishes();
    impl_->lane.post([i = impl_.get(), number, mode, who = std::move(holder),
                      id = std::move(device), keep]() mutable {
        i->do_claim(number, mode, std::move(who), std::move(id), keep);
    });
}

void Radio::release()
{
    const std::uint64_t number = ++impl_->ticket->now;
    impl_->new_wishes();
    impl_->lane.post([i = impl_.get(), number] {
        i->leave();
        i->claim = number;
        i->receivers.clear();
        i->rings.clear();
        i->wishes.clear();
        i->interest = {};
        i->drop_client();
        i->forget_choices();
        i->device.clear();
    });
}

void Radio::look()
{
    if (std::exchange(impl_->looking, true)) {
        return;
    }
    impl_->slow.post([i = impl_.get()] {
        rpc::LeaseStatus status;
        {
            const rpc::CallDeadline deadline(rpc::kPollDeadline);
            if (const auto observer = i->config.observe()) {
                status = (*observer)->lease_status().value_or(status);
            }
        }
        i->post([i, t = i->ticket, status] {
            if (t->alive) {
                i->looking = false;
                i->events.on_seen(status);
            }
        });
    });
}

void Radio::command(base::Command command, Reply reply)
{
    Impl& i = *impl_;
    // The one command that can be megabytes, so only one waits at a time.
    if (command.op == "importMemories") {
        if (i.importing) {
            reply(refuse(code::kBusy, "The last import is still running."));
            return;
        }
        i.importing = true;
        reply = [&i, to = std::move(reply)](Answer<Outcome> outcome) {
            i.importing = false;
            to(std::move(outcome));
        };
    }
    if (!i.owe(reply)) {
        return;
    }
    const std::uint64_t number = i.ticket->now;
    if (command.op == "openSource" || command.op == "closeSource") {
        std::string uri;
        StatedValues stated;
        if (command.op == "openSource") {
            uri = *command.get_string("uri");
            if (given(command, "centerHz")) {
                stated.center_hz = *command.get_i64("centerHz");
            }
            if (given(command, "sampleRate")) {
                stated.rate = *command.get_i64("sampleRate");
            }
            if (given(command, "format")) {
                stated.format = *command.get_string("format");
            }
        }
        i.lane.post([&i, number, uri, stated, reply]() mutable {
            if (!uri.empty()) {
                auto address = i.address_for(number, uri, stated);
                if (!address) {
                    --i.owed;
                    i.answer(reply, std::unexpected(std::move(address.error())));
                    return;
                }
                uri = std::move(*address);
            }
            i.closing = true;
            i.slow.post([&i, number, who = i.holder, uri, reply] {
                i.do_open(number, who, uri, reply);
            });
        });
        return;
    }

    if (i.part_of(command.op) != nullptr && operation(command.op)->slow) {
        i.lane.post([&i, number, c = std::move(command), reply] { i.do_job(number, c, reply); });
        return;
    }

    std::string key;
    if (command.op == "tune") {
        key = "tune " + std::to_string(*command.get_i64("vrx"));
    } else if (command.op == "setCenter") {
        key = "center";
    }
    auto entry = std::make_shared<Impl::Waiting>();
    {
        const std::lock_guard lock(i.waiting_mutex);
        if (!key.empty()) {
            if (const auto it = i.waiting.find(key); it != i.waiting.end()) {
                it->second->command = std::move(command);
                it->second->replies.push_back(std::move(reply));
                return;
            }
        }
        // A tune does not move past any other command, nor one centre past the
        // tunes sent before it.
        std::erase_if(i.waiting, [&](const auto& w) {
            return key.empty() || (key == "center") != (w.first == "center");
        });
        entry->command = std::move(command);
        entry->replies.push_back(std::move(reply));
        if (!key.empty()) {
            i.waiting[key] = entry;
        }
    }
    i.lane.post([&i, number, key, entry] {
        {
            const std::lock_guard lock(i.waiting_mutex);
            if (const auto it = i.waiting.find(key);
                it != i.waiting.end() && it->second == entry) {
                i.waiting.erase(it);
            }
        }
        i.do_command(number, entry->command, entry->replies);
    });
}

void Radio::list_sources(
    std::function<void(Answer<std::vector<rpc::SourceDescriptor>>)> reply)
{
    Impl& i = *impl_;
    if (!i.owe(reply)) {
        return;
    }
    i.lane.post([&i, number = i.ticket->now.load(), reply = std::move(reply)] {
        i.slow.post([&i, number, who = i.holder, reply] {
            --i.owed;
            Answer<std::vector<rpc::SourceDescriptor>> out;
            if (!i.holds(number)) {
                out = refuse(code::kNoLease, "This device does not have the radio.");
            } else if (const auto link = i.slow_connection(i.slow_client, who); !link) {
                out = std::unexpected(engine_refusal(link.error()));
            } else if (auto list = (*link)->list_sources()) {
                out = std::move(*list);
            } else {
                out = std::unexpected(engine_refusal(list.error()));
            }
            i.post([t = i.ticket, reply, out = std::move(out)] {
                if (t->alive) {
                    reply(out);
                }
            });
        });
    });
}

void Radio::restart_engine(Reply reply)
{
    Impl& i = *impl_;
    if (!i.config.owns_engine || !i.config.owns_engine()) {
        reply(refuse(code::kRefused, "The engine was started by something else."));
        return;
    }
    if (!i.owe(reply)) {
        return;
    }
    i.slow.post([&i, number = i.ticket->now.load(), reply = std::move(reply)] {
        --i.owed;
        if (!i.holds(number)) {
            i.answer(reply, refuse(code::kNoLease, "This device does not have the radio."));
            return;
        }
        i.slow_client.reset();
        i.config.restart_engine();
        i.answer(reply, Outcome{});
    });
}

void Radio::end_engine(std::string holder, std::function<void(const base::EngineEnd&)> reply)
{
    // The link may answer after this object has gone, so nothing of it is kept
    // but the ticket that says so.
    auto done = [post = impl_->post, t = impl_->ticket,
                 reply = std::move(reply)](base::EngineEnd end) {
        post([t, reply, end = std::move(end)] {
            if (t->alive) {
                reply(end);
            }
        });
    };
    if (impl_->config.end_engine) {
        impl_->config.end_engine(std::move(holder), std::move(done));
    } else {
        done({});
    }
}

void Radio::attend(bool connected)
{
    if (impl_->config.attend) {
        impl_->config.attend(connected);
    }
}

void Radio::choose_high_rate_audio(std::optional<bool> own)
{
    if (impl_->config.choose_high_rate_audio) {
        impl_->config.choose_high_rate_audio(own);
    }
}

std::optional<bool> Radio::high_rate_audio() const
{
    return impl_->config.high_rate_audio ? impl_->config.high_rate_audio() : std::nullopt;
}

void Radio::stream_stats(std::function<void(Answer<StreamStats>)> reply)
{
    Impl& i = *impl_;
    if (!i.owe(reply)) {
        return;
    }
    i.lane.post([&i, reply = std::move(reply)] {
        --i.owed;
        const rpc::CallDeadline deadline(kFastDeadline, true);
        std::vector<std::string> audio;
        std::vector<std::string> decoders;
        for (const auto& [vrx, held] : i.receivers) {
            if (!i.connection || held.engine == 0) {
                continue;
            }
            for (const std::string& name : held.decoding) {
                if (const auto s = i.connection->decoded_stats(held.engine, name)) {
                    decoders.push_back(JsonObject()
                                           .add_u64("vrx", vrx)
                                           .add_string("decoder", name)
                                           .add_u64("messagesDropped", s->messages_dropped)
                                           .add_u64("backlog", s->backlog)
                                           .str());
                }
            }
            if (!held.hearing) {
                continue;
            }
            if (const auto s = i.connection->audio_stats(held.engine)) {
                audio.push_back(JsonObject()
                                    .add_u64("vrx", vrx)
                                    .add_u64("framesDropped", s->frames_dropped)
                                    .add_u64("dropEvents", s->drop_events)
                                    .add_u64("backlogFrames", s->backlog_frames)
                                    .add_u64("bufferMs", held.buffer_ms)
                                    .str());
            }
        }
        i.post([t = i.ticket, reply,
                out = StreamStats{json_list(audio), json_list(decoders)}] {
            if (t->alive) {
                reply(out);
            }
        });
    });
}

void Radio::set_images_waiting(std::size_t bytes) { impl_->image_bytes = bytes; }

void Radio::set_interest(const Interest& interest)
{
    if (!impl_->next_interest->put(interest)) {
        return;
    }
    impl_->lane.post([i = impl_.get(), box = impl_->next_interest] {
        i->interest = *box->take();
        const rpc::CallDeadline deadline(rpc::kPollDeadline);
        i->apply_spectrum();
    });
}

void Radio::set_sound(Rings rings)
{
    if (!impl_->next_rings->put(rings)) {
        return;
    }
    impl_->lane.post([i = impl_.get(), box = impl_->next_rings] {
        const Rings rings = *box->take();
        // A receiver given another ring has to write into that one.
        for (auto& [vrx, held] : i->receivers) {
            const auto before = i->rings.find(vrx);
            const auto after = rings.find(vrx);
            if (i->connection && held.hearing && before != i->rings.end() && after != rings.end() &&
                before->second != after->second) {
                i->connection->unsubscribe_audio(held.engine);
                held.hearing = false;
            }
        }
        i->rings = rings;
        const rpc::CallDeadline deadline(rpc::kPollDeadline);
        i->apply_sound();
    });
}

void Radio::set_passbands(PassbandWishes wishes)
{
    if (!impl_->next_wishes->put(wishes)) {
        return;
    }
    impl_->lane.post([i = impl_.get(), box = impl_->next_wishes] {
        i->wishes = *box->take();
        const rpc::CallDeadline deadline(rpc::kPollDeadline);
        i->apply_passbands();
        if (i->connection) {
            i->send_receivers();
        }
    });
}

void Radio::tick()
{
    if (impl_->ticking->exchange(true)) {
        return;
    }
    impl_->lane.post([i = impl_.get()] {
        i->do_tick();
        *i->ticking = false;
    });
}

std::string Radio::address_of(const SourceState& source)
{
    if (source.backend == "synthetic") {
        return source.uri;
    }
    ui::RadioMemory memory;
    memory.centre_hz = source.center_hz;
    memory.rate = source.rate_hz;
    if (!source.gains.empty()) {
        memory.gain_auto = source.gains.front().in_force_auto;
        memory.gain_db = source.gains.front().in_force_db;
    }
    return ui::restore_radio_uri(source.uri, memory, std::nullopt);
}

void Radio::reopen(rpc::Client& client)
{
    std::string uri;
    {
        const std::lock_guard lock(impl_->last_mutex);
        if (impl_->last_uri) {
            uri = *impl_->last_uri;
        } else if (impl_->config.first_source) {
            uri = impl_->config.first_source();
        }
    }
    if (!uri.empty()) {
        // Nothing to do about a radio that was unplugged: the client sees that
        // none is open and can choose another.
        static_cast<void>(client.open_source(uri));
    }
}

}  // namespace revenant::gateway
