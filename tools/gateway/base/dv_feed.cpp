#include "tools/gateway/base/dv_feed.h"

#include <algorithm>

#include "models/trunk_rules.h"

namespace revenant::gateway::base {

AutoDvPass plan_auto_dv(std::span<const rpc::Detection> detections,
                        std::span<const PlacedReceiver> receivers,
                        const std::set<std::uint64_t>& spawned, std::span<const double> dismissed_hz,
                        std::optional<std::uint64_t> listening, std::size_t max_receivers)
{
    AutoDvPass pass;
    std::vector<ui::DvSpawned> mine;
    for (const PlacedReceiver& r : receivers) {
        if (spawned.contains(r.vrx) && r.vrx != listening) {
            mine.push_back(ui::DvSpawned{r.vrx, r.hz});
        }
    }
    pass.retire = ui::plan_dv_retirements(detections, mine);

    std::vector<double> covered(dismissed_hz.begin(), dismissed_hz.end());
    std::size_t kept = 0;
    for (const PlacedReceiver& r : receivers) {
        if (std::ranges::find(pass.retire, r.vrx) != pass.retire.end()) {
            continue;
        }
        covered.push_back(r.hz);
        ++kept;
    }
    const std::size_t room = max_receivers - std::min(kept, max_receivers);
    pass.open = ui::plan_dv_spawns(detections, covered, room).open;
    return pass;
}

std::vector<ui::VoiceSpawn> plan_auto_voice(std::span<const rpc::Detection> detections,
                                            std::span<const PlacedReceiver> receivers,
                                            std::span<const double> dismissed_hz,
                                            std::size_t max_receivers)
{
    std::vector<double> covered(dismissed_hz.begin(), dismissed_hz.end());
    for (const PlacedReceiver& r : receivers) {
        covered.push_back(r.hz);
    }
    const std::size_t room = max_receivers - std::min(receivers.size(), max_receivers);
    return ui::plan_voice_spawns(detections, covered, room).open;
}

bool same_trunk_rules(const rpc::TrunkRuleSet& a, const rpc::TrunkRuleSet& b)
{
    return ui::same_trunk_rules(a, b);
}

std::uint32_t clamp_followers(std::int64_t count)
{
    return static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(count, kMinFollowers, kMaxFollowers));
}

}  // namespace revenant::gateway::base
