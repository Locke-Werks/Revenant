// What the desktop client has saved that the phone follows.
//
// The owner's decision of 2026-11-03: the phone has no radio settings of its
// own. Opening a radio uses the front end the desktop last opened, the
// engine-wide switches are the desktop's, and the detection confidence bar
// starts where the desktop's is. Everything here is read from the desktop's
// QSettings (org "Locke Werks", app "Revenant"), which on Windows is
// HKCU\Software\Locke Werks\Revenant\<group>, with the key names of
// ui/models/settings.h:
//
//   engine/lastSource         the URI the desktop last opened, front end
//                             parameters included, with what that radio was
//                             left at laid over it by the desktop's own
//                             restore_radio_uri: source/lastRadio names the
//                             radio and source/radios/<radio>/{sampleRate,
//                             centreHz,gain,directSampling} are the values
//   radio/impulseExcision     engine-wide, on or off
//   radio/combCancel          engine-wide, on or off
//   radio/spurCancel          engine-wide, on or off
//   detections/thresholdDb    engine-wide detection threshold
//   detections/confidenceBar  the desktop's own filter on the detections list
//   speech/transcribe         engine-wide speech to text switch
//   trunk/{aliases,allow,deny,priority,maxFollowers}
//                             the trunking panel's alias table, rule texts
//                             and follower count, for the DV tab (dv_feed.h)
//
// A value the desktop has never written is absent here, and absent means
// nothing is sent: the desktop's rule for its engine-wide switches too, since
// a window that was never told anything leaves another client's setting alone.
//
// Only a desktop on this machine is followed, for the reason display_sync.h
// gives.

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "tools/gateway/base/display_sync.h"

namespace revenant::gateway::base {

struct DesktopSettings {
    std::optional<std::string> last_source;
    std::optional<bool> impulse_excision;
    std::optional<bool> comb_cancel;
    std::optional<bool> spur_cancel;
    std::optional<bool> transcribe;
    std::optional<double> detection_threshold_db;
    // Already through the desktop's restore rules (models/detector_settings.h).
    std::optional<double> confidence_bar;
    // The trunking panel's text fields and follower count, ui/models/
    // trunk_link.cpp, in the form trunk_aliases.h parses.
    std::optional<std::string> trunk_aliases;
    std::optional<std::string> trunk_allow;
    std::optional<std::string> trunk_deny;
    std::optional<std::string> trunk_priority;
    std::optional<std::int64_t> trunk_max_followers;

    friend bool operator==(const DesktopSettings&, const DesktopSettings&) = default;
};

// One value by its group and name ("radio", "combCancel"); nullopt when absent.
using DesktopValueReader =
    std::function<std::optional<std::string>(std::string_view group, std::string_view name)>;

[[nodiscard]] DesktopSettings read_desktop_settings(const DesktopValueReader& read);

// HKCU\Software\Locke Werks\Revenant\<group>. Answers nothing off Windows.
[[nodiscard]] DesktopValueReader registry_desktop_reader();

}  // namespace revenant::gateway::base
