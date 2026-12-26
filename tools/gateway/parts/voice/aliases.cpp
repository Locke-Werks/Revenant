#include "tools/gateway/parts/voice/aliases.h"

#include <format>
#include <vector>

#include "models/trunk_aliases.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"

namespace revenant::gateway {

namespace {

constexpr Argument kItem[] = {{"system", Kind::Label, kOptional, 0, kMostSystemBytes},
                              {"talkgroup", Kind::Whole, true, 0, kId},
                              {"alias", Kind::Text, true, 0, kMostAliasBytes}};

// At most this many bytes, ending with a whole character.
[[nodiscard]] std::string cut(std::string text, std::size_t most)
{
    if (text.size() > most) {
        while (most > 0 && (static_cast<unsigned char>(text[most]) & 0xC0U) == 0x80U) {
            --most;
        }
        text.resize(most);
    }
    return text;
}

}  // namespace

void AliasTable::set(std::string system, std::uint32_t talkgroup, std::string alias)
{
    names_[{talkgroup, std::move(system)}] = std::move(alias);
}

const std::string* AliasTable::find(std::string_view system, std::uint32_t talkgroup) const
{
    if (const auto it = names_.find({talkgroup, std::string(system)}); it != names_.end()) {
        return &it->second;
    }
    // The one for any system sorts first among a talkgroup's.
    const auto first = names_.lower_bound({talkgroup, std::string()});
    if (first == names_.end() || first->first.first != talkgroup) {
        return nullptr;
    }
    if (first->first.second.empty()) {
        return &first->second;
    }
    const auto second = std::next(first);
    const bool only = second == names_.end() || second->first.first != talkgroup;
    return system.empty() && only ? &first->second : nullptr;
}

std::string AliasTable::json() const
{
    std::vector<std::string> items;
    items.reserve(names_.size());
    for (const auto& [key, alias] : names_) {
        items.push_back(JsonObject()
                            .add_string("system", key.second)
                            .add_u64("talkgroup", key.first)
                            .add_string("alias", alias)
                            .str());
    }
    return JsonObject().add_raw("items", json_list(items)).str();
}

Answer<AliasTable> read_aliases(const Command& command)
{
    const auto items = objects_arg(command, "items");
    if (!items) {
        return std::unexpected(bad("items must be a list of objects."));
    }
    if (items->size() > kMostAliases) {
        return std::unexpected(bad(std::format("items must be a list of at most {}.", kMostAliases)));
    }
    AliasTable table;
    for (const Command& item : *items) {
        if (auto wrong = check_all(item, kItem)) {
            return std::unexpected(std::move(*wrong));
        }
        table.set(given(item, "system") ? *item.get_string("system") : std::string(),
                  static_cast<std::uint32_t>(*item.get_i64("talkgroup")), *item.get_string("alias"));
    }
    return table;
}

AliasTable aliases_in_force(const Bench& bench)
{
    if (const auto own = bench.kept(kAliasesKept)) {
        if (const auto object = as_args(*own)) {
            if (auto table = read_aliases(*object)) {
                return std::move(*table);
            }
        }
    }
    AliasTable table;
    const auto saved = webgate::read_desktop_settings(bench.desktop().settings);
    std::size_t taken = 0;
    for (auto& [talkgroup, alias] :
         ui::parse_trunk_aliases(saved.trunk_aliases.value_or("")).value) {
        if (++taken > kMostAliases) {
            break;
        }
        table.set({}, talkgroup, cut(alias, kMostAliasBytes));
    }
    return table;
}

std::optional<std::string> alias_of(const Bench& bench, std::string_view system,
                                    std::uint32_t talkgroup)
{
    const AliasTable table = aliases_in_force(bench);
    const std::string* alias = table.find(system, talkgroup);
    return alias == nullptr ? std::nullopt : std::optional(*alias);
}

}  // namespace revenant::gateway
