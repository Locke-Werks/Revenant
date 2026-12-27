#include "tools/gateway/parts/rds/part.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "models/rds_services.h"
#include "models/rds_text.h"
#include "models/rds_view.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr auto kPoll = 1s;
// A receiver the engine will not read, or an engine that is late.
constexpr auto kRetry = 10s;

constexpr std::string_view kKeptRegion = "rds:region";
// The desktop starts at RBDS and does not save its choice.
constexpr rpc::RdsRegion kDefaultRegion = rpc::RdsRegion::Rbds;

constexpr std::size_t kPsLength = 8;
constexpr std::size_t kRtLength = 64;
constexpr std::size_t kMostFrequencies = 128;
constexpr std::size_t kMostNetworks = 32;
constexpr std::size_t kMostOda = 32;
constexpr std::size_t kMostTmc = 512;
constexpr std::size_t kMostName = 64;
constexpr std::size_t kMostSentence = 500;

[[nodiscard]] std::string_view region_name(rpc::RdsRegion region)
{
    return region == rpc::RdsRegion::Rbds ? "rbds" : "rds";
}

[[nodiscard]] std::optional<rpc::RdsRegion> region_from(std::string_view name)
{
    if (name == "rds") {
        return rpc::RdsRegion::Rds;
    }
    if (name == "rbds") {
        return rpc::RdsRegion::Rbds;
    }
    return std::nullopt;
}

[[nodiscard]] std::string region_json(rpc::RdsRegion region)
{
    return JsonObject().add_string("region", region_name(region)).str();
}

[[nodiscard]] std::optional<Refusal> check_region(const Command& command)
{
    if (!region_from(*command.get_string("region"))) {
        return bad("region must be rds or rbds.");
    }
    return std::nullopt;
}

constexpr Argument kSetRegion[] = {kVrx, {"region", Kind::Text, true, 0, 8}};
constexpr Operation kOperations[] = {{"setRdsRegion", kSetRegion, false, check_region}};

template <class T>
void cut(std::vector<T>& items, std::size_t most)
{
    if (items.size() > most) {
        items.resize(most);
    }
}

void add_flag(JsonObject& out, std::string_view key, bool value, bool valid)
{
    if (valid) {
        out.add_bool(key, value);
    } else {
        out.add_null(key);
    }
}

void add_text(JsonObject& out, std::string_view key, const ui::RdsText& text)
{
    if (text.empty()) {
        out.add_null(key);
    } else {
        out.add_string(key, text.text);
    }
}

[[nodiscard]] std::string segments_json(const ui::RdsText& text)
{
    return JsonObject()
        .add_i64("received", text.segments_received)
        .add_i64("total", text.segments_total)
        .str();
}

[[nodiscard]] std::string frequencies_json(const std::vector<std::int64_t>& all)
{
    std::vector<std::string> out;
    for (const std::int64_t hz : all) {
        if (out.size() == kMostFrequencies) {
            break;
        }
        if (hz > 0 && hz <= kMaxHz) {
            out.push_back(std::to_string(hz));
        }
    }
    return json_list(out);
}

[[nodiscard]] std::string group_name(std::uint8_t type, bool version_b)
{
    return std::format("{}{}", type, version_b ? 'B' : 'A');
}

[[nodiscard]] std::string_view state_name(ui::RdsState state)
{
    switch (state) {
    case ui::RdsState::Idle:
    case ui::RdsState::Faulted:
        return "stopped";
    case ui::RdsState::Retuning:
        return "retuning";
    case ui::RdsState::Unlocked:
        return "noSubcarrier";
    case ui::RdsState::Acquiring:
        return "acquiring";
    case ui::RdsState::Syncing:
        return "syncing";
    case ui::RdsState::Decoding:
        return "decoding";
    }
    return "stopped";
}

[[nodiscard]] std::string_view lock_name(rpc::RdsLock lock)
{
    switch (lock) {
    case rpc::RdsLock::Unlocked:
        return "unlocked";
    case rpc::RdsLock::Acquiring:
        return "acquiring";
    case rpc::RdsLock::Locked:
        return "locked";
    }
    return "unlocked";
}

[[nodiscard]] std::string_view sync_name(rpc::RdsSync sync)
{
    switch (sync) {
    case rpc::RdsSync::Hunting:
        return "hunting";
    case rpc::RdsSync::PreSync:
        return "preSync";
    case rpc::RdsSync::Synced:
        return "synced";
    }
    return "hunting";
}

[[nodiscard]] std::string health_json(const rpc::RdsStation& station, std::string_view refusal)
{
    const rpc::RdsHealth& h = station.health;
    return JsonObject()
        .add_string("state", state_name(ui::make_rds_view(station, true, refusal).state))
        .add_string("lock", lock_name(h.lock))
        .add_string("sync", sync_name(h.sync))
        .add_double("quality", std::round(h.quality * 1000.0) / 1000.0)
        .add_u64("blocksGood", h.blocks_good)
        .add_u64("blocksCorrected", h.blocks_corrected)
        .add_u64("blocksDropped", h.blocks_dropped)
        .str();
}

[[nodiscard]] bool plausible(const rpc::RdsClockTime& c)
{
    return c.valid && c.month >= 1 && c.month <= 12 && c.day >= 1 && c.day <= 31 && c.hour >= 0 &&
           c.hour <= 23 && c.minute >= 0 && c.minute <= 59;
}

[[nodiscard]] std::string clock_json(const rpc::RdsClockTime& c)
{
    return JsonObject()
        .add_i64("year", c.year)
        .add_i64("month", c.month)
        .add_i64("day", c.day)
        .add_i64("hour", c.hour)
        .add_i64("minute", c.minute)
        .add_i64("offsetMinutes", std::int64_t{c.offset_half_hours} * 30)
        .str();
}

[[nodiscard]] std::string network_json(const rpc::RdsEonEntry& e)
{
    JsonObject out;
    out.add_u64("pi", e.pi);
    add_text(out, "ps", ui::render_rds_text(e.ps, e.ps_received, 2, kPsLength));
    out.add_bool("tp", e.tp);
    add_flag(out, "ta", e.ta, e.ta_valid);
    if (e.pty_valid) {
        out.add_u64("ptyCode", e.pty);
    } else {
        out.add_null("ptyCode");
    }
    return out.add_raw("af", frequencies_json(e.af)).str();
}

[[nodiscard]] std::string tmc_json(const rpc::RdsStation& station, const ui::RdsTmcView& view)
{
    const std::size_t confirmed = view.payloads.size() + view.payloads_not_listed;
    JsonObject out;
    out.add_bool("announced", view.announced).add_u64("groups", station.tmc.groups);
    out.add_u64("confirmed", confirmed);
    out.add_u64("heardOnce", station.tmc.messages.size() - confirmed);
    return out.add_raw("payloads", strings(view.payloads)).str();
}

class Rds final : public Part {
public:
    std::string_view name() const override { return "rds"; }
    std::span<const Operation> operations() const override { return rds_operations(); }

    Answer<Outcome> run(const webgate::Command& command, Bench& bench) override
    {
        const auto vrx = static_cast<std::uint32_t>(*command.get_u64("vrx"));
        const rpc::RdsRegion region = *region_from(*command.get_string("region"));
        const auto placed = bench.receiver(vrx);
        if (!placed) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        if (placed->receiver->params.demod != rpc::Demod::Wfm) {
            return refuse(code::kRefused, "RDS is read from wfm receivers only.");
        }
        sync(bench);
        Reading& r = readings_.at(vrx);
        // The engine clears what it has read when it is given a region, the one
        // it had included.
        if (r.written != region) {
            if (const auto set = bench.client()->set_rds_region(r.engine, region); !set) {
                return std::unexpected(engine_refusal(set.error()));
            }
            r.written = region;
            r.next = {};
        }
        r.region = region;
        if (region != region_) {
            region_ = region;
            if (const auto kept = bench.keep(kKeptRegion, region_json(region)); !kept) {
                return std::unexpected(unsaved_refusal(kept.error()));
            }
        }
        return Outcome{.json = rds_region_reply(vrx, region)};
    }

    void started(Bench& bench) override
    {
        region_ = kDefaultRegion;
        if (const auto kept = bench.kept(kKeptRegion)) {
            if (const auto object = as_args(*kept)) {
                const auto text = object->get_string("region");
                region_ = (text ? region_from(*text) : std::nullopt).value_or(kDefaultRegion);
            }
        }
        sync(bench);
    }

    void stopped() override
    {
        for (auto& [vrx, reading] : readings_) {
            reading.engine = 0;
            reading.written.reset();
        }
    }

    void reset() override
    {
        readings_.clear();
        region_ = kDefaultRegion;
    }

    void receivers_changed(Bench& bench) override { sync(bench); }

    void receiver_gone(Bench& bench, std::uint32_t vrx, std::string_view) override
    {
        if (readings_.erase(vrx) != 0) {
            bench.untell(key(vrx));
        }
    }

    // One call to the engine at most, for the receiver that has waited longest.
    void tick(Bench& bench, Clock::time_point now) override
    {
        rpc::Client* client = bench.client();
        if (client == nullptr) {
            return;
        }
        sync(bench);
        const auto it = std::ranges::min_element(
            readings_, {}, [](const auto& entry) { return entry.second.next; });
        if (it == readings_.end() || it->second.next > now) {
            return;
        }
        auto& [vrx, r] = *it;
        if (!r.written) {
            if (const auto set = client->set_rds_region(r.engine, r.region); !set) {
                failed(bench, vrx, r, set.error(), now);
                return;
            }
            r.written = r.region;
            return;
        }
        auto station = client->rds_station(r.engine);
        if (!station) {
            failed(bench, vrx, r, station.error(), now);
            return;
        }
        r.next = now + (station->fault.empty() ? Clock::duration(kPoll) : Clock::duration(kRetry));
        station->fault = engine_sentence(station->fault, "RDS cannot be read from this receiver.");
        bench.tell(key(vrx), rds_event(vrx, std::move(*station)));
    }

private:
    struct Reading {
        std::uint64_t engine = 0;
        rpc::RdsRegion region = kDefaultRegion;
        std::optional<rpc::RdsRegion> written;  // to this engine number
        Clock::time_point next;
    };

    [[nodiscard]] static std::string key(std::uint32_t vrx) { return std::format("rds:{}", vrx); }

    void failed(Bench& bench, std::uint32_t vrx, Reading& r, const Error& error,
                Clock::time_point now)
    {
        r.next = now + kRetry;
        const Refusal refusal = engine_refusal(error);
        // A late or lost engine says nothing about the receiver.
        if (refusal.code == code::kRefused) {
            rpc::RdsStation none;
            none.region = r.region;
            bench.tell(key(vrx), rds_event(vrx, std::move(none), refusal.message));
        }
    }

    // Only a wfm receiver is read, as on the desktop: the engine reads it beside
    // the sound, where any other mode would have to be rebuilt for it.
    void sync(Bench& bench)
    {
        std::set<std::uint32_t> there;
        for (const Bench::Placed& placed : bench.all()) {
            if (placed.receiver->params.demod != rpc::Demod::Wfm) {
                continue;
            }
            const std::uint32_t vrx = placed.receiver->vrx;
            there.insert(vrx);
            Reading& r = readings_.try_emplace(vrx, Reading{.region = region_}).first->second;
            if (r.engine != placed.engine) {
                r.engine = placed.engine;
                r.written.reset();
                r.next = {};
            }
        }
        std::erase_if(readings_, [&](const auto& entry) {
            if (there.contains(entry.first)) {
                return false;
            }
            bench.untell(key(entry.first));
            return true;
        });
    }

    std::map<std::uint32_t, Reading> readings_;
    // What a new receiver starts with: the client's last choice.
    rpc::RdsRegion region_ = kDefaultRegion;
};

}  // namespace

std::span<const Operation> rds_operations() { return kOperations; }

std::unique_ptr<Part> make_rds() { return std::make_unique<Rds>(); }

std::string rds_event(std::uint32_t vrx, rpc::RdsStation s, std::string_view refusal)
{
    // Before the views below, which count on the sizes the standard gives.
    cut(s.rt, kRtLength);
    cut(s.oda, kMostOda);
    cut(s.eon, kMostNetworks);
    cut(s.tmc.messages, kMostTmc);

    const ui::RdsText ps = ui::render_rds_text(s.ps, s.ps_received, 2, kPsLength);
    const ui::RdsText rt =
        ui::render_rds_text(s.rt, s.rt_received, s.rt_version_b ? 2 : 4, s.rt_length);

    JsonObject out;
    out.add_u64("vrx", vrx);
    if (s.pi_valid) {
        out.add_u64("pi", s.pi);
    } else {
        out.add_null("pi");
    }
    if (s.pi_valid && !s.call_sign.empty()) {
        out.add_string("callSign", plain_text(s.call_sign, kMostName));
    } else {
        out.add_null("callSign");
    }
    add_text(out, "ps", ps);
    add_text(out, "rt", rt);
    if (s.pty_valid) {
        out.add_raw("pty", JsonObject()
                               .add_u64("code", s.pty)
                               .add_string("name", plain_text(s.pty_long_name, kMostName))
                               .str());
    } else {
        out.add_null("pty");
    }
    if (const ui::RdsPtynView ptyn = ui::make_ptyn_view(s); !ptyn.empty()) {
        std::string text;
        for (const ui::RdsRun& run : ptyn.runs) {
            text += run.text;
        }
        out.add_raw("ptyn", JsonObject()
                                .add_string("text", text)
                                .add_bool("corrected", ptyn.segments_corrected > 0)
                                .str());
    }
    add_flag(out, "tp", s.tp, s.tp_valid);
    add_flag(out, "ta", s.ta, s.ta_valid);
    add_flag(out, "music", s.music, s.music_valid);
    out.add_string("region", region_name(s.region));
    out.add_raw("health", health_json(s, refusal));
    out.add_raw("segments", JsonObject()
                                .add_raw("ps", segments_json(ps))
                                .add_raw("rt", segments_json(rt))
                                .str());
    out.add_raw("af", JsonObject()
                          .add_raw("hz", frequencies_json(s.af))
                          .add_u64("announced", s.af_announced)
                          .str());
    if (plausible(s.clock)) {
        out.add_raw("clock", clock_json(s.clock));
    }
    if (!s.eon.empty()) {
        std::vector<std::string> networks;
        for (const rpc::RdsEonEntry& e : s.eon) {
            networks.push_back(network_json(e));
        }
        out.add_raw("eon", json_list(networks));
    }
    if (!s.oda.empty()) {
        std::vector<std::string> uses;
        for (const rpc::RdsOda& o : s.oda) {
            uses.push_back(JsonObject()
                               .add_string("group", group_name(o.group_type, o.version_b))
                               .add_u64("aid", o.aid)
                               .add_u64("message", o.message)
                               .str());
        }
        out.add_raw("oda", json_list(uses));
    }
    if (const ui::RdsTmcView tmc = ui::make_tmc_view(s); tmc.shown) {
        out.add_raw("tmc", tmc_json(s, tmc));
    }
    if (const ui::RdsEwsView ews = ui::make_ews_view(s); ews.sent) {
        out.add_raw("ews", JsonObject()
                               .add_u64("groups", s.ews.groups)
                               .add_string("text", ews.detail)
                               .str());
    }
    if (const std::string_view why = refusal.empty() ? std::string_view(s.fault) : refusal;
        !why.empty()) {
        out.add_string("refusal", plain_text(why, kMostSentence));
    }
    return event("rds", out);
}

std::string rds_region_reply(std::uint32_t vrx, rpc::RdsRegion region)
{
    return JsonObject().add_u64("vrx", vrx).add_string("region", region_name(region)).str();
}

}  // namespace revenant::gateway
