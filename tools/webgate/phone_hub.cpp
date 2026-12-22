#include "tools/webgate/phone_hub.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <random>
#include <utility>
#include <vector>

#include "tools/webgate/dispatch.h"
#include "tools/webgate/protocol.h"

namespace revenant::webgate {

namespace {

[[nodiscard]] std::string_view state_name(LinkState state)
{
    switch (state) {
        case LinkState::Starting: return "starting";
        case LinkState::Waiting: return "waiting";
        case LinkState::Up: return "up";
        case LinkState::Refused: return "refused";
    }
    return "waiting";
}

// 128 bits, hex. std::random_device on MSVC draws from the OS generator
// (rand_s), so the token cannot be guessed from earlier ones; it is what
// stands between another LAN client and someone's detached session.
[[nodiscard]] std::string new_token()
{
    std::random_device device;
    std::string out;
    constexpr char kHex[] = "0123456789abcdef";
    for (int word = 0; word < 4; ++word) {
        auto value = static_cast<std::uint32_t>(device());
        for (int nibble = 0; nibble < 8; ++nibble) {
            out.push_back(kHex[value & 0xFU]);
            value >>= 4U;
        }
    }
    return out;
}

constexpr auto kProbeInterval = std::chrono::seconds(1);

// A call on a client whose connection has gone fails at once with
// Disconnected; anything else (an engine that answered with an error) means
// the connection works.
[[nodiscard]] bool connection_dead(rpc::Client& client)
{
    // Runs on the event loop: a known drop answers without a call.
    if (client.disconnected()) {
        return true;
    }
    const auto info = client.info();
    return !info && info.error().category == ErrorCategory::Disconnected;
}

[[nodiscard]] std::string lost_entry(std::uint64_t vrx, const std::string& reason)
{
    return JsonObject().add_u64("vrx", vrx).add_string("reason", reason).str();
}

[[nodiscard]] std::string json_array(const std::vector<std::string>& items)
{
    std::string out = "[";
    for (const auto& item : items) {
        if (out.size() > 1) {
            out += ',';
        }
        out += item;
    }
    return out + "]";
}

[[nodiscard]] std::string lease_held_event(const std::string& holder)
{
    return event("lease", JsonObject().add_string("state", "held").add_string("holder", holder));
}

[[nodiscard]] std::string lease_lost_event(const std::string& holder)
{
    return event("lease", JsonObject().add_string("state", "lost").add_string("holder", holder));
}

[[nodiscard]] std::string taken_over_sentence(const std::string& holder)
{
    return "Taken over by " + holder;
}

}  // namespace

std::string phone_holder(std::string_view peer)
{
    return "phone " + std::string(peer.empty() ? "at an unknown address" : peer) + " via webgate";
}

std::optional<LeaseRefusal> parse_lease_refusal(std::string_view message)
{
    // The client may put its own words in front of the engine's.
    constexpr std::string_view kMark = "in use: ";
    constexpr std::string_view kSince = " since ";
    const auto at = message.find(kMark);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view rest = message.substr(at + kMark.size());
    // rfind, because a holder's own text may contain " since ".
    const auto since = rest.rfind(kSince);
    if (since == std::string_view::npos) {
        return std::nullopt;
    }
    return LeaseRefusal{std::string(rest.substr(0, since)),
                        std::string(rest.substr(since + kSince.size())),
                        std::string(message.substr(at))};
}

std::string engine_starting_event()
{
    return event("engine", JsonObject().add_string("state", "starting"));
}

std::string link_event(LinkState state, const std::string& detail)
{
    return event("link",
                 JsonObject().add_string("state", state_name(state)).add_string("detail", detail));
}

PhoneHub::PhoneHub(Strand& strand, StreamsConfig base, HubTiming timing, NewSession new_session)
    : strand_(strand), base_(std::move(base)), timing_(timing), new_session_(std::move(new_session))
{
    // Every phone this hub makes copies base_, so they all share one cache.
    if (!base_.frame_levels) {
        base_.frame_levels = std::make_shared<FrameLevelsCache>();
    }
}

PhoneHub::~PhoneHub()
{
    *alive_ = false;
    clear();
}

std::chrono::steady_clock::time_point PhoneHub::now() const
{
    return base_.clock ? base_.clock() : std::chrono::steady_clock::now();
}

bool PhoneHub::make_room()
{
    while (residents_.size() >= timing_.max_residents) {
        auto oldest = residents_.end();
        for (auto it = residents_.begin(); it != residents_.end(); ++it) {
            if (!it->second->connection &&
                (oldest == residents_.end() ||
                 it->second->detached_at < oldest->second->detached_at)) {
                oldest = it;
            }
        }
        if (oldest == residents_.end()) {
            return false;
        }
        residents_.erase(oldest);
    }
    return true;
}

PhoneHub::Resident& PhoneHub::seat(std::uint64_t id, std::unique_ptr<rpc::Client> client,
                                   std::string holder)
{
    // Seating subscribes and reads the engine's state, on the event loop;
    // see text() for why it waits once.
    const rpc::CallDeadline once(kLoopCommandDeadline, true);
    static_cast<void>(make_room());
    auto resident = std::make_unique<Resident>();
    resident->token = new_token();
    resident->holder = std::move(holder);
    resident->session = std::make_unique<PhoneSession>(std::move(client));
    // The detection bar starts where the desktop's is. A phone that has moved
    // its slider sends its own on connecting, which replaces this.
    if (base_.desktop_settings) {
        if (const auto bar = base_.desktop_settings().confidence_bar) {
            resident->session->set_min_confidence(*bar);
        }
    }
    auto& connection = connections_.at(id);
    resident->streams =
        std::make_unique<PhoneStreams>(*resident->session, connection.socket, strand_, base_);
    resident->connection = id;
    Resident& raw = *resident;
    residents_.emplace(resident->token, std::move(resident));
    watch_lease(raw);

    // Anything the connection was still sending of its own goes first.
    for (auto& text : connection.outbox) {
        raw.streams->send_event(std::move(text));
    }
    connection.outbox.clear();
    connection.resident = &raw;
    connection.refusal.clear();
    raw.streams->send_event(lease_held_event(raw.holder));
    raw.streams->send_event(event("hello", JsonObject().add_string("resume", raw.token)));
    raw.streams->start();
    raw.streams->send_event(link_event(link_state_, link_detail_));
    return raw;
}

std::uint64_t PhoneHub::connect(PhoneSocket& socket, std::unique_ptr<rpc::Client> client,
                                std::string holder)
{
    const auto id = next_connection_++;
    const auto t = now();
    Connection connection;
    connection.socket = &socket;
    connection.last_heard = t;
    connection.last_ping = t;
    connection.holder = holder;
    connections_[id] = std::move(connection);
    seat(id, std::move(client), std::move(holder));
    return id;
}

std::uint64_t PhoneHub::connect_refused(PhoneSocket& socket, std::string holder,
                                        const std::string& refusal)
{
    const auto id = next_connection_++;
    const auto t = now();
    Connection connection;
    connection.socket = &socket;
    connection.last_heard = t;
    connection.last_ping = t;
    connection.holder = std::move(holder);
    const auto parsed = parse_lease_refusal(refusal);
    connection.refusal = parsed ? parsed->message : refusal;
    connections_[id] = std::move(connection);

    JsonObject fields;
    fields.add_string("state", "inUse");
    fields.add_string("holder", parsed ? parsed->holder : std::string());
    fields.add_string("since", parsed ? parsed->since : std::string());
    fields.add_string("message", parsed ? parsed->message : refusal);
    send_bare(id, event("lease", fields));
    send_bare(id, link_event(link_state_, link_detail_));
    return id;
}

Expected<std::uint64_t> PhoneHub::admit(PhoneSocket& socket, const std::string& holder)
{
    if (!new_session_) {
        Error none;
        none.message = "this gateway has no engine connection to give";
        return std::unexpected(none);
    }
    auto client = new_session_(rpc::LoginMode::Claim, holder);
    if (client) {
        return connect(socket, std::move(*client), holder);
    }
    if (parse_lease_refusal(client.error().message)) {
        return connect_refused(socket, holder, client.error().message);
    }
    return std::unexpected(client.error());
}

void PhoneHub::send_bare(std::uint64_t id, std::string json)
{
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }
    if (it->second.resident != nullptr) {
        it->second.resident->streams->send_event(std::move(json));
        return;
    }
    it->second.outbox.push_back(std::move(json));
    flush(id);
}

void PhoneHub::flush(std::uint64_t id)
{
    const auto it = connections_.find(id);
    if (it == connections_.end() || it->second.resident != nullptr || it->second.outbox.empty()) {
        return;
    }
    auto& connection = it->second;
    // One send at a time, as kj requires; the next goes when this one is done.
    // By id, because the connection may be gone or seated by then.
    if (connection.socket->busy()) {
        connection.socket->when_idle([this, id] { flush(id); });
        return;
    }
    OutgoingMessage message;
    message.kind = OutgoingMessage::Kind::Text;
    message.text = std::move(connection.outbox.front());
    connection.outbox.pop_front();
    connection.socket->send(std::move(message), [this, id] { flush(id); });
}

void PhoneHub::watch_lease(Resident& resident)
{
    // Arrives on the client's own thread, so it only posts. The session's
    // address names which resident it was: a rebuilt session is a new
    // client with its own callback, and the old one's late notice must not
    // take the new one down.
    const PhoneSession* session = resident.session.get();
    std::weak_ptr<bool> alive = alive_;
    std::string token = resident.token;
    resident.session->client().on_lease_lost(
        [this, alive, session, token](const std::string& new_holder) {
            strand_.post([this, alive, session, token, new_holder] {
                const auto live = alive.lock();
                if (!live || !*live) {
                    return;
                }
                const auto it = residents_.find(token);
                if (it == residents_.end() || it->second->session.get() != session) {
                    return;
                }
                lose(token, new_holder);
            });
        });
}

void PhoneHub::lose(const std::string& token, const std::string& holder)
{
    const auto it = residents_.find(token);
    if (it == residents_.end()) {
        return;
    }
    Resident& resident = *it->second;
    if (resident.connection) {
        const auto id = *resident.connection;
        if (const auto c = connections_.find(id); c != connections_.end()) {
            // Whatever the streams had not sent yet still goes, ahead of the
            // news, so nothing the phone was told arrives after it.
            auto pending = resident.streams->take_texts();
            resident.streams->detach();
            auto& connection = c->second;
            connection.resident = nullptr;
            connection.holder = resident.holder;
            connection.refusal = taken_over_sentence(holder);
            for (auto& text : pending) {
                connection.outbox.push_back(std::move(text));
            }
            connection.outbox.push_back(lease_lost_event(holder));
            flush(id);
        }
    }
    std::fprintf(stderr, "revenant-webgate: %s lost the engine to %s\n", resident.holder.c_str(),
                 holder.c_str());
    residents_.erase(it);
}

void PhoneHub::settle_losses()
{
    auto losses = std::move(pending_losses_);
    pending_losses_.clear();
    for (const auto& [token, holder] : losses) {
        lose(token, holder);
    }
}

void PhoneHub::text(std::uint64_t id, std::string_view text)
{
    // A command on the event loop waits once, and for kLoopCommandDeadline at
    // most: the first call the engine does not answer fails the command with
    // an error reply, and the rest of what it would have asked fails at once.
    // The commands that may legitimately take longer go to the work runner
    // below instead.
    const rpc::CallDeadline once(kLoopCommandDeadline, true);
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }
    auto& connection = it->second;
    connection.last_heard = now();
    auto command = parse_command(text);
    if (command && command->op == "pong") {
        return;
    }
    if (connection.taking_over) {
        // Replayed in order once the takeOver lands, against the session it
        // brings or the refusal it ends in.
        connection.held.emplace_back(text);
        return;
    }
    if (connection.slow) {
        // Behind a slow command, in order: a phone that opens a source and
        // then adds a receiver means the receiver to land on the new source.
        // Capped, so a phone cannot grow the queue without bound while the
        // engine is stalled; past the cap a command is refused at once.
        if (connection.slow_held.size() >= kMaxHeldCommands) {
            if (command) {
                send_bare(id, error_reply(command->id,
                                          "busy: waiting for an earlier command the engine has "
                                          "not answered yet; try again"));
            }
            return;
        }
        connection.slow_held.emplace_back(text);
        return;
    }
    const bool first = !connection.commanded;
    connection.commanded = true;

    if (command && command->op == "resume") {
        if (!first) {
            send_bare(id, error_reply(command->id, "resume: only as the first command on a connection"));
            return;
        }
        resume(id, connection, *command);
        return;
    }
    if (command && command->op == "takeOver") {
        take_over(id, connection, *command);
        return;
    }
    if (connection.resident == nullptr) {
        // Refused or taken over: nothing to run a command on, and the reason
        // is the engine's.
        if (command) {
            send_bare(id, error_reply(command->id, connection.refusal));
        } else if (const auto peeked = peek_id(text)) {
            send_bare(id, error_reply(*peeked, command.error().message));
        }
        return;
    }
    if (command && work_runner_ && runs_off_loop(command->op)) {
        run_slow(id, connection, *command);
        return;
    }
    connection.resident->streams->on_text(text);
}

void PhoneHub::run_slow(std::uint64_t id, Connection& connection, const Command& command)
{
    Resident& resident = *connection.resident;
    connection.slow = true;
    ++resident.slow_in_flight;
    // The Client is shared so it outlives a session destroyed while this
    // runs; the work touches nothing else of the hub's.
    work_runner_([this, id, token = resident.token, command,
                  client = resident.session->shared_client(), alive = alive_]() {
        // A poll scope of its own so the command waits once; whether it
        // timed out goes back with the reply.
        const rpc::CallDeadline own(rpc::kOwnDeadline, true);
        std::string reply = dispatch_off_loop(*client, command);
        const bool stalled = own.timed_out();
        return std::function<void()>(
            [this, id, token, command, alive, stalled, reply = std::move(reply)]() mutable {
                if (*alive) {
                    slow_done(id, token, command, std::move(reply), stalled);
                }
            });
    });
}

void PhoneHub::slow_done(std::uint64_t id, const std::string& token, const Command& command,
                         std::string reply, bool stalled)
{
    Resident* resident = find_token(token);
    if (resident != nullptr && resident->slow_in_flight > 0) {
        --resident->slow_in_flight;
    }
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        // The phone left; the reply has nobody to go to.
        return;
    }
    auto& connection = it->second;
    connection.slow = false;
    // One scope for the reply's refreshes and every held command replayed
    // below, so together they wait once: text() opens its own scope inside
    // this one, and a spent poll scope around a call fails it at once. When
    // the engine just failed to answer the slow command it starts spent, so
    // nothing here waits at all.
    rpc::CallDeadline once(kLoopCommandDeadline, true);
    if (stalled) {
        once.mark_timed_out();
    }
    if (resident != nullptr && connection.resident == resident) {
        resident->streams->on_reply(command, std::move(reply));
    } else {
        send_bare(id, std::move(reply));
    }
    // Replayed through text(), which holds the rest again if one of them is
    // slow too. The connection is looked up afresh each time: a replayed
    // command can end it.
    while (true) {
        const auto again = connections_.find(id);
        if (again == connections_.end() || again->second.slow || again->second.slow_held.empty()) {
            return;
        }
        const std::string next = std::move(again->second.slow_held.front());
        again->second.slow_held.pop_front();
        text(id, next);
    }
}

void PhoneHub::take_over(std::uint64_t id, Connection& connection, const Command& command)
{
    if (connection.resident != nullptr) {
        // Already this phone's; nothing to take.
        send_bare(id, ok_reply(command.id, JsonObject().add_bool("held", true).str()));
        return;
    }
    if (!new_session_) {
        send_bare(id, error_reply(command.id, "takeOver: this gateway has no engine connection to give"));
        return;
    }
    if (!claim_runner_) {
        taken_over(id, command.id, new_session_(rpc::LoginMode::TakeOver, connection.holder));
        return;
    }
    // The engine the phone was refused by may have gone since, and then this
    // claim starts one, which takes seconds: off the loop, like the first
    // claim in Gateway::accept.
    if (link_state_ != LinkState::Up) {
        send_bare(id, engine_starting_event());
    }
    connection.taking_over = command.id;
    claim_runner_(rpc::LoginMode::TakeOver, connection.holder,
                  [this, id, command_id = command.id](
                      Expected<std::unique_ptr<rpc::Client>> client) {
                      taken_over(id, command_id, std::move(client));
                  });
}

void PhoneHub::taken_over(std::uint64_t id, std::uint64_t command_id,
                          Expected<std::unique_ptr<rpc::Client>> client)
{
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        // The phone left while the engine started. Dropping the Client ends
        // the lease it claimed.
        return;
    }
    auto& connection = it->second;
    connection.taking_over.reset();
    if (!client) {
        send_bare(id, error_reply(command_id, client.error().message));
    } else if (connection.resident != nullptr) {
        // Resumed into a session meanwhile; the takeOver is moot.
        send_bare(id, ok_reply(command_id, JsonObject().add_bool("held", true).str()));
    } else {
        std::fprintf(stderr, "revenant-webgate: %s took the engine over\n",
                     connection.holder.c_str());
        Resident& resident = seat(id, std::move(*client), connection.holder);
        resident.streams->send_event(
            ok_reply(command_id, JsonObject().add_bool("held", true).str()));
    }
    auto held = std::move(connection.held);
    connection.held.clear();
    for (const auto& text : held) {
        this->text(id, text);
        if (!connections_.contains(id)) {
            return;
        }
    }
}

void PhoneHub::resume(std::uint64_t id, Connection& connection, const Command& command)
{
    Resident* fresh = connection.resident;
    const auto token = command.get_string("token");
    if (!token) {
        send_bare(id, error_reply(command.id, token.error().message));
        return;
    }
    Resident* old = find_token(*token);
    if (old == nullptr || old == fresh) {
        // Expired or never issued. The phone keeps the fresh session it was
        // greeted with, or the refusal it was given, and rebuilds from there.
        send_bare(id, error_reply(command.id,
                                  "resume: no session with that token; this is a new session"));
        return;
    }
    if (old->connection) {
        // Still attached to a socket nobody reads: the usual state after an
        // iOS lock, where the TCP connection lingers without a FIN. The token
        // is proof of ownership, so the old socket is closed and the session
        // comes here.
        const auto previous = *old->connection;
        if (const auto prev = connections_.find(previous); prev != connections_.end()) {
            prev->second.socket->close();
        }
        disconnect(previous);
    }

    if (fresh != nullptr) {
        residents_.erase(fresh->token);  // nothing of the fresh one is wanted
    }
    connection.resident = old;
    connection.refusal.clear();
    old->connection = id;
    old->last_hls.reset();
    old->streams->attach(*connection.socket);
    for (auto& text : connection.outbox) {
        old->streams->send_event(std::move(text));
    }
    connection.outbox.clear();
    // A connection that was refused told the phone the engine was in use;
    // the token says this phone holds it after all.
    if (fresh == nullptr) {
        old->streams->send_event(lease_held_event(old->holder));
    }
    old->streams->send_event(
        ok_reply(command.id, JsonObject().add_bool("resumed", true).str()));
    old->streams->send_event(link_event(link_state_, link_detail_));
    old->streams->announce_state();
}

PhoneHub::Resident* PhoneHub::find_token(std::string_view token) const
{
    // Every entry is compared in full, with no early exit, so the time taken
    // says nothing about how close a guess was.
    Resident* match = nullptr;
    for (const auto& [key, resident] : residents_) {
        unsigned diff = key.size() == token.size() ? 0U : 1U;
        const std::size_t n = std::min(key.size(), token.size());
        for (std::size_t i = 0; i < n; ++i) {
            diff |= static_cast<unsigned>(static_cast<unsigned char>(key[i]) ^
                                          static_cast<unsigned char>(token[i]));
        }
        if (diff == 0U) {
            match = resident.get();
        }
    }
    return match;
}

void PhoneHub::disconnect(std::uint64_t id)
{
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }
    if (Resident* resident = it->second.resident) {
        resident->connection.reset();
        resident->detached_at = now();
        resident->last_hls.reset();
        resident->streams->detach();
    }
    connections_.erase(it);
}

void PhoneHub::hls_fetched(std::uint64_t hls_id)
{
    for (auto& [token, resident] : residents_) {
        if (resident->streams->segmenter(hls_id) != nullptr) {
            resident->last_hls = now();
        }
    }
}

void PhoneHub::tick()
{
    const auto t = now();

    std::vector<std::uint64_t> silent;
    std::vector<std::uint64_t> pinged;
    for (auto& [id, connection] : connections_) {
        if (t - connection.last_heard > timing_.silence_limit) {
            silent.push_back(id);
        } else if (t - connection.last_ping >= timing_.ping_interval) {
            connection.last_ping = t;
            pinged.push_back(id);
        }
    }
    // Outside the walk: a bare connection's send may complete at once and
    // look the connection up again.
    for (const auto id : pinged) {
        send_bare(id, event("ping"));
    }
    for (const auto id : silent) {
        connections_.at(id).socket->close();
        disconnect(id);
    }

    // Every poll this tick shares one deadline, and the first that times out
    // makes the rest fail at once: these calls run on the event loop that
    // serves HTTP and the sockets, so a stalled engine costs one kPollDeadline
    // per poll turn and not one per call. While the engine is stalled the
    // polls back off to stalled_poll_interval, which keeps the loop free for
    // most of each interval. Pings went out above, before any of this.
    const bool poll_now = !engine_stalled_ || t >= next_stalled_poll_;
    rpc::CallDeadline poll(timing_.poll_deadline, true);

    std::vector<std::string> expired;
    for (auto& [token, resident] : residents_) {
        if (poll_now && resident->slow_in_flight == 0) {
            resident->streams->tick();
        }
        if (resident->connection) {
            continue;
        }
        // Keep listening extends the base linger while HLS is being fetched;
        // it never shortens it. A session with nothing to keep goes sooner.
        const bool empty = !resident->session->keep_listening() &&
                           resident->session->receiver_ids().empty();
        bool expire = t - resident->detached_at >
                      (empty ? timing_.empty_linger : timing_.detached_linger);
        if (expire && resident->session->keep_listening()) {
            const auto since = std::max(resident->detached_at,
                                        resident->last_hls.value_or(resident->detached_at));
            expire = t - since > timing_.hls_idle;
        }
        if (expire) {
            expired.push_back(token);
        }
    }
    for (const auto& token : expired) {
        residents_.erase(token);
    }

    if (poll_now) {
        recover_dead_sessions(t);
        note_poll(poll.timed_out(), t);
    }
}

void PhoneHub::note_poll(bool timed_out, std::chrono::steady_clock::time_point t)
{
    // Logged once per streak, at its start and its end: a stalled engine
    // polled four times a second would otherwise fill the log.
    if (timed_out) {
        ++polls_timed_out_;
        next_stalled_poll_ = t + timing_.stalled_poll_interval;
        if (!engine_stalled_) {
            engine_stalled_ = true;
            std::fprintf(stderr,
                         "revenant-webgate: the engine did not answer a poll within %.1f s; "
                         "polling every %.1f s until it does\n",
                         static_cast<double>(timing_.poll_deadline.count()) / 1000.0,
                         static_cast<double>(timing_.stalled_poll_interval.count()) / 1000.0);
        }
        return;
    }
    if (engine_stalled_) {
        engine_stalled_ = false;
        std::fprintf(stderr, "revenant-webgate: the engine is answering polls again\n");
    }
}

void PhoneHub::recover_dead_sessions(std::chrono::steady_clock::time_point t)
{
    if (link_state_ != LinkState::Up || !new_session_) {
        return;
    }
    for (auto& [token, resident] : residents_) {
        if (resident->slow_in_flight != 0 || t - resident->last_probe < kProbeInterval) {
            continue;
        }
        resident->last_probe = t;
        JsonObject fields;
        fields.add_string("state", state_name(link_state_)).add_string("detail", link_detail_);
        static_cast<void>(recreate(*resident, fields));
    }
    settle_losses();
}

void PhoneHub::link_state(LinkState state, std::string detail)
{
    const rpc::CallDeadline once(kLoopCommandDeadline, true);
    const bool rising = state == LinkState::Up && link_state_ != LinkState::Up;
    link_state_ = state;
    link_detail_ = std::move(detail);
    const auto text = link_event(link_state_, link_detail_);
    for (auto& [token, resident] : residents_) {
        JsonObject fields;
        fields.add_string("state", state_name(link_state_)).add_string("detail", link_detail_);
        if (!(rising && new_session_ && recreate(*resident, fields))) {
            resident->streams->send_event(text);
        } else if (resident->rebuilding) {
            resident->link_owed = true;
        }
        resident->last_probe = now();
    }
    settle_losses();
}

bool PhoneHub::recreate(Resident& resident, JsonObject& fields)
{
    // A link that dropped and came back without the engine going away (a
    // missed probe) leaves this session's connection working, and its
    // receivers still exist: nothing to rebuild.
    auto& old_session = *resident.session;
    // A slow command holds this Client; asking it now would wait behind that
    // on the loop. The next probe after the reply asks instead.
    if (resident.slow_in_flight != 0 || !connection_dead(old_session.client())) {
        return false;
    }

    // The same holder, so the rebuilt session takes the lease back for the
    // phone that had it. A claim refused here means someone else took the
    // engine while it was down, and the phone hears that it lost it.
    if (claim_runner_) {
        // The connect may wait for an engine being started, and even a
        // refused loopback connect costs Windows two seconds, so it runs on
        // the claim runner. One rebuild in flight per session; a tick that
        // finds one under way leaves it be.
        // True either way: the rebuild's own link event, with recreated and
        // lost, is the Up this phone gets, so the caller sends no plain one.
        if (resident.rebuilding) {
            return true;
        }
        resident.rebuilding = true;
        resident.streams->send_event(engine_starting_event());
        claim_runner_(rpc::LoginMode::Claim, resident.holder,
                      [this, token = resident.token](
                          Expected<std::unique_ptr<rpc::Client>> client) {
                          rebuilt(token, std::move(client));
                      });
        return true;
    }
    return rebuild_on(resident, fields, new_session_(rpc::LoginMode::Claim, resident.holder));
}

void PhoneHub::rebuilt(const std::string& token, Expected<std::unique_ptr<rpc::Client>> client)
{
    const rpc::CallDeadline once(kLoopCommandDeadline, true);
    Resident* resident = find_token(token);
    if (resident == nullptr) {
        // Expired or taken over while the connect ran. Dropping the Client
        // ends the lease it claimed.
        return;
    }
    resident->rebuilding = false;
    // A rebuilt session is connected, whatever the gateway's own link says:
    // the claim can land on the new engine before the link probe sees it, and
    // the phone only reads recreated and lost on an Up.
    JsonObject fields;
    if (client && link_state_ != LinkState::Up) {
        fields.add_string("state", state_name(LinkState::Up))
            .add_string("detail", "connected to the engine");
    } else {
        fields.add_string("state", state_name(link_state_)).add_string("detail", link_detail_);
    }
    const bool owed = std::exchange(resident->link_owed, false);
    if (rebuild_on(*resident, fields, std::move(client))) {
        resident->last_probe = now();
    } else if (owed) {
        // Not rebuilt, so the link change the rebuild would have carried
        // goes out plain; a later tick tries the rebuild again.
        resident->streams->send_event(link_event(link_state_, link_detail_));
    }
    settle_losses();
}

bool PhoneHub::rebuild_on(Resident& resident, JsonObject& fields,
                          Expected<std::unique_ptr<rpc::Client>> client)
{
    auto& old_session = *resident.session;
    if (!client) {
        if (const auto refusal = parse_lease_refusal(client.error().message)) {
            pending_losses_.emplace_back(resident.token, refusal->holder);
            return false;
        }
        // Nothing to rebuild on yet. The session keeps its receivers' params
        // and tick() tries again a second later; the phone hears about its
        // receivers when they are back.
        std::fprintf(stderr, "revenant-webgate: rebuilding a phone session: %s\n",
                     client.error().message.c_str());
        return false;
    }

    auto fresh = std::make_unique<PhoneSession>(std::move(*client));
    if (old_session.view()) {
        fresh->set_view(*old_session.view());
    }
    fresh->set_keep_listening(old_session.keep_listening());
    fresh->set_audio_on(old_session.audio_on());
    fresh->set_min_confidence(old_session.min_confidence());
    // The DV tab's switches go with the session; streams' start() puts them
    // back on the new engine. Receiver ids are mapped below as they come back.
    fresh->set_auto_dv(old_session.auto_dv());
    fresh->auto_dv_dismissed() = old_session.auto_dv_dismissed();
    fresh->set_auto_voice(old_session.auto_voice());
    fresh->auto_voice_dismissed() = old_session.auto_voice_dismissed();
    fresh->set_trunk_rules(old_session.trunk_rules());
    fresh->set_dv_watch(old_session.dv_watch());

    // Params hold the receiver's offset from the source centre. The phone
    // asked for an absolute frequency, so that is what is kept if the new
    // engine's source sits somewhere else.
    const auto old_center = resident.streams->source_center();
    std::optional<std::int64_t> new_center;
    if (const auto info = fresh->client().info(); info && info->source_rate != 0) {
        new_center = info->source_center;
    }

    std::vector<std::string> recreated;
    std::vector<std::string> lost;
    std::vector<std::pair<std::uint64_t, std::string>> removed;
    for (const auto old_id : old_session.receiver_ids()) {
        if (!old_session.recreatable(old_id)) {
            // Opened by another session, a plugin or the engine: whatever
            // opened it opens it again on the new engine, and a second copy
            // would be a duplicate.
            const std::string reason =
                "the engine restarted, and this receiver was opened elsewhere";
            lost.push_back(lost_entry(old_id, reason));
            removed.emplace_back(old_id, reason);
            continue;
        }
        const auto* last = old_session.last_params(old_id);
        if (last == nullptr) {
            // receiver_ids and last_params read the same map, so this cannot
            // happen; if it ever does, the phone hears it was lost rather
            // than the gateway dereferencing nothing.
            const std::string reason = "the gateway kept no parameters for this receiver";
            lost.push_back(lost_entry(old_id, reason));
            removed.emplace_back(old_id, reason);
            continue;
        }
        rpc::VrxParams params = *last;
        if (old_center && new_center) {
            params.center = *old_center + params.center - *new_center;
        }
        const auto choice = old_session.transcribe_choice(old_id);
        auto added = fresh->client().add_vrx(params);
        if (added && choice != rpc::TranscribeChoice::Auto) {
            if (auto set = fresh->client().set_vrx_transcribe(*added, choice); !set) {
                // A receiver without the choice the phone made is not the one
                // it had; take it back out and report the engine's reason.
                (void)fresh->client().remove_vrx(*added);
                added = std::unexpected(set.error());
            }
        }
        if (!added) {
            lost.push_back(lost_entry(old_id, added.error().message));
            removed.emplace_back(old_id, added.error().message);
            continue;
        }
        fresh->learn(*added, params);
        fresh->set_transcribe_choice(*added, choice);
        if (const auto* chosen = old_session.decoder_choice(old_id)) {
            fresh->set_decoders(*added, *chosen);
        }
        if (old_session.audio_vrx() == old_id) {
            fresh->set_audio_vrx(*added);
        }
        if (old_session.auto_dv_spawned().contains(old_id)) {
            fresh->auto_dv_spawned().insert(*added);
        }
        if (const auto& follow = old_session.trunk_follow(); follow && follow->vrx == old_id) {
            fresh->set_trunk_follow(PhoneSession::TrunkFollow{*added, follow->max_followers});
        }
        recreated.push_back(JsonObject().add_u64("old", old_id).add_u64("new", *added).str());
    }
    fields.add_raw("recreated", json_array(recreated)).add_raw("lost", json_array(lost));

    // Unsent JSON (a "waiting" link event, say) goes out ahead of anything
    // the new streams say. The old streams go before the old session: they
    // unsubscribe through its client, which fails at once on a dead
    // connection, as does the session's own removal of its old ids.
    auto pending = resident.streams->take_texts();
    auto streams = std::make_unique<PhoneStreams>(*fresh, nullptr, strand_, base_);
    for (auto& text : pending) {
        streams->send_event(std::move(text));
    }
    // The link event first, so the phone has the id map before the source,
    // hls and status events of the new receivers.
    streams->send_event(event("link", fields));
    for (const auto& [vrx, reason] : removed) {
        streams->send_event(
            event("vrxRemoved", JsonObject().add_u64("vrx", vrx).add_string("reason", reason)));
    }
    resident.streams.reset();
    resident.session = std::move(fresh);
    resident.streams = std::move(streams);
    watch_lease(resident);
    if (resident.connection) {
        if (const auto it = connections_.find(*resident.connection); it != connections_.end()) {
            resident.streams->attach(*it->second.socket);
        }
    }
    resident.streams->start();
    resident.streams->resync();
    return true;
}

void PhoneHub::clear()
{
    for (auto& [id, connection] : connections_) {
        connection.resident = nullptr;
    }
    residents_.clear();
}

PhoneSession* PhoneHub::session(std::uint64_t id) const
{
    const auto it = connections_.find(id);
    return it == connections_.end() || it->second.resident == nullptr
               ? nullptr
               : it->second.resident->session.get();
}

PhoneStreams* PhoneHub::streams(std::uint64_t id) const
{
    const auto it = connections_.find(id);
    return it == connections_.end() || it->second.resident == nullptr
               ? nullptr
               : it->second.resident->streams.get();
}

std::string PhoneHub::token(std::uint64_t id) const
{
    const auto it = connections_.find(id);
    return it == connections_.end() || it->second.resident == nullptr
               ? std::string()
               : it->second.resident->token;
}

}  // namespace revenant::webgate
