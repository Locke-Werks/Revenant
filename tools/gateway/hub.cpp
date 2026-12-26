#include "tools/gateway/hub.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

#include "models/front_end.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/crypto.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;
using webgate::Command;

constexpr std::size_t kMostDetections = 200;
// How often an engine that went away is asked for again.
constexpr std::chrono::milliseconds kReclaim{1'000};
// What a device's stored values are called beside its settings.
constexpr std::string_view kSavedPrefix = "radio:";
constexpr std::string_view kLabelPrefix = "label:";

// A serial need not be of a radio that is plugged in, so nothing else bounds
// what a client can have kept.
constexpr std::ptrdiff_t kMostLabels = 64;

constexpr std::string_view kVoiceGain = "voiceGainDb";

[[nodiscard]] std::int64_t unix_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] std::string utc_now()
{
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(
                                        std::chrono::system_clock::now()));
}

// The engine shows this to whoever asks after it. Two holders with one text
// would share the lease, so it says what kind of holder this is.
[[nodiscard]] std::string holder_text(const std::string& name)
{
    return name + " (paired device)";
}

// Whatever the first difference is, it takes as long.
[[nodiscard]] bool same_text(std::string_view a, std::string_view b)
{
    const auto bytes = [](std::string_view s) {
        return ByteView(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    };
    return constant_time_equal(bytes(a), bytes(b));
}

// The part of a source address that names the radio.
[[nodiscard]] std::string_view radio_key(std::string_view uri)
{
    return uri.substr(0, uri.find('?'));
}

// A stored JSON string, as text.
[[nodiscard]] std::optional<std::string> stored_text(const Device& device, const std::string& name)
{
    const auto it = device.settings.find(name);
    if (it == device.settings.end()) {
        return std::nullopt;
    }
    const auto wrapped = as_args(R"({"value":)" + it->second + "}");
    if (!wrapped) {
        return std::nullopt;
    }
    const auto text = wrapped->get_string("value");
    return text ? std::optional(*text) : std::nullopt;
}

}  // namespace

// ---- Construction and connections -----------------------------------------------------

Hub::Hub(RadioConfig radio, HubTiming timing, DeviceStore& devices, DesktopReaders desktop,
         Post post, Parts parts)
    : timing_(timing),
      devices_(devices),
      desktop_(std::move(desktop)),
      display_(desktop_.display),
      voice_(desktop_.audio),
      radio_(std::move(radio), std::move(post), *this, std::move(parts), devices, desktop_)
{
}

Hub::~Hub() = default;

Hub::Seat* Hub::seat_of(LineId id)
{
    const auto it =
        std::ranges::find_if(seats_, [id](const auto& entry) { return entry.second->id == id; });
    return id == 0 || it == seats_.end() ? nullptr : it->second.get();
}

Hub::Seat* Hub::holder()
{
    const auto it = seats_.find(holder_);
    return holder_.empty() || it == seats_.end() ? nullptr : it->second.get();
}

Hub::Seat* Hub::listener()
{
    Seat* seat = held_ ? holder() : nullptr;
    return seat != nullptr && seat->line != nullptr ? seat : nullptr;
}

bool Hub::connected(const std::string& device) const
{
    const auto it = seats_.find(device);
    return it != seats_.end() && it->second->line != nullptr;
}

bool Hub::controlling(const std::string& device) const
{
    return held_ && holder_ == device;
}

std::optional<std::string> Hub::holder_name() const
{
    if (!holder_.empty()) {
        const auto it = seats_.find(holder_);
        return held_ && it != seats_.end() ? std::optional(it->second->name) : std::nullopt;
    }
    return outside_.held ? std::optional(outside_.holder) : std::nullopt;
}

void Hub::notify()
{
    if (changed_) {
        changed_();
    }
}

LineId Hub::attach(const Opened& opened, OpenedReply reply, Line& line)
{
    if (stopping_) {
        line.finish("stopping");
        return 0;
    }
    auto& slot = seats_[opened.device.id];
    if (!slot) {
        slot = std::make_unique<Seat>();
        slot->device = opened.device.id;
    }
    Seat& seat = *slot;
    if (seat.line != nullptr) {
        // The same client on a new connection: the old one is a socket nobody
        // has noticed is dead.
        close(seat, "replaced");
    }

    const bool resumed = holder_ == seat.device && !seat.resume.empty() &&
                         same_text(seat.resume, opened.resume);
    if (!resumed) {
        seat.views.all_off();
        seat.views.forget_history();
        seat.sound.on = false;
        seat.passbands.clear();
        const Bytes token = random_bytes(16);
        seat.resume = base64url(token);
    }
    const auto now = Clock::now();
    seat.name = opened.device.name;
    seat.line = &line;
    seat.id = next_line_++;
    seat.foreground = true;
    seat.rate = {};
    seat.gone_since.reset();
    seat.heard = seat.pinged = seat.taken_at = now;
    seat.taken = line.queue.taken();
    seat.ping_at.reset();
    seat.sent_lease.clear();
    seat.sent_source.clear();
    seat.sent_settings.clear();
    seat.sent_mix.clear();
    seat.sent_detections_error.clear();
    seat.sent_vrx.clear();
    seat.sent_told.clear();

    reply.device = seat.device;
    reply.version = opened.version;
    reply.resumed = resumed;
    reply.resume = seat.resume;
    send(seat, opened_reply(opened.id, reply));

    if (holder_ == seat.device) {
        if (held_) {
            send_state(seat);
        } else {
            send(seat, engine_event(engine_state_, engine_detail_));
        }
    } else if (holder_.empty()) {
        // Refused if somebody else has it, and then this client hears who.
        claim(seat, rpc::LoginMode::Claim, false);
    } else {
        announce();
        send(seat, engine_event(engine_state_, engine_detail_));
    }
    sync();
    notify();
    return seat.id;
}

void Hub::detach(LineId id)
{
    Seat* seat = seat_of(id);
    if (seat == nullptr) {
        return;
    }
    std::erase_if(pending_, [id](const auto& entry) { return entry.second.line == id; });
    seat->line = nullptr;
    seat->id = 0;
    seat->gone_since = Clock::now();
    if (holder_ != seat->device) {
        seats_.erase(seat->device);
    }
    sync();
    notify();
}

// The hub lets go first, so whatever finish() does it does to a connection that
// is nobody's.
void Hub::close(Seat& seat, std::string_view reason)
{
    Line* line = std::exchange(seat.line, nullptr);
    if (line == nullptr) {
        return;
    }
    std::erase_if(pending_, [&](const auto& entry) { return entry.second.line == seat.id; });
    seat.id = 0;
    seat.gone_since = Clock::now();
    line->finish(reason);
}

void Hub::forget(const std::string& device)
{
    if (holder_ == device) {
        let_go();
    }
    seats_.erase(device);
    announce();
    sync();
    notify();
}

void Hub::revoked(const std::string& device)
{
    if (const auto it = seats_.find(device); it != seats_.end()) {
        close(*it->second, "revoked");
        forget(device);
    }
}

void Hub::renamed(const std::string& device, const std::string& name)
{
    if (const auto it = seats_.find(device); it != seats_.end()) {
        it->second->name = name;
        announce();
        notify();
    }
}

void Hub::stop()
{
    stopping_ = true;
    remember_source();
    for (auto& [device, seat] : seats_) {
        close(*seat, "stopping");
    }
    radio_.release();
    seats_.clear();
    holder_.clear();
    held_ = false;
}

void Hub::send(Seat& seat, const std::string& json)
{
    if (seat.line != nullptr) {
        seat.line->queue.json(json);
        seat.line->wake();
    }
}

void Hub::heard(LineId id)
{
    if (Seat* seat = seat_of(id)) {
        seat->heard = Clock::now();
        seat->ping_at.reset();
    }
}

// ---- Who has the radio ----------------------------------------------------------------

void Hub::claim(Seat& seat, rpc::LoginMode mode, bool keep)
{
    if (!keep) {
        mixes_.clear();
    }
    if (kept_for_ != seat.device) {
        source_saved_.clear();  // that was another client's
    }
    holder_ = seat.device;
    held_ = false;
    held_since_.clear();
    kept_for_ = seat.device;
    reclaim_at_.reset();
    have_receivers_ = false;
    receivers_.clear();
    told_.clear();
    interest_ = {};
    wished_.clear();
    if (engine_state_ != "up") {
        set_engine("starting", {});
    }
    radio_.claim(mode, holder_text(seat.name), seat.device, keep);
}

void Hub::let_go()
{
    remember_source();
    if (Seat* seat = holder()) {
        seat->sound.mix.reset();
        seat->sound.encoder.reset();
        seat->sound.rings.clear();
    }
    radio_.release();
    holder_.clear();
    held_ = false;
    kept_for_.clear();
    reclaim_at_.reset();
    have_receivers_ = false;
    receivers_.clear();
    mixes_.clear();
    told_.clear();
    source_ = {};
    source_seen_.clear();
    interest_ = {};
    wished_.clear();
    outside_ = {};
    when_ready_.clear();
}

void Hub::announce()
{
    std::string text = lease_event("inUse", outside_.held ? outside_.holder : "",
                                   outside_.held ? outside_.since : "");
    if (const Seat* seat = holder()) {
        text = lease_event("inUse", seat->name, held_since_);
    }
    for (auto& [device, seat] : seats_) {
        if (device != holder_ && seat->line != nullptr && seat->sent_lease != text) {
            seat->sent_lease = text;
            send(*seat, text);
        }
    }
}

void Hub::set_engine(std::string state, std::string detail)
{
    if (state == engine_state_ && detail == engine_detail_) {
        return;
    }
    engine_state_ = std::move(state);
    engine_detail_ = std::move(detail);
    engine_.running = engine_state_ == "up";
    for (auto& [device, seat] : seats_) {
        send(*seat, engine_event(engine_state_, engine_detail_));
    }
}

void Hub::on_link(webgate::LinkState state, const std::string& detail)
{
    if (held_ || holder_.empty()) {
        return;
    }
    if (state == webgate::LinkState::Starting) {
        set_engine("starting", {});
    } else if (state == webgate::LinkState::Refused) {
        set_engine("down", detail);
    }
}

void Hub::on_held()
{
    Seat* seat = holder();
    if (seat == nullptr) {
        return;
    }
    held_ = true;
    held_since_ = utc_now();
    outside_ = {};
    const std::string text = lease_event("held");
    seat->sent_lease = text;
    send(*seat, text);
    if (engine_state_ == "up") {
        send(*seat, engine_event("up"));
    }
    set_engine("up", {});
    // The numbers of a connection begin with its session.
    seat->sent_source.clear();
    seat->sent_settings.clear();
    seat->sent_mix.clear();
    seat->sent_told.clear();
    // Sent again, and still known to be there: one that did not come back is
    // reported as removed.
    for (auto& [vrx, sent] : seat->sent_vrx) {
        sent.clear();
    }
    announce();
    notify();
}

void Hub::on_in_use(const std::string& by, const std::string& since)
{
    Seat* seat = holder();
    holder_.clear();
    held_ = false;
    outside_ = {.held = true, .holder = by, .since = since};
    for (const Respond& respond : std::exchange(when_ready_, {})) {
        respond(refuse(code::kRefused, "The radio is in use by " + by + "."));
    }
    // It is running, whoever it runs for.
    set_engine("up", {});
    if (seat != nullptr && seat->line == nullptr) {
        seats_.erase(seat->device);
    }
    announce();
    notify();
}

void Hub::on_lost(const std::string& by)
{
    remember_source();
    Seat* seat = holder();
    holder_.clear();
    held_ = false;
    have_receivers_ = false;
    outside_ = {.held = true, .holder = by, .since = utc_now()};
    told_.clear();
    if (seat != nullptr) {
        const std::string text = lease_event("lost", by);
        seat->sent_lease = lease_event("inUse", by, outside_.since);
        send(*seat, text);
        seat->sent_vrx.clear();
        seat->sound.mix.reset();
        seat->sound.encoder.reset();
        seat->sound.rings.clear();
        if (seat->line == nullptr) {
            seats_.erase(seat->device);
        }
    }
    interest_ = {};
    wished_.clear();
    announce();
    notify();
}

void Hub::on_down(const std::string& detail)
{
    held_ = false;
    have_receivers_ = false;
    source_ = {};
    interest_ = {};
    wished_.clear();
    if (Seat* seat = holder()) {
        seat->sound.mix.reset();
        seat->sound.encoder.reset();
        seat->sound.rings.clear();
        // Asked for again for as long as somebody is there to want it.
        reclaim_at_ = Clock::now() + kReclaim;
    }
    set_engine("down", detail);
    notify();
}

void Hub::on_seen(const rpc::LeaseStatus& lease)
{
    if (!holder_.empty()) {
        return;
    }
    const bool changed = lease.held != outside_.held || lease.holder != outside_.holder;
    outside_ = lease;
    announce();
    if (changed) {
        notify();
    }
}

// ---- What the radio says --------------------------------------------------------------

Receiver Hub::with_mix(Receiver receiver) const
{
    if (const auto it = mixes_.find(receiver.vrx); it != mixes_.end()) {
        receiver.mix = it->second;
    }
    return receiver;
}

const Receiver* Hub::receiver(std::uint32_t vrx) const
{
    const auto it = std::ranges::find(receivers_, vrx, &Receiver::vrx);
    return it == receivers_.end() ? nullptr : &*it;
}

std::vector<MixItem> Hub::mix_items() const
{
    std::vector<MixItem> items;
    for (const Receiver& r : receivers_) {
        items.push_back({r.vrx, with_mix(r).mix});
    }
    return items;
}

void Hub::send_state(Seat& seat)
{
    const std::string text = lease_event("held");
    seat.sent_lease = text;
    send(seat, text);
    send(seat, engine_event(engine_state_, engine_detail_));
    send(seat, seat.sent_source = source_event(source_));
    send_settings(seat);
    send_receivers(seat);
    send_mix(seat);
    for (const auto& [key, text_of] : told_) {
        send(seat, text_of);
        seat.sent_told.insert(key);
    }
}

void Hub::send_receivers(Seat& seat)
{
    for (const Receiver& r : receivers_) {
        std::string text = receiver_event(with_mix(r));
        std::string& sent = seat.sent_vrx[r.vrx];
        if (sent != text) {
            sent = std::move(text);
            send(seat, sent);
        }
    }
}

void Hub::send_settings(Seat& seat)
{
    std::string text = settings_event(settings_of(seat.device));
    if (text != seat.sent_settings) {
        seat.sent_settings = std::move(text);
        send(seat, seat.sent_settings);
    }
}

void Hub::send_mix(Seat& seat)
{
    std::string text = mix_event(mix_items(), voice_gain(seat.device));
    if (text != seat.sent_mix) {
        seat.sent_mix = std::move(text);
        send(seat, seat.sent_mix);
    }
}

void Hub::on_source(const SourceState& source, const EngineSummary& engine)
{
    Seat* seat = holder();
    if (seat != nullptr && source.epoch != source_.epoch) {
        seat->views.forget_history();
    }
    source_ = source;
    engine_ = engine;
    engine_.startable = true;
    if (seat != nullptr && seat->line != nullptr) {
        std::string text = source_event(source_);
        if (text != seat->sent_source) {
            seat->sent_source = std::move(text);
            send(*seat, seat->sent_source);
        }
        send_settings(*seat);
    }
    sync_strips();
}

void Hub::on_receivers(const std::vector<Receiver>& receivers)
{
    receivers_ = receivers;
    have_receivers_ = true;
    if (Seat* seat = listener()) {
        send_receivers(*seat);
        send_mix(*seat);
    }
    sync();
}

void Hub::on_ready()
{
    for (const Respond& respond : std::exchange(when_ready_, {})) {
        respond(R"({"held":true})");
    }
}

void Hub::on_told(const std::string& key, const std::string& whole,
                  const std::optional<std::string>& change)
{
    std::string& last = told_[key];
    const bool same = last == whole;
    if (!same) {
        last = whole;
    }
    if (Seat* seat = listener()) {
        if (seat->sent_told.insert(key).second) {
            send(*seat, whole);
        } else if (!same) {
            send(*seat, change.value_or(whole));
        }
    }
}

void Hub::on_untold(const std::string& key)
{
    told_.erase(key);
    if (Seat* seat = holder()) {
        seat->sent_told.erase(key);
    }
}

void Hub::on_said(const std::string& event)
{
    if (Seat* seat = listener()) {
        send(*seat, event);
    }
}

void Hub::on_image(const ImageRows& rows)
{
    if (Seat* seat = listener(); seat != nullptr && seat->foreground) {
        seat->line->queue.image(rows);
        seat->line->wake();
    }
}

void Hub::on_decoder_fault(std::uint32_t vrx, const std::string& decoder, const std::string& fault)
{
    if (Seat* seat = listener()) {
        send(*seat, receiver_status_event(vrx, {}, decoder, fault));
    }
}

void Hub::on_removed(std::uint32_t vrx, std::int64_t hz, std::string_view cause,
                     const std::string& reason)
{
    mixes_.erase(vrx);
    Seat* seat = holder();
    if (seat == nullptr) {
        return;
    }
    seat->passbands.erase(vrx);
    seat->passband_info_due.erase(vrx);
    seat->passband_sequence.erase(vrx);
    if (seat->line != nullptr) {
        seat->line->queue.forget_passband(vrx);
    }
    // One this connection was never told of is no loss to it.
    if (seat->sent_vrx.erase(vrx) != 0) {
        send(*seat, receiver_removed_event(vrx, hz, cause, reason));
        send_mix(*seat);
    }
    sync();
}

void Hub::on_sound_fault(std::uint32_t vrx, const std::string& fault)
{
    if (Seat* seat = listener()) {
        send(*seat, receiver_status_event(vrx, fault));
    }
}

void Hub::on_meter(const std::vector<MeterItem>& items)
{
    if (Seat* seat = listener(); seat != nullptr && seat->foreground) {
        send(*seat, meter_event(items));
    }
}

void Hub::on_stats(const rpc::SourceStats& stats, bool spur)
{
    if (Seat* seat = listener()) {
        send(*seat, source_stats_event(stats, spur, std::nullopt));
    }
}

void Hub::on_detections(const Expected<rpc::DetectionList>& list, std::uint64_t now_index)
{
    Seat* seat = listener();
    if (seat == nullptr || !seat->foreground) {
        return;
    }
    if (!list) {
        const std::string& why = list.error().message;
        if (seat->sent_detections_error != why) {
            seat->sent_detections_error = why;
            send(*seat, detections_error_event(why));
        }
        return;
    }
    seat->sent_detections_error.clear();
    const auto near = [seat](const rpc::Detection& d) {
        if (!seat->views.any()) {
            return true;
        }
        for (const std::uint8_t v : {kMainView, kLensView}) {
            // Half a view beyond each edge, so that dragging shows them at once.
            if (const auto& view = seat->views.view(v);
                view && std::abs(static_cast<double>(d.center_hz) - view->at.center_hz) <=
                            view->at.span_hz + static_cast<double>(d.bandwidth_hz) / 2.0) {
                return true;
            }
        }
        return false;
    };
    const std::int64_t now = unix_ns();
    const double rate = source_.rate_hz == 0 ? 1.0 : static_cast<double>(source_.rate_hz);
    const auto to_ns = [now, now_index, rate](std::uint64_t index) {
        const double ago = (static_cast<double>(now_index) - static_cast<double>(index)) / rate;
        return now - static_cast<std::int64_t>(ago * 1e9);
    };
    send(*seat, detections_event(*list, kMostDetections, near, to_ns));
}

void Hub::on_frame(const std::shared_ptr<const rpc::SpectrumFrame>& frame,
                   std::int64_t source_center_hz)
{
    Seat* seat = listener();
    if (seat == nullptr || !seat->foreground || !seat->views.any()) {
        return;
    }
    const double seconds = source_.rate_hz == 0 ? 0.0
                                                : static_cast<double>(frame->count) /
                                                      static_cast<double>(source_.rate_hz);
    const std::int64_t at = frame->timeshift_replay && frame->timeshift_wall_ns != 0
                                ? frame->timeshift_wall_ns
                                : unix_ns() - static_cast<std::int64_t>(seconds * 1e9);
    seat->views.take(*frame, source_center_hz, at, Clock::now(), seat->rate.rate(),
                     seat->line->queue);
    seat->line->wake();
}

void Hub::on_passband(std::uint32_t vrx, const std::shared_ptr<const rpc::PassbandFrame>& frame,
                      std::int64_t source_center_hz)
{
    Seat* seat = listener();
    if (seat == nullptr || !seat->foreground) {
        return;
    }
    const auto wish = seat->passbands.find(vrx);
    if (wish == seat->passbands.end()) {
        return;
    }
    const auto now = Clock::now();
    if (auto& due = seat->passband_info_due[vrx]; now >= due) {
        due = now + 250ms;
        send(*seat, passband_info_event(vrx, *frame, wish->second.symbols));
    }
    PassbandRow row =
        make_passband(vrx, *frame, source_center_hz, wish->second.raw, wish->second.audio);
    row.sequence = seat->passband_sequence[vrx]++;
    row.time_ns = unix_ns();
    seat->line->queue.passband(row);
    seat->line->wake();
}

// ---- Commands ----------------------------------------------------------------------------

Hub::Respond Hub::begin(const Seat& seat, const Command& command)
{
    const std::uint64_t key = next_pending_++;
    const Operation* operation = radio_.operation(command.op);
    const bool slow = operation != nullptr && operation->slow;
    pending_[key] = {.line = seat.id,
                     .command = command.id,
                     .deadline = Clock::now() + (slow ? timing_.slow_reply : timing_.fast_reply)};
    return [this, key](Answer<std::string> result) {
        const auto it = pending_.find(key);
        if (it == pending_.end()) {
            return;  // too late, or the client is gone
        }
        const Pending pending = it->second;
        pending_.erase(it);
        if (Seat* to = seat_of(pending.line)) {
            send(*to, result ? ok_reply(pending.command, *result)
                             : error_reply(pending.command, result.error()));
        }
    };
}

bool Hub::message(LineId id, std::string_view json)
{
    Seat* seat = seat_of(id);
    if (seat == nullptr) {
        return false;
    }
    const auto parsed = parse_client_message(json);
    if (!parsed) {
        return false;
    }
    const Command& command = parsed->command;
    auto refusal = parsed->refusal;
    if (!refusal) {
        refusal = check_args(command, radio_.operation(command.op));
    }
    if (!refusal && json.size() > kMaxCommand && command.op != "importMemories") {
        refusal = Refusal{code::kBadArgs, "This command is too long."};
    }
    if (refusal) {
        send(*seat, error_reply(command.id, *refusal));
        return true;
    }
    run(*seat, command);
    return true;
}

void Hub::run(Seat& seat, const Command& command)
{
    const std::string& op = command.op;
    const auto at_once = [&](const Answer<std::string>& result) {
        send(seat, result ? ok_reply(command.id, *result)
                          : error_reply(command.id, result.error()));
    };

    if (op == "pong") {
        return;
    }
    if (op == "foreground") {
        const bool on = *command.get_bool("on");
        if (on && !seat.foreground) {
            seat.ping_at = Clock::now() + timing_.early_ping;
        }
        seat.foreground = on;
        if (!on) {
            seat.line->queue.forget_pictures();
        }
        at_once(JsonObject().add_bool("on", on).str());
        sync();
        return;
    }
    if (op == "rename") {
        const auto name = devices_.rename(seat.device, *command.get_string("name"));
        if (!name) {
            at_once(refuse(code::kRefused, name.error().message));
            return;
        }
        at_once(JsonObject().add_string("name", *name).str());
        renamed(seat.device, *name);
        return;
    }
    if (op == "unpair") {
        if (const auto removed = devices_.remove(seat.device); !removed) {
            at_once(refuse(code::kRefused, removed.error().message));
            return;
        }
        at_once("{}");
        const std::string device = seat.device;
        revoked(device);
        return;
    }
    if (op == "takeOver") {
        if (controlling(seat.device)) {
            at_once(R"({"held":true})");
            return;
        }
        const bool from_ours = held_;
        const bool keep = from_ours || kept_for_ == seat.device;
        if (Seat* before = holder(); before != nullptr && before != &seat) {
            remember_source();
            before->sound.mix.reset();
            before->sound.encoder.reset();
            before->sound.rings.clear();
            before->sent_vrx.clear();
            before->sent_lease = lease_event("inUse", seat.name, "");
            send(*before, lease_event("lost", seat.name));
            if (before->line == nullptr) {
                seats_.erase(before->device);
            }
        }
        for (const Respond& respond : std::exchange(when_ready_, {})) {
            respond(refuse(code::kRefused, "Another device took the radio over."));
        }
        when_ready_.push_back(begin(seat, command));
        claim(seat, rpc::LoginMode::TakeOver, keep);
        announce();
        notify();
        return;
    }

    if (holder_ != seat.device) {
        at_once(refuse(code::kNoLease, "This device does not have the radio."));
        return;
    }
    if (op == "release") {
        at_once("{}");
        let_go();
        seat.sent_lease = lease_event("inUse");
        seat.sent_vrx.clear();
        send(seat, lease_event("lost"));
        announce();
        notify();
        return;
    }
    if (op == "setSetting") {
        at_once(set_setting(seat, command));
        return;
    }
    if (!held_) {
        at_once(refuse(engine_state_ == "starting" ? code::kNoLease : code::kNoEngine,
                       engine_state_ == "starting" ? "The engine is starting."
                                                   : "The engine is not running."));
        return;
    }

    if (op == "setView") {
        at_once(set_view(seat, command));
    } else if (op == "history") {
        const std::uint8_t view = *view_from(*command.get_string("view"));
        if (seat.line->queue.sending_history()) {
            at_once(refuse(code::kBusy, "The last history is still being sent."));
            return;
        }
        const std::uint32_t rows = seat.views.history(
            view, static_cast<std::uint32_t>(*command.get_i64("rows")), seat.line->queue);
        at_once(JsonObject().add_u64("rows", rows).str());
    } else if (op == "setMix") {
        at_once(set_mix(seat, command));
    } else if (op == "audio") {
        at_once(set_audio(seat, command));
    } else if (op == "passband") {
        at_once(set_passband(seat, command));
    } else if (op == "labelSource") {
        at_once(label_source(seat, command));
    } else if (op == "listSources") {
        list_sources(seat, begin(seat, command));
    } else if (op == "restartEngine") {
        radio_.restart_engine([this, respond = begin(seat, command)](Answer<Outcome> done) {
            if (!done) {
                respond(std::unexpected(done.error()));
                return;
            }
            // Finished when the new one is up and the receivers are back.
            when_ready_.push_back([respond](Answer<std::string> up) {
                respond(up ? Answer<std::string>("{}") : up);
            });
        });
    } else if (op == "streamStats") {
        radio_.stream_stats([this, respond = begin(seat, command)](Answer<Radio::StreamStats> done) {
            Seat* to = listener();
            if (!done || to == nullptr) {
                respond(refuse(code::kNoEngine, "The engine is not running."));
                return;
            }
            const auto& rows = to->line->queue.counters();
            const SoundMix* mix = to->sound.mix.get();
            respond(JsonObject()
                        .add_raw("audio", done->audio)
                        .add_raw("decoders", done->decoders)
                        .add_raw("mix", JsonObject()
                                            .add_u64("lateFrames", mix ? mix->late_frames() : 0)
                                            .add_u64("realigned", mix ? mix->realigned() : 0)
                                            .str())
                        .add_raw("rows", JsonObject()
                                             .add_u64("sent", rows.rows_sent)
                                             .add_u64("replaced", rows.rows_replaced)
                                             .str())
                        .str());
        });
    } else {
        run_radio(command, begin(seat, command));
    }
}

void Hub::run_radio(const Command& command, Respond respond)
{
    std::optional<Mix> mix;
    if (command.op == "addVrx") {
        if (const auto given_mix = object_arg(command, "mix")) {
            Mix m;
            m.gain_db = given_mix->get_double("gainDb").value_or(m.gain_db);
            m.muted = given_mix->get_bool("muted").value_or(m.muted);
            m.solo = given_mix->get_bool("solo").value_or(m.solo);
            m.spatial = given_mix->get_bool("spatial").value_or(m.spatial);
            m.gain_db = std::clamp(m.gain_db, kMixLeastDb, kMixMostDb);
            mix = m;
        }
    }
    radio_.command(command, [this, mix, respond = std::move(respond)](Answer<Outcome> done) {
        if (!done) {
            respond(std::unexpected(done.error()));
            return;
        }
        if (done->granted_hz) {
            std::vector<std::string> removed;
            for (const Receiver& r : done->removed) {
                removed.push_back(receiver_fields(with_mix(r)).str());
            }
            respond(JsonObject()
                        .add_i64("grantedHz", *done->granted_hz)
                        .add_raw("removed", json_list(removed))
                        .str());
            return;
        }
        if (!done->receiver) {
            respond(done->json);
            return;
        }
        if (mix) {
            mixes_[done->receiver->vrx] = *mix;
            if (Seat* seat = listener()) {
                send_receivers(*seat);
                send_mix(*seat);
            }
            sync_strips();
        }
        respond(receiver_fields(with_mix(*done->receiver)).str());
    });
}

void Hub::list_sources(const Seat& seat, Respond respond)
{
    radio_.list_sources([this, device = seat.device, respond = std::move(respond)](
                            Answer<std::vector<rpc::SourceDescriptor>> list) {
        if (!list) {
            respond(std::unexpected(list.error()));
            return;
        }
        remember_source();
        const auto known = devices_.find(device).value_or(Device{});
        const std::string desktop_last =
            desktop_.settings
                ? webgate::read_desktop_settings(desktop_.settings).last_source.value_or("")
                : std::string();
        std::vector<ListedSource> out;
        for (const rpc::SourceDescriptor& source : *list) {
            if (check_source_uri(source.uri)) {
                continue;  // a path on this computer, which openSource refuses
            }
            ListedSource item{.source = source, .index = static_cast<std::uint32_t>(out.size())};
            if (!source.serial.empty()) {
                if (auto own = stored_text(known, std::string(kLabelPrefix) + source.serial)) {
                    item.label = *own;
                } else if (desktop_.settings) {
                    const std::string key = ui::radio_label_key(source.serial);
                    const auto cut = key.rfind('/');
                    item.label =
                        desktop_.settings(key.substr(0, cut), key.substr(cut + 1)).value_or("");
                }
            }
            const std::string radio(radio_key(source.uri));
            if (auto own = stored_text(known, std::string(kSavedPrefix) + radio)) {
                item.saved_uri = *own;
            } else if (radio_key(desktop_last) == radio) {
                item.saved_uri = desktop_last;
            }
            out.push_back(std::move(item));
        }
        respond(sources_json(out));
    });
}

Answer<std::string> Hub::set_view(Seat& seat, const Command& command)
{
    const std::string name = *command.get_string("view");
    const std::uint8_t view = *view_from(name);
    if (!command.get_bool("on").value_or(true)) {
        seat.views.off(view);
        seat.line->queue.forget_view(view);
        sync();
        return JsonObject().add_string("view", name).add_bool("on", false).str();
    }
    Views::View wanted;
    wanted.at.center_hz = *command.get_double("centerHz");
    wanted.at.span_hz = *command.get_double("spanHz");
    wanted.at.width_px = static_cast<std::uint32_t>(*command.get_i64("widthPx"));
    if (given(command, "maxRate")) {
        wanted.max_rate = std::clamp(*command.get_double("maxRate"), 1.0, RowRate::kFull);
    }
    seat.views.set(view, wanted);
    sync();
    return JsonObject()
        .add_string("view", name)
        .add_bool("on", true)
        .add_double("centerHz", wanted.at.center_hz)
        .add_double("spanHz", wanted.at.span_hz)
        .add_u64("widthPx", wanted.at.width_px)
        .add_double("maxRate", wanted.max_rate)
        .str();
}

Answer<std::string> Hub::set_mix(Seat& seat, const Command& command)
{
    if (given(command, "vrx")) {
        const auto vrx = static_cast<std::uint32_t>(*command.get_i64("vrx"));
        if (receiver(vrx) == nullptr) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        Mix& mix = mixes_[vrx];
        mix.gain_db = given(command, "gainDb") ? *command.get_double("gainDb") : mix.gain_db;
        mix.muted = given(command, "muted") ? *command.get_bool("muted") : mix.muted;
        mix.solo = given(command, "solo") ? *command.get_bool("solo") : mix.solo;
        mix.spatial = given(command, "spatial") ? *command.get_bool("spatial") : mix.spatial;
    }
    if (given(command, "voiceGainDb")) {
        const auto kept = devices_.set_setting(seat.device, std::string(kVoiceGain),
                                               json_number(*command.get_double("voiceGainDb")));
        if (!kept) {
            return refuse(code::kRefused, kept.error().message);
        }
        send_settings(seat);
    }
    send_receivers(seat);
    send_mix(seat);
    sync_strips();
    return mix_fields(mix_items(), voice_gain(seat.device)).str();
}

Answer<std::string> Hub::set_audio(Seat& seat, const Command& command)
{
    Sound& sound = seat.sound;
    const bool on = *command.get_bool("on");
    if (given(command, "vrx")) {
        const auto vrx = static_cast<std::uint32_t>(*command.get_i64("vrx"));
        if (receiver(vrx) == nullptr) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        sound.lead = vrx;
    }
    const bool stereo =
        given(command, "stereo") ? *command.get_bool("stereo") : sound.stereo;
    if (on && (!sound.on || stereo != sound.stereo || !sound.mix)) {
        // A new stream from 0, which is what tells the client to start its
        // decoder afresh.
        sound.mix.reset();
        sound.encoder.reset();
        sound.rings.clear();
        sound.sequence = 0;
        seat.line->queue.forget_sound();
    }
    sound.on = on;
    sound.stereo = stereo;
    if (!on) {
        seat.line->queue.forget_sound();
    }
    sync();
    return JsonObject()
        .add_bool("on", sound.on)
        .add_u64("vrx", sound.lead)
        .add_bool("stereo", sound.stereo)
        .str();
}

Answer<std::string> Hub::set_passband(Seat& seat, const Command& command)
{
    const auto vrx = static_cast<std::uint32_t>(*command.get_i64("vrx"));
    if (receiver(vrx) == nullptr) {
        return refuse(code::kGone, "That receiver is gone.");
    }
    const bool on = *command.get_bool("on");
    if (on) {
        seat.passbands[vrx] = {.raw = command.get_bool("raw").value_or(false),
                               .audio = command.get_bool("audio").value_or(false),
                               .symbols = command.get_bool("symbols").value_or(false)};
        seat.passband_info_due.erase(vrx);
    } else {
        seat.passbands.erase(vrx);
        seat.line->queue.forget_passband(vrx);
    }
    sync();
    return JsonObject().add_u64("vrx", vrx).add_bool("on", on).str();
}

Answer<std::string> Hub::label_source(const Seat& seat, const Command& command)
{
    const std::string serial = *command.get_string("serial");
    const std::string label = clean_device_name(*command.get_string("label"));
    const bool empty = command.get_string("label")->empty();
    if (const auto known = devices_.find(seat.device); known && !empty) {
        const auto labels = std::ranges::count_if(known->settings, [](const auto& setting) {
            return setting.first.starts_with(kLabelPrefix);
        });
        if (labels >= kMostLabels &&
            !known->settings.contains(std::string(kLabelPrefix) + serial)) {
            return refuse(code::kRefused, "There are too many labels already.");
        }
    }
    const auto kept = devices_.set_setting(
        seat.device, std::string(kLabelPrefix) + serial,
        empty ? std::nullopt : std::optional(json_string(label)));
    if (!kept) {
        return refuse(code::kRefused, kept.error().message);
    }
    return JsonObject().add_string("serial", serial).add_string("label", empty ? "" : label).str();
}

// ---- Settings ------------------------------------------------------------------------------

double Hub::voice_gain(const std::string& device)
{
    for (const SettingItem& item : settings_of(device)) {
        if (item.name == kVoiceGain) {
            const auto wrapped = as_args(R"({"value":)" + item.value + "}");
            return wrapped ? wrapped->get_double("value").value_or(0.0) : 0.0;
        }
    }
    return 0.0;
}

std::vector<SettingItem> Hub::settings_of(const std::string& device)
{
    const ui::DisplaySettings d = display_.current();
    const auto flag = [](bool on) { return std::string(on ? "true" : "false"); };
    std::vector<SettingItem> items = {
        {.name = "waterfallTheme",
         .value = json_string(ui::colour_map::kThemes[d.waterfall_theme].id)},
        {.name = "waterfallContrast", .value = json_number(d.waterfall_contrast)},
        {.name = "spectrumRangeFit", .value = json_number(d.spectrum_range_fit)},
        {.name = "spectrumSmoothing", .value = json_number(d.spectrum_smoothing)},
        {.name = std::string(kVoiceGain), .value = json_number(voice_.current())},
    };
    // Whatever the client has set of these is its own.
    if (const auto known = devices_.find(device)) {
        for (SettingItem& item : items) {
            if (const auto it = known->settings.find(item.name); it != known->settings.end()) {
                item.value = it->second;
                item.from_client = true;
            }
        }
    }
    // The desktop's alone.
    items.push_back({.name = "oledBlack", .value = flag(d.oled_black)});
    items.push_back({.name = "waterfallPivot", .value = json_number(d.waterfall_pivot)});
    items.push_back({.name = "waterfallAutoPivot", .value = flag(d.waterfall_auto_pivot)});
    items.push_back({.name = "floorPinned", .value = flag(d.pins.floor_pinned)});
    items.push_back({.name = "floorDb", .value = json_number(d.pins.floor_db)});
    items.push_back({.name = "ceilingPinned", .value = flag(d.pins.ceiling_pinned)});
    items.push_back({.name = "ceilingDb", .value = json_number(d.pins.ceiling_db)});
    return items;
}

Answer<std::string> Hub::set_setting(Seat& seat, const Command& command)
{
    const std::string name = *command.get_string("name");
    std::optional<std::string> value;
    if (given(command, "value")) {
        if (name == "waterfallTheme") {
            const auto id = command.get_string("value");
            if (!id || std::ranges::none_of(ui::colour_map::kThemes,
                                            [&](const auto& t) { return *id == t.id; })) {
                return refuse(code::kBadArgs, "value must be the id of a theme.");
            }
            value = json_string(*id);
        } else {
            const auto number = command.get_double("value");
            if (name == "waterfallContrast" || name == "spectrumRangeFit" ||
                name == "spectrumSmoothing" || name == kVoiceGain) {
                if (!number || !std::isfinite(*number)) {
                    return refuse(code::kBadArgs, "value must be a number.");
                }
                value = json_number(name == "waterfallContrast"
                                        ? ui::clamp_waterfall_contrast(*number)
                                    : name == "spectrumRangeFit" ? ui::clamp_range_fit(*number)
                                    : name == kVoiceGain
                                        ? std::clamp(*number, 0.0, kVoiceGainMostDb)
                                        : ui::clamp_smoothing(*number));
            }
        }
    }
    const auto items = settings_of(seat.device);
    const auto known = std::ranges::find(items, name, &SettingItem::name);
    const bool settable = name == "waterfallTheme" || name == "waterfallContrast" ||
                          name == "spectrumRangeFit" || name == "spectrumSmoothing" ||
                          name == kVoiceGain;
    if (!settable) {
        return refuse(code::kRefused, known == items.end()
                                          ? "There is no setting with that name."
                                          : "That setting can only be changed on the desktop.");
    }
    if (const auto kept = devices_.set_setting(seat.device, name, value); !kept) {
        return refuse(code::kRefused, kept.error().message);
    }
    if (held_) {
        send_settings(seat);
        send_mix(seat);
        sync_strips();
    }
    const auto after = settings_of(seat.device);
    return setting_reply(*std::ranges::find(after, name, &SettingItem::name));
}

// Where this radio was left, for the client whose radio it is. Written when it is
// let go or has stood still for a moment, not at every step of a drag.
void Hub::remember_source()
{
    if (holder_.empty() || !source_.open || source_.backend == "synthetic") {
        return;
    }
    const std::string uri = Radio::address_of(source_);
    if (uri == source_saved_) {
        return;
    }
    source_saved_ = uri;
    static_cast<void>(devices_.set_setting(
        holder_, std::string(kSavedPrefix) + std::string(radio_key(uri)), json_string(uri)));
}

// ---- Keeping the radio at what the listener wants --------------------------------------------

void Hub::sync()
{
    if (!held_) {
        return;
    }
    Seat* seat = listener();
    const bool watching = seat != nullptr && seat->foreground;
    Radio::Interest wanted;
    if (watching) {
        wanted.spectrum = seat->views.any();
        wanted.meter = true;
        wanted.detections = true;
        wanted.lead = receiver(seat->sound.lead) != nullptr ? seat->sound.lead
                      : receivers_.empty()                  ? 0
                                                            : receivers_.front().vrx;
    }
    if (wanted != interest_) {
        interest_ = wanted;
        radio_.set_interest(wanted);
    }
    const Radio::PassbandWishes wishes = watching ? seat->passbands : Radio::PassbandWishes{};
    if (wishes != wished_) {
        wished_ = wishes;
        radio_.set_passbands(wishes);
    }
    sync_sound();
}

void Hub::sync_sound()
{
    Seat* seat = holder();
    if (seat == nullptr) {
        return;
    }
    Sound& sound = seat->sound;
    if (!sound.on || seat->line == nullptr) {
        if (sound.mix) {
            sound.mix.reset();
            sound.encoder.reset();
            sound.rings.clear();
            radio_.set_sound({});
        }
        return;
    }
    if (!sound.mix) {
        const int channels = sound.stereo ? 2 : 1;
        auto encoder = SoundEncoder::create(channels);
        if (!encoder) {
            sound.on = false;
            return;
        }
        sound.encoder = std::move(*encoder);
        sound.mix = std::make_unique<SoundMix>(channels);
        sound.due = Clock::now();
    }
    bool changed = false;
    std::erase_if(sound.rings, [&](const auto& entry) {
        if (receiver(entry.first) != nullptr) {
            return false;
        }
        sound.mix->remove(entry.first);
        changed = true;
        return true;
    });
    for (const Receiver& r : receivers_) {
        if (!sound.rings.contains(r.vrx)) {
            if (auto ring = sound.mix->add(r.vrx)) {
                sound.rings.emplace(r.vrx, std::move(ring));
                changed = true;
            }
        }
    }
    if (changed) {
        radio_.set_sound(sound.rings);
    }
    sync_strips();
}

void Hub::sync_strips()
{
    Seat* seat = holder();
    if (seat == nullptr || !seat->sound.mix) {
        return;
    }
    std::map<std::uint32_t, SoundMix::Strip> strips;
    for (const Receiver& r : receivers_) {
        strips[r.vrx] = {.mix = with_mix(r).mix, .mode = r.params.demod, .hz = r.hz};
    }
    const double half = static_cast<double>(source_.rate_hz) / 2.0;
    const auto center = static_cast<double>(source_.center_hz);
    seat->sound.mix->set_strips(strips, seat->sound.lead, voice_gain(seat->device), center - half,
                                center + half);
}

void Hub::make_sound(Seat& seat, Clock::time_point now)
{
    Sound& sound = seat.sound;
    // After a stall there is no use in the packets nobody heard.
    if (now - sound.due > 200ms) {
        sound.due = now;
    }
    bool any = false;
    while (sound.due <= now) {
        sound.due += 20ms;
        const auto steady = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                now.time_since_epoch())
                                .count();
        const std::vector<float>& samples = sound.mix->pull(steady);
        auto packet = sound.encoder->encode(samples.data());
        if (!packet) {
            continue;
        }
        const auto lag = static_cast<std::int64_t>(sound.mix->lag_seconds() * 1e9);
        seat.line->queue.sound({.sequence = sound.sequence++,
                                .time_ns = unix_ns() - lag,
                                .channels = static_cast<std::uint8_t>(sound.mix->channels()),
                                .opus = std::move(*packet)});
        any = true;
    }
    if (any) {
        seat.line->wake();
    }
}

// ---- The clock --------------------------------------------------------------------------------

std::chrono::milliseconds Hub::tick(Clock::time_point now)
{
    if (stopping_) {
        return 1000ms;
    }
    const auto due = [now](Clock::time_point& next, std::chrono::milliseconds every) {
        if (now < next) {
            return false;
        }
        next = now + every;
        return true;
    };

    // Replies that did not come in time.
    std::vector<Pending> late;
    std::erase_if(pending_, [&](const auto& entry) {
        if (entry.second.deadline > now) {
            return false;
        }
        late.push_back(entry.second);
        return true;
    });
    for (const Pending& pending : late) {
        if (Seat* seat = seat_of(pending.line)) {
            send(*seat, error_reply(pending.command,
                                    {code::kTimeout, "The engine did not answer in time."}));
        }
    }

    // Connections that went quiet, and sessions nobody came back to.
    std::vector<std::string> gone;
    bool someone = false;
    bool closed = false;
    for (auto& [device, seat] : seats_) {
        if (seat->line == nullptr) {
            const auto wait = seat->sound.on ? timing_.linger_with_sound : timing_.linger;
            if (!seat->gone_since || now - *seat->gone_since >= wait) {
                gone.push_back(device);
            }
            continue;
        }
        someone = true;
        const OutQueue& queue = seat->line->queue;
        if (queue.empty() || queue.taken() != seat->taken) {
            seat->taken = queue.taken();
            seat->taken_at = now;
        }
        const bool silent = now - seat->heard >= timing_.silent;
        if (silent || now - seat->taken_at >= timing_.stalled) {
            close(*seat, silent ? "silent" : "stalled");
            closed = true;
            if (holder_ != device) {
                gone.push_back(device);
            }
            continue;
        }
        if (now - seat->pinged >= timing_.ping || (seat->ping_at && now >= *seat->ping_at)) {
            seat->pinged = now;
            seat->ping_at.reset();
            send(*seat, ping_event());
        }
    }
    for (const std::string& device : gone) {
        forget(device);
    }
    if (closed) {
        sync();
        notify();
    }

    if (Seat* seat = holder(); seat != nullptr && reclaim_at_ && now >= *reclaim_at_) {
        claim(*seat, rpc::LoginMode::Claim, true);
    }
    if (held_ && due(radio_due_, 100ms)) {
        const Seat* to = listener();
        radio_.set_images_waiting(to != nullptr ? to->line->queue.image_bytes() : 0);
        radio_.tick();
    }
    Seat* seat = listener();
    if (seat != nullptr && due(rate_due_, 250ms)) {
        seat->rate.observe(seat->line->queue.counters().rows_replaced, now);
    }
    if (due(second_due_, 1000ms)) {
        if (seat != nullptr) {
            send_settings(*seat);
            send_mix(*seat);
            sync_strips();
            // Unchanged for a second is where it was left.
            const std::string uri = source_.open ? Radio::address_of(source_) : std::string();
            if (uri == source_seen_) {
                remember_source();
            }
            source_seen_ = uri;
        }
        if (holder_.empty() && (someone || watched_)) {
            radio_.look();
        }
    }
    if (seat != nullptr && seat->sound.mix) {
        make_sound(*seat, now);
        return 10ms;
    }
    return someone || held_ ? 50ms : 500ms;
}

}  // namespace revenant::gateway
