// Auto DV and auto voice for a phone, built on the desktop's own rules so the
// two clients cannot disagree.
//
//   ui/models/dv_spawn.h     which detections get a receiver, and which of
//                            Auto DV's own receivers go back off a control
//                            channel. Used as is.
//   ui/models/voice_spawn.h  which detections get one for auto voice. Used as is.
// What is here is the gateway's half of EngineLink::spawn_dv_receivers: which
// receivers cover what, and how much room is left.
//
// AUTO DV RUNS IN THE GATEWAY, per phone session, so a phone that is locked or
// has lost its socket keeps opening receivers the way an unattended desktop
// does. The desktop keeps no Auto DV switch in its settings (EngineLink holds
// it for the life of the window), so there is nothing of the desktop's to
// follow: the switch is the phone session's. Auto voice, the desktop's switch
// beside it, runs here the same way and for the same reason.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <vector>

#include "core/rpc/types.h"
#include "models/dv_spawn.h"
#include "models/voice_spawn.h"

namespace revenant::gateway::base {

// The desktop's rack limit, ui/models/receiver_rack.h, so Auto DV on the phone
// stops where the desktop's would.
inline constexpr std::size_t kAutoDvMaxReceivers = 64;

// The desktop's follower count when it has never saved one, and its bounds
// (ui/models/trunk_link.cpp).
inline constexpr std::uint32_t kDefaultMaxFollowers = 2;
inline constexpr std::uint32_t kMinFollowers = 1;
inline constexpr std::uint32_t kMaxFollowers = 16;

// One engine receiver, at its absolute frequency.
struct PlacedReceiver {
    std::uint64_t vrx = 0;
    double hz = 0.0;
};

struct AutoDvPass {
    std::vector<ui::DvSpawn> open;
    // Receivers Auto DV opened that now sit on a control channel.
    std::vector<std::uint64_t> retire;
};

// EngineLink::spawn_dv_receivers without the rack: hand back what an earlier
// pass opened on a control channel (not the one the phone is listening to, for
// the reason the desktop spares its pane), then plan receivers for every
// spawnable detection no receiver and no dismissal covers.
[[nodiscard]] AutoDvPass plan_auto_dv(std::span<const rpc::Detection> detections,
                                      std::span<const PlacedReceiver> receivers,
                                      const std::set<std::uint64_t>& spawned,
                                      std::span<const double> dismissed_hz,
                                      std::optional<std::uint64_t> listening,
                                      std::size_t max_receivers = kAutoDvMaxReceivers);

// EngineLink::spawn_voice_receivers without the rack: the receivers auto voice
// wants for the detections nothing covers.
[[nodiscard]] std::vector<ui::VoiceSpawn> plan_auto_voice(
    std::span<const rpc::Detection> detections, std::span<const PlacedReceiver> receivers,
    std::span<const double> dismissed_hz, std::size_t max_receivers = kAutoDvMaxReceivers);

// Order-blind; ui/models/trunk_rules.h, shared with the desktop.
[[nodiscard]] bool same_trunk_rules(const rpc::TrunkRuleSet& a, const rpc::TrunkRuleSet& b);

[[nodiscard]] std::uint32_t clamp_followers(std::int64_t count);

}  // namespace revenant::gateway::base
