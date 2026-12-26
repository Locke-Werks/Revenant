// Which calls trunk following takes: the desktop's three texts, read the way the
// desktop reads them, and one talkgroup heard alone.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

inline constexpr std::size_t kMostRuleBytes = 16'384;
inline constexpr std::size_t kMostRules = 1'000;
// Where the client's own texts are kept.
inline constexpr std::string_view kRulesKept = "voice:rules";

struct TrunkRules {
    std::string allow;
    std::string deny;
    std::string priority;
    // Lasts as long as the following does, as on the desktop, and is never kept.
    std::optional<std::uint32_t> solo;

    friend bool operator==(const TrunkRules&, const TrunkRules&) = default;
};

[[nodiscard]] std::size_t rule_count(std::string_view text);

// For the engine: each talkgroup once, and the solo in place of the allowed ones.
[[nodiscard]] rpc::TrunkRuleSet engine_rules(const TrunkRules& rules);
// {allow, deny, priority, solo}.
[[nodiscard]] JsonObject rules_fields(const TrunkRules& rules);
// The same with `skipped`, the entries nobody could read.
[[nodiscard]] std::string rules_reply(const TrunkRules& rules);

// What is kept, and the texts in force: the client's own, or else the desktop's.
[[nodiscard]] std::string kept_rules(const TrunkRules& rules);
[[nodiscard]] TrunkRules rules_in_force(const Bench& bench);

}  // namespace revenant::gateway
