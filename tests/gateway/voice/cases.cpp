#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/voice/aliases.h"
#include "tools/gateway/parts/voice/call_rows.h"
#include "tools/gateway/parts/voice/rules.h"

namespace revenant::gateway::fixtures {

namespace {

constexpr std::int64_t kNoonMs = kNoonNs / 1'000'000;

[[nodiscard]] AliasTable names()
{
    AliasTable t;
    t.set("NAC 293", 100, "Fire dispatch");
    t.set("", 200, "Public works");
    return t;
}

[[nodiscard]] ui::CallRow live_call()
{
    ui::CallRow row;
    row.serial = 12;
    row.protocol = "P25";
    row.system = "NAC 293";
    row.target = "100";
    row.source = "7001";
    row.frequency_hz = 99'750'000;
    row.vrx = 5;
    row.owner = "trunk";
    row.first_ms = kNoonMs;
    row.last_ms = kNoonMs + 1'260;
    row.active = true;
    row.count = 7;
    return row;
}

[[nodiscard]] ui::CallRow ended_call()
{
    ui::CallRow row;
    row.serial = 9;
    row.protocol = "D-STAR";
    row.system = "EXAMPLE B";
    row.target = "CQCQCQ";
    row.source = "N0CALL";
    row.group = false;
    row.frequency_hz = 100'200'000;
    row.vrx = 4;
    row.owner = "client";
    row.first_ms = kNoonMs - 60'000;
    row.last_ms = kNoonMs - 52'000;
    row.count = 20;
    return row;
}

[[nodiscard]] ui::CallRow talkgroup()
{
    ui::CallRow row = live_call();
    row.serial = 3;
    row.first_ms = kNoonMs - 600'000;
    row.count = 4;
    return row;
}

void rows(Cases& cases, const std::string& name, const ui::CallRow& row, const ui::CallRow& other)
{
    CallRows list;
    cases.event(name + " whole", list.tell(name, {row, other}, names())->whole);
    ui::CallRow ended = row;
    ended.active = false;
    ended.last_ms += 180;
    ++ended.count;
    cases.event(name + " changed", *list.tell(name, {ended, other}, names())->change);
    list.start_over();
    cases.event(name + " cleared", list.tell(name, {}, names())->whole);
}

}  // namespace

void add_voice(Cases& cases)
{
    const Follow follow{.vrx = 3, .max_followers = 4};
    cases.valid("autoDv", R"({"on":true})", auto_dv_reply(true, {}));
    cases.valid("autoDv", R"({"on":false})", auto_dv_reply(false, follow));
    cases.valid("autoVoice", R"({"on":true})", R"({"on":true})");
    cases.valid("trunkFollow", R"({"vrx":3,"on":true,"maxFollowers":4})",
                trunk_follow_reply(3, true, 4, false));
    cases.valid("trunkFollow", R"({"vrx":3,"on":false})", trunk_follow_reply(3, false, 4, false));

    const TrunkRules rules{
        .allow = "100, 200", .deny = "300, dispatch", .priority = "100=5", .solo = {}};
    TrunkRules solo = rules;
    solo.solo = 100;
    cases.valid("setTrunkRules", R"({"allow":"100, 200","deny":"300, dispatch","priority":"100=5"})",
                rules_reply(rules));
    cases.valid("setTrunkRules", R"({"solo":100})", rules_reply(solo));
    cases.valid("setTrunkRules", R"({"solo":null})", rules_reply(rules));
    cases.valid("setTrunkAliases",
                R"({"items":[{"system":"NAC 293","talkgroup":100,"alias":"Fire dispatch"},)"
                R"({"system":"","talkgroup":200,"alias":"Public works"}]})",
                names().json());
    cases.valid("setTrunkAliases", "{}", names().json());
    cases.valid("clearCalls", "{}");

    cases.invalid("too many followers", "trunkFollow", R"({"vrx":3,"on":true,"maxFollowers":17})");
    cases.invalid("following without a receiver", "trunkFollow", R"({"on":true})");
    cases.invalid("a solo that is no talkgroup", "setTrunkRules", R"({"solo":"100"})");
    cases.invalid("rules that are no text", "setTrunkRules", R"({"allow":[100]})");
    cases.invalid("an alias without a name", "setTrunkAliases",
                  R"({"items":[{"system":"","talkgroup":100,"alias":""}]})");

    rows(cases, "calls", live_call(), ended_call());
    ui::CallRow station = ended_call();
    station.serial = 1;
    station.count = 1;
    rows(cases, "talkgroups", talkgroup(), station);

    rpc::TrunkCallInfo heard;
    heard.id = 41;
    heard.talkgroup = 100;
    heard.source = 7001;
    heard.frequency_hz = 99'750'000;
    heard.start_ns = kNoonNs;
    heard.end_ns = kNoonNs + 1'260'000'000;
    heard.active = heard.followed = true;
    heard.vrx = 5;
    rpc::TrunkCallInfo denied = heard;
    denied.id = 40;
    denied.talkgroup = 300;
    denied.source.reset();
    denied.frequency_hz = 100'050'000;
    denied.active = denied.followed = false;
    denied.vrx = 0;
    denied.skip = "denied";
    denied.end_reason = "the grant ran out";
    const TrunkState trunk{.on = true,
                           .vrx = 3,
                           .max_followers = 4,
                           .tsbks = 5'120,
                           .grants = 38,
                           .system = "NAC 293",
                           .calls = {heard, denied}};
    cases.event("trunk following", trunk_event(trunk, names(), &rules));
    cases.event("trunk with the rules as they were", trunk_event(trunk, names(), nullptr));
    const TrunkState off{.max_followers = 4,
                         .note = "The control channel is outside the band the radio is receiving."};
    cases.event("trunk stopped by itself", trunk_event(off, names(), &rules));

    const TrunkState refused{
        .max_followers = 4,
        .fault = "Following needs a receiver in p25p1 on the control channel."};
    cases.event("trunk refused by the engine", trunk_event(refused, names(), &rules));

    cases.event("dv", dv_event(true, false, {}, 2));
    cases.event("dv following", dv_event(false, true, follow, 4));
}

}  // namespace revenant::gateway::fixtures
