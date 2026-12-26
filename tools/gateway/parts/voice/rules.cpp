#include "tools/gateway/parts/voice/rules.h"

#include <algorithm>
#include <map>

#include "models/trunk_aliases.h"
#include "models/trunk_rules.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"

namespace revenant::gateway {

namespace {

// How many unreadable entries a reply names, and how much of each.
constexpr std::size_t kMostSkipped = 50;
constexpr std::size_t kMostSkippedBytes = 64;

// The desktop's text, which may be longer than a client's: whole entries only.
[[nodiscard]] std::string bounded(const std::optional<std::string>& text)
{
    if (!text) {
        return {};
    }
    std::string_view kept = *text;
    if (kept.size() > kMostRuleBytes) {
        const auto end = kept.find_last_of(",\n", kMostRuleBytes);
        kept = kept.substr(0, end == std::string_view::npos ? 0 : end);
    }
    if (rule_count(kept) > kMostRules) {
        const std::string_view last = ui::trunk_text_detail::entries(kept)[kMostRules - 1];
        kept = kept.substr(0, static_cast<std::size_t>(last.data() + last.size() - kept.data()));
    }
    return std::string(kept);
}

void once_each(std::vector<std::uint32_t>& groups)
{
    std::ranges::sort(groups);
    const auto again = std::ranges::unique(groups);
    groups.erase(again.begin(), again.end());
}

}  // namespace

std::size_t rule_count(std::string_view text)
{
    return ui::trunk_text_detail::entries(text).size();
}

rpc::TrunkRuleSet engine_rules(const TrunkRules& rules)
{
    rpc::TrunkRuleSet out = ui::parse_trunk_rules(rules.allow, rules.deny, rules.priority).rules;
    if (rules.solo) {
        out.allow = {*rules.solo};
        std::erase(out.deny, *rules.solo);
    }
    // The engine keeps sets and hands them back, so one written twice would
    // never compare equal to what it has.
    once_each(out.allow);
    once_each(out.deny);
    std::map<std::uint32_t, std::int32_t> last;
    for (const rpc::TrunkPriorityRule& rule : out.priorities) {
        last[rule.talkgroup] = rule.priority;
    }
    out.priorities.clear();
    for (const auto& [talkgroup, priority] : last) {
        out.priorities.push_back({talkgroup, priority});
    }
    return out;
}

JsonObject rules_fields(const TrunkRules& rules)
{
    JsonObject out;
    out.add_string("allow", rules.allow)
        .add_string("deny", rules.deny)
        .add_string("priority", rules.priority);
    if (rules.solo) {
        out.add_u64("solo", *rules.solo);
    } else {
        out.add_null("solo");
    }
    return out;
}

std::string rules_reply(const TrunkRules& rules)
{
    std::vector<std::string> skipped;
    const auto look = [&](std::string_view text, auto&& parse) {
        for (const std::string_view entry : ui::trunk_text_detail::entries(text)) {
            if (skipped.size() < kMostSkipped && parse(entry).skipped != 0) {
                skipped.emplace_back(entry.substr(0, kMostSkippedBytes));
            }
        }
    };
    look(rules.allow, ui::parse_trunk_groups);
    look(rules.deny, ui::parse_trunk_groups);
    look(rules.priority, ui::parse_trunk_priorities);
    return rules_fields(rules).add_raw("skipped", strings(skipped)).str();
}

std::string kept_rules(const TrunkRules& rules)
{
    return JsonObject()
        .add_string("allow", rules.allow)
        .add_string("deny", rules.deny)
        .add_string("priority", rules.priority)
        .str();
}

TrunkRules rules_in_force(const Bench& bench)
{
    TrunkRules out;
    if (const auto own = bench.kept(kRulesKept)) {
        if (const auto object = as_args(*own)) {
            out.allow = object->get_string("allow").value_or("");
            out.deny = object->get_string("deny").value_or("");
            out.priority = object->get_string("priority").value_or("");
            return out;
        }
    }
    const auto saved = webgate::read_desktop_settings(bench.desktop().settings);
    out.allow = bounded(saved.trunk_allow);
    out.deny = bounded(saved.trunk_deny);
    out.priority = bounded(saved.trunk_priority);
    return out;
}

}  // namespace revenant::gateway
