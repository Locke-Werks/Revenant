// The call and talkgroup lists, the trunk follower and the switches, as JSON.

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "models/call_log.h"
#include "tools/gateway/parts/voice/aliases.h"
#include "tools/gateway/parts/voice/rules.h"

namespace revenant::gateway {

[[nodiscard]] std::string call_row_json(const ui::CallRow& row, const AliasTable& aliases);

// One of the two lists as the client was last told it.
class CallRows {
public:
    struct Telling {
        std::string whole;
        // The changed rows alone, unless the client has to start over.
        std::optional<std::string> change;
    };

    // `name` is `calls` or `talkgroups`. Nothing when no row has changed.
    [[nodiscard]] std::optional<Telling> tell(std::string_view name,
                                              const std::deque<ui::CallRow>& rows,
                                              const AliasTable& aliases);
    // The next telling is whole.
    void start_over();

private:
    std::map<std::uint64_t, std::string> told_;
    bool fresh_ = true;
};

struct Follow {
    std::uint32_t vrx = 0;
    std::uint32_t max_followers = 0;
    friend bool operator==(const Follow&, const Follow&) = default;
};
// {vrx, maxFollowers} or null.
[[nodiscard]] std::string follow_json(const std::optional<Follow>& follow);
[[nodiscard]] std::string dv_event(bool auto_dv, bool auto_voice,
                                   const std::optional<Follow>& follow,
                                   std::uint32_t max_followers);

[[nodiscard]] std::string auto_dv_reply(bool on, const std::optional<Follow>& follow);
[[nodiscard]] std::string trunk_follow_reply(std::uint32_t vrx, bool on,
                                             std::uint32_t max_followers, bool auto_dv);

struct TrunkState {
    bool on = false;
    std::uint32_t vrx = 0;
    std::uint32_t max_followers = 0;
    std::uint64_t tsbks = 0;
    std::uint64_t grants = 0;
    std::string note;
    std::string fault;
    // The control channel's, for the aliases; the engine does not say.
    std::string system;
    // `vrx` in each is the gateway's number.
    std::vector<rpc::TrunkCallInfo> calls;
};
// Without rules, `rules` is left out.
[[nodiscard]] std::string trunk_event(const TrunkState& trunk, const AliasTable& aliases,
                                      const TrunkRules* rules);

}  // namespace revenant::gateway
