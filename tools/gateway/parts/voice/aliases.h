// The names of talkgroups: the desktop's until the client sets its own.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tools/gateway/part.h"

namespace revenant::gateway {

inline constexpr std::size_t kMostAliases = 2'000;
inline constexpr std::size_t kMostAliasBytes = 128;
inline constexpr std::size_t kMostSystemBytes = 64;
// Where the client's own are kept.
inline constexpr std::string_view kAliasesKept = "voice:aliases";

class AliasTable {
public:
    // `system` is what a call says, such as "NAC 293", or empty for any.
    void set(std::string system, std::uint32_t talkgroup, std::string alias);

    // The one for this system, or else the one for any. With no system given, the
    // talkgroup's only name also counts.
    [[nodiscard]] const std::string* find(std::string_view system, std::uint32_t talkgroup) const;

    // {"items":[{system, talkgroup, alias}]}, by talkgroup.
    [[nodiscard]] std::string json() const;

    friend bool operator==(const AliasTable&, const AliasTable&) = default;

private:
    std::map<std::pair<std::uint32_t, std::string>, std::string> names_;
};

// The table in `items`, or what is wrong with it.
[[nodiscard]] Answer<AliasTable> read_aliases(const Command& command);
// The client's own, or else the desktop's.
[[nodiscard]] AliasTable aliases_in_force(const Bench& bench);

// One name from the table in force, which is read anew each time.
[[nodiscard]] std::optional<std::string> alias_of(const Bench& bench, std::string_view system,
                                                  std::uint32_t talkgroup);

}  // namespace revenant::gateway
