// The keys this client remembers between launches, in one place.
//
// WHY A HEADER OF CONSTANTS AND NOT A STRING AT EACH SITE
//
// A QSettings key is a string and a misspelled one does not fail: it
// writes a setting nothing reads and reads a default nothing wrote, and
// the symptom is a control that quietly stops remembering. The three
// objects that persist anything are in three files, so the names live
// here where a typo is a compile error.
//
// WHERE THIS ENDS UP. QSettings with no arguments uses the organisation
// and application names main() sets before anything here is constructed,
// which on Windows is HKCU\Software\Locke Werks\Revenant. Nothing in this
// client writes a file beside the binary; an installed copy and a copy run
// out of a build tree share one set of settings, which is what an operator
// expects when they replace the binary.
//
// WHAT IS DELIBERATELY NOT REMEMBERED. The receiver, its mode and its
// passband. A window that came up already tuned to last night's frequency
// would be making a claim about a band it has not looked at, and on a
// source that cannot retune it would be tuned somewhere the span does not
// even reach. The frequency box is seeded from where the radio actually
// is, which is the honest version of the same convenience.
//
// A BOOKMARK IS NOT THAT, and kBookmarks below is not a hole in the
// paragraph above. Both objections are to the window acting on its own: it
// is the automatic restore that claims a band nobody looked at. A bookmark
// is recalled when an operator picks it, which is them making the claim,
// and models/bookmarks.h refuses one the open source cannot reach rather
// than tuning past the end of the span.
//
// kBookmarks is read at startup twice now, and neither read tunes anything:
// EngineLink loads it into a list the window no longer shows, and the
// frequency manager (models/frequency_manager.h) carries it across into
// memories.json the first time that file does not exist. The memories live in
// that file and not here; see models/memories.h for why.
//
// WHAT THIS PARAGRAPH USED TO SAY: "Nothing reads kBookmarks at startup
// except to fill a list." True until the frequency manager, which also reads
// it once to migrate it.
//
// The RDS switch is not remembered either: it starts on every launch
// (ui/main.cpp), since the engine serves one user at a time and RDS is what
// broadcast FM is for.

#pragma once

#include <QLatin1StringView>

namespace revenant::ui::settings {

// The audio output the operator chose, by device id rather than by index.
// QMediaDevices reorders the list when a device appears or goes, so an
// index remembered from last night names whichever device took the slot.
// Empty means the system default, which is index 0 and is not a device but
// a promise to follow whatever Windows is currently defaulting to.
inline constexpr QLatin1StringView kAudioDeviceId{"audio/deviceId"};

inline constexpr QLatin1StringView kAudioVolume{"audio/volume"};
inline constexpr QLatin1StringView kAudioMuted{"audio/muted"};

// The digital voice boost in whole decibels. See audio/voice_gain.h.
inline constexpr QLatin1StringView kAudioVoiceGainDb{"audio/voiceGainDb"};

// The spatial audio switch, off until it is first turned on. See
// audio/spatial.h.
inline constexpr QLatin1StringView kAudioSpatial{"audio/spatial"};

// The listen switch. It is a switch and not a state: it survives a
// retune, a mode change and a reconnect within a session, and this is the
// same fact across a restart.
inline constexpr QLatin1StringView kAudioListen{"audio/listen"};

// The detection confidence bar, which is this window's own filter and
// changes nothing about the engine.
inline constexpr QLatin1StringView kConfidenceBar{"detections/confidenceBar"};

// The margin bar, the confidence bar's partner and also this window's own; and
// the detection threshold this window last set on the engine, which a new
// connection sends again. See models/detector_settings.h.
inline constexpr QLatin1StringView kMarginBar{"detections/marginBar"};
inline constexpr QLatin1StringView kDetectionThresholdDb{"detections/thresholdDb"};

// Where the window was. Saved as a rectangle plus the visibility, so a
// window that was maximised comes back maximised rather than at whatever
// size it happened to be restored to last.
inline constexpr QLatin1StringView kWindowGeometry{"window/geometry"};
inline constexpr QLatin1StringView kWindowVisibility{"window/visibility"};

// The receiver window, on the same terms. The receivers pop out into it so
// they can live on another screen, and a window that came back somewhere
// other than where the operator put it would undo the one thing it is for.
inline constexpr QLatin1StringView kVrxWindowGeometry{"vrxWindow/geometry"};
inline constexpr QLatin1StringView kVrxWindowVisibility{"vrxWindow/visibility"};

// Where the receivers are: popped out into that window or docked under the
// span, whether they are shown at all, and how tall the operator dragged the
// dock. models/receiver_placement.h has why they start docked, and
// models/receiver_placement_store.h when each is written.
//
// WHAT STOOD HERE BEFORE: kVrxWindowOpen, "vrxWindow/open", whether the
// receiver window was open, from when the receivers were only ever a window of
// their own. It is not read any more, so a value an older client left in the
// registry says nothing to this one, and every operator starts docked.
inline constexpr QLatin1StringView kReceiversPoppedOut{"receivers/poppedOut"};
inline constexpr QLatin1StringView kReceiversShown{"receivers/shown"};
inline constexpr QLatin1StringView kReceiversDockHeight{"receivers/dockHeight"};
inline constexpr QLatin1StringView kReceiversDockWidth{"receivers/dockWidth"};
inline constexpr QLatin1StringView kReceiversPills{"receivers/pills"};

// The tiled layouts, in models/pane_layout.h's settings form: every pane in
// the main window, and the receiver panes in the receiver window while they
// are popped out. Each has a second key, the same name with "Panes" after it,
// holding the panes' own scales and which are collapsed.
inline constexpr QLatin1StringView kLayoutMain{"layout/main"};

// The interface scale on top of Windows' display scaling, as a factor;
// models/ui_scale_settings.h. Read before the application exists.
inline constexpr QLatin1StringView kUiScale{"display/uiScale"};
inline constexpr QLatin1StringView kLayoutReceivers{"layout/receivers"};

// The pins on either end of the span displays' colour map, and the levels
// they were pinned at. Remembered because the job a pin does, comparing
// captures, spans sessions; see models/scale_settings.h.
inline constexpr QLatin1StringView kScaleFloorPinned{"display/floorPinned"};
inline constexpr QLatin1StringView kScaleFloorDb{"display/floorDb"};
inline constexpr QLatin1StringView kScaleCeilingPinned{"display/ceilingPinned"};
inline constexpr QLatin1StringView kScaleCeilingDb{"display/ceilingDb"};

// The two fit sliders, each 0 to 1 with 0 the padded look the displays had
// before them: the waterfall's contrast and the spectrum's range fit. Global
// rather than per radio, since they are about how the operator likes to read
// the picture and not about any one front end. See render/spectrum_scale.h,
// blend_ends.
inline constexpr QLatin1StringView kWaterfallContrast{"display/waterfallContrast"};
// Where the waterfall contrast's S turns, past 100%: a fraction of the map.
inline constexpr QLatin1StringView kWaterfallPivot{"display/waterfallPivot"};
// Whether the pivot follows the waterfall's own noise and signal split. The
// automatic value is never written over kWaterfallPivot, so turning this off
// goes back to the operator's hand-set pivot.
inline constexpr QLatin1StringView kWaterfallAutoPivot{"display/waterfallAutoPivot"};
// The colour map theme, by its id in render/colour_map.h kThemes.
inline constexpr QLatin1StringView kWaterfallTheme{"display/waterfallTheme"};
// The OLED black interface; models/scale_settings.h oledBlack.
inline constexpr QLatin1StringView kOledBlack{"display/oledBlack"};
inline constexpr QLatin1StringView kSpectrumRangeFit{"display/spectrumRangeFit"};

// The spectrum trace's smoothing: the release time in seconds, zero for off,
// and whether the floor is also blurred across neighbouring columns. See
// render/spectrum_scale.h, smooth_trace.
inline constexpr QLatin1StringView kSpectrumSmoothing{"display/spectrumSmoothing"};
inline constexpr QLatin1StringView kSpectrumFloorSmoothing{"display/spectrumFloorSmoothing"};

// How much a transcript caption on the waterfall grows when the pointer stops
// on it, as a multiple of its resting size. See ScaleSettings.
inline constexpr QLatin1StringView kCaptionZoom{"display/captionZoom"};

// The bookmark list, as one JSON array in one value rather than a QSettings
// array of groups.
//
// ONE VALUE BECAUSE EVERY setValue REACHES THE REGISTRY. QSettings on
// Windows is RegSetValueEx per call rather than a batch flushed at sync, as
// audio/audio_player.cpp records, so a group per bookmark would turn one
// save into five writes times however many entries are held. The whole list
// is rewritten as a single string each time it changes.
//
// JSON AND NOT A DELIMITED STRING, because a bookmark carries a name an
// operator typed. Any separator worth reading is one somebody will
// eventually put in a station name, and the failure mode of a delimited
// format is not an error but a list that silently reads back one field
// short. QJsonDocument owns the escaping.
inline constexpr QLatin1StringView kBookmarks{"bookmarks/list"};

// Whether the notches and the filter are kept per mode and band and put back
// on a tune; models/frequency_manager.h. Off by default.
inline constexpr QLatin1StringView kRememberPerBand{"memories/rememberNotchPerBand"};

// The receiver detail view's audio spectrum strip, shown by default.
inline constexpr QLatin1StringView kShowAudioStrip{"display/showAudioStrip"};

// Seconds between the waterfalls' time markers, zero for none.
inline constexpr QLatin1StringView kTimeMarkerSeconds{"display/timeMarkerSeconds"};

// The last engine this client reached, used only when argv names none.
// An address on the command line always wins: a shortcut or a script that
// states one is stating it for a reason, and a remembered value that
// overrode it would be unexplainable from outside the window.
inline constexpr QLatin1StringView kEngineAddress{"engine/address"};
inline constexpr QLatin1StringView kEnginePort{"engine/port"};

// The radio used last: the URI of the last source this window opened
// successfully that was not a recording. Reopened on the first connection to an
// engine this window started, when that engine has no source; see
// consider_last_source in ui/models/engine_start_link.cpp.
//
// THIS IS THE ONE PLACE THE WINDOW ACTS ON ITS OWN AT LAUNCH, AND THE
// PARAGRAPH AT THE TOP OF THIS FILE IS STILL RIGHT ABOUT WHY THAT IS RARE. A
// radio's URI carries its centre, so reopening one does tune the front end to
// last night's frequency, which is the claim that paragraph refuses to make
// for a receiver. The owner decided on 2026-09-27 that the radio comes back:
// without it an installed copy opens on an engine with nothing to show, which
// is a worse first minute than a span that is where it was left. What still
// holds is the receiver, its mode and its passband, which are not restored,
// and an engine somebody else started, whose source is never touched.
inline constexpr QLatin1StringView kLastSource{"engine/lastSource"};

// The speech to text switch, as the operator last set it. Remembered and sent
// again on every connection, the owner's decision of 2026-10-03, which is the
// detection threshold's arrangement (kDetectionThresholdDb above) rather than
// the RDS switch's: the switch is engine-wide like the threshold, and a
// restarted engine comes up with it off. Written only when the operator moves
// it, and never read or written by a smoke run, so a window that has never
// been told anything sends nothing and leaves another session's switch alone.
// See models/transcribe_link.cpp.
inline constexpr QLatin1StringView kTranscription{"speech/transcribe"};

// The engine's span-wide impulse excision, on or off. Engine-wide like the
// speech switch, and on by default in the engine, so a window that has never
// been told anything sends nothing and the engine's default stands. Written
// only when the operator moves the checkbox; re-sent on every connection once
// it has been. See EngineLink::setImpulseExcision.
inline constexpr QLatin1StringView kImpulseExcision{"radio/impulseExcision"};

// The engine's span-wide comb cancellation, on or off, by the same rules as
// kImpulseExcision. See EngineLink::setCombCancel.
inline constexpr QLatin1StringView kCombCancel{"radio/combCancel"};

// Spur cancelling, on or off, by the same rules. See EngineLink::setSpurCancel.
inline constexpr QLatin1StringView kSpurCancel{"radio/spurCancel"};

// The last ten recordings opened from the picker, newest first, as one JSON
// array for the reason kBookmarks is one. Each entry is the path and the
// centre, rate and format boxes as they were typed, so a recording that
// states no centre reopens with the one it needed; see
// ui/models/recent_recordings.h.
inline constexpr QLatin1StringView kRecentRecordings{"recordings/recent"};

// Whether a recording starts over at its end. Kept across launches because a
// test scene is usually played on repeat for as long as it is open.
inline constexpr QLatin1StringView kRecordingLoop{"recordings/loop"};

// Which administrations' band plan the bar and the menu show, as the Region
// mask in models/band_plan.h. An unset key reads as both, so a fresh install
// lists every row rather than guessing which side of the border it is on.
inline constexpr QLatin1StringView kBandPlanRegion{"bands/region"};
inline constexpr unsigned kBandPlanRegionDefault = 3U;  // kRegionUSCA

// Whether the band bar is drawn over the span.
inline constexpr QLatin1StringView kShowBandBar{"bands/showBar"};
inline constexpr bool kShowBandBarDefault = true;

// The band-plan strip under the ruler: shown or not, and which categories, as
// models/live_labels.h's LabelCategory bits. Bit 0 named live detections until
// 2026-12-23; a stored value may still carry it and it is dropped on reading.
inline constexpr QLatin1StringView kShowSpanLabels{"bands/showLabels"};
inline constexpr bool kShowSpanLabelsDefault = true;
inline constexpr QLatin1StringView kSpanLabelCategories{"bands/labelCategories"};
inline constexpr unsigned kSpanLabelCategoriesDefault = 0x1FEU;  // kLabelAll

// The rolling capture of an engine this window starts, as the engine's own
// flag values: whether --capture is passed, the folder it names, and the text
// of --capture-retain and --capture-max-age. Read when the window starts its
// engine and when the settings window restarts it. An engine somebody else
// started is never given them. Defaults and checks are models/capture_choice.h;
// an unset folder is AppLocalDataLocation/capture, local and not roaming
// because a capture is tens of gigabytes. An empty retain or max age is no
// limit, as it is to the engine.
inline constexpr QLatin1StringView kCaptureEnabled{"capture/enabled"};
inline constexpr QLatin1StringView kCaptureFolder{"capture/folder"};
inline constexpr QLatin1StringView kCaptureRetain{"capture/retain"};
inline constexpr QLatin1StringView kCaptureMaxAge{"capture/maxAge"};
inline constexpr QLatin1StringView kHighRateAudio{"engine/highRateAudio"};

// The span's lower display, waterfall, persistence or 3D, and the
// persistence picture's decay time. models/span_display_settings.h.
inline constexpr QLatin1StringView kSpanDisplayView{"display/spanView"};
inline constexpr QLatin1StringView kPersistenceDecaySeconds{"display/persistenceDecaySeconds"};

// Whether the main window asks for an HDR swapchain at launch. On by default,
// and an SDR display falls back on its own. render/hdr_output.h.
inline constexpr QLatin1StringView kHdrOutput{"display/hdrOutput"};

// P25 trunk following, as the trunking panel's text fields hold them:
// "tg = label" lines, talkgroup lists, "tg=priority" pairs, and the follower
// receiver count. models/trunk_aliases.h parses them.
inline constexpr QLatin1StringView kTrunkAliases{"trunk/aliases"};
inline constexpr QLatin1StringView kTrunkAllow{"trunk/allow"};
inline constexpr QLatin1StringView kTrunkDeny{"trunk/deny"};
inline constexpr QLatin1StringView kTrunkPriority{"trunk/priority"};
inline constexpr QLatin1StringView kTrunkMaxFollowers{"trunk/maxFollowers"};
// The time-shift buffer's two bounds, sent to the engine on connecting once
// set: minutes of source kept, and the RAM it may take in GiB. The smaller
// wins. core/engine/timeshift.h.
inline constexpr QLatin1StringView kTimeShiftMinutes{"timeshift/minutes"};
inline constexpr QLatin1StringView kTimeShiftBudgetGiB{"timeshift/budgetGiB"};
inline constexpr double kTimeShiftMinutesDefault = 2.0;
inline constexpr double kTimeShiftBudgetGiBDefault = 2.0;

}  // namespace revenant::ui::settings
