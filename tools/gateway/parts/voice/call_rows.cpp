#include "tools/gateway/parts/voice/call_rows.h"

#include <algorithm>
#include <utility>

#include "models/trunk_aliases.h"
#include "tools/gateway/events.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

constexpr std::size_t kMostTrunkCalls = 100;

// Only the group calls of these two have a talkgroup number.
[[nodiscard]] const std::string* alias_for(const ui::CallRow& row, const AliasTable& aliases)
{
    std::uint32_t talkgroup = 0;
    if (!row.group || (row.protocol != "P25" && row.protocol != "DMR") ||
        !ui::trunk_text_detail::number(row.target, talkgroup)) {
        return nullptr;
    }
    return aliases.find(row.system, talkgroup);
}

[[nodiscard]] std::string rows_event(std::string_view name, bool whole,
                                     const std::vector<std::string>& items)
{
    return event(name, JsonObject().add_bool("whole", whole).add_raw("items", json_list(items)));
}

}  // namespace

std::string call_row_json(const ui::CallRow& row, const AliasTable& aliases)
{
    JsonObject o;
    o.add_u64("id", row.serial)
        .add_string("protocol", plain_text(row.protocol, kMostPlainName))
        .add_string("system", plain_text(row.system, kMostPlainName))
        .add_string("target", plain_text(row.target, kMostPlainName));
    if (const std::string* alias = alias_for(row, aliases)) {
        o.add_string("alias", *alias);
    }
    return o.add_string("source", plain_text(row.source, kMostPlainName))
        .add_bool("group", row.group)
        .add_bool("encrypted", row.encrypted)
        .add_bool("emergency", row.emergency)
        .add_i64("frequencyHz", row.frequency_hz)
        .add_u64("vrx", row.vrx)
        .add_i64("slot", row.slot)
        .add_string("owner", plain_text(row.owner, kMostPlainName))
        .add_i64("firstMs", row.first_ms)
        .add_i64("lastMs", row.last_ms)
        .add_string("state", row.granted ? "granted" : row.active ? "live" : "ended")
        .add_u64("count", row.count)
        .str();
}

std::optional<CallRows::Telling> CallRows::tell(std::string_view name,
                                                const std::deque<ui::CallRow>& rows,
                                                const AliasTable& aliases)
{
    std::map<std::uint64_t, std::string> now;
    std::vector<std::string> all;
    std::vector<std::string> changed;
    all.reserve(rows.size());
    for (const ui::CallRow& row : rows) {
        std::string json = call_row_json(row, aliases);
        const auto before = told_.find(row.serial);
        if (before == told_.end() || before->second != json) {
            changed.push_back(json);
        }
        all.push_back(json);
        now.emplace(row.serial, std::move(json));
    }
    told_ = std::move(now);
    const bool fresh = std::exchange(fresh_, false);
    if (!fresh && changed.empty()) {
        return std::nullopt;
    }
    Telling out{.whole = rows_event(name, true, all), .change = {}};
    if (!fresh) {
        out.change = rows_event(name, false, changed);
    }
    return out;
}

void CallRows::start_over()
{
    told_.clear();
    fresh_ = true;
}

std::string follow_json(const std::optional<Follow>& follow)
{
    return follow ? JsonObject()
                        .add_u64("vrx", follow->vrx)
                        .add_u64("maxFollowers", follow->max_followers)
                        .str()
                  : "null";
}

std::string dv_event(bool auto_dv, bool auto_voice, const std::optional<Follow>& follow,
                     std::uint32_t max_followers)
{
    return event("dv", JsonObject()
                           .add_bool("autoDv", auto_dv)
                           .add_bool("autoVoice", auto_voice)
                           .add_raw("follow", follow_json(follow))
                           .add_u64("maxFollowers", max_followers));
}

std::string auto_dv_reply(bool on, const std::optional<Follow>& follow)
{
    return JsonObject().add_bool("on", on).add_raw("follow", follow_json(follow)).str();
}

std::string trunk_follow_reply(std::uint32_t vrx, bool on, std::uint32_t max_followers,
                               bool auto_dv)
{
    return JsonObject()
        .add_u64("vrx", vrx)
        .add_bool("on", on)
        .add_u64("maxFollowers", max_followers)
        .add_bool("autoDv", auto_dv)
        .str();
}

std::string trunk_event(const TrunkState& trunk, const AliasTable& aliases, const TrunkRules* rules)
{
    std::vector<std::string> calls;
    for (const rpc::TrunkCallInfo& call : trunk.calls) {
        if (calls.size() >= kMostTrunkCalls) {
            break;
        }
        JsonObject o;
        o.add_u64("id", call.id).add_u64("talkgroup", call.talkgroup);
        if (const std::string* alias = aliases.find(trunk.system, call.talkgroup)) {
            o.add_string("alias", *alias);
        }
        if (call.source) {
            o.add_u64("source", *call.source);
        }
        o.add_i64("frequencyHz", call.frequency_hz)
            .add_bool("encrypted", call.encrypted)
            .add_bool("emergency", call.emergency)
            .add_u64("vrx", call.vrx)
            .add_i64("startMs", call.start_ns / 1'000'000);
        if (!call.active) {
            o.add_i64("endMs", call.end_ns / 1'000'000);
        }
        if (!call.skip.empty()) {
            o.add_string("skip", plain_text(call.skip, kMostPlainName));
        }
        if (!call.end_reason.empty()) {
            o.add_string("endReason", plain_text(call.end_reason, kMostPlainName));
        }
        calls.push_back(o.str());
    }
    JsonObject out;
    out.add_bool("on", trunk.on)
        .add_u64("vrx", trunk.vrx)
        .add_u64("maxFollowers", trunk.max_followers)
        .add_u64("tsbks", trunk.tsbks)
        .add_u64("grants", trunk.grants);
    if (!trunk.note.empty()) {
        out.add_string("note", plain_text(trunk.note, kMostPlainSentence));
    }
    if (!trunk.fault.empty()) {
        out.add_string("fault", plain_text(trunk.fault, kMostPlainSentence));
    }
    out.add_raw("calls", json_list(calls));
    if (rules != nullptr) {
        out.add_raw("rules", rules_fields(*rules).str());
    }
    return event("trunk", out);
}

}  // namespace revenant::gateway
