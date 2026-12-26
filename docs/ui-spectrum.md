# The spectrum and waterfall

Written at M1, before any interface exists, because both requirements below
reach further down than a widget does. Auto-scaling decides what the spectrum
stage on the GPU has to compute per frame, and the fine-tuning display decides
which stream gets transformed. Discovering either at M2 means rebuilding a
stage rather than styling a control.

## Where things are

One main window, with the receivers docked under the span and able to pop
out into a second top-level window of their own, since 2026-09-23.

WHAT THIS PARAGRAPH USED TO SAY: "Two top-level windows in one process, since
2026-09-22." The receivers were only ever the second window then.

The main window is the span and one strip of chrome. Under a top bar, the
spectrum, a frequency ruler and the waterfall fill the window, in that order
and on one horizontal mapping: the ruler's ticks come from `ui/models/ruler.h`,
1-2-5 steps chosen so no two labels touch at any width, and they are placed by
the same edge-to-edge stretch the two displays use, so a tick sits over the
column it names at both ends of the span. The ruler also marks the receiver's
passband in the receiver's colour, takes the wheel into the same retune
backlog as the displays, and a click on it tunes there. Between it and the
waterfall is the band plan strip, below.

The top bar carries the front end's frequency dial, a few band shortcuts and
a grouped band menu, and buttons that open panels over the span for what
direct manipulation cannot express: the radio, the frequency manager, and the
status drawer behind a pill that names the engine's state in a word or two.
Each fault is on screen once, in the top bar: the pill names the first, with
its full sentence on hover, and any others are chips beside the pill, each
with its sentence on hover. `ui/models/status_summary.h` decides which
conditions are faults, which one the pill names and which are chips, and
which are notes that wait in the drawer. Beside the receivers button, since
2026-10-03, is the "speech" switch with its own chip; see "Speech to text"
below.

**At launch.** Since 2026-09-27 the window starts an engine of its own when
three things hold: the address it is pointed at is 127.0.0.1 or localhost,
`revenant-engine.exe` is in the window's own directory, which is where the
installer and the staged payload put it, and nothing answers on the port. It
starts it with `--no-source`, inside a Job object that ends it with the
window, a crash included, and while it comes up the top bar says the engine
is starting; an engine it started that exits is reported in the engine's own
words. On the first connection to that engine the window reopens the radio it
last opened, `engine/lastSource` in `ui/models/settings.h`, a recording never
counting. On a first run, or when the radio remembered is refused, the radio
panel opens for the person to pick one. An engine somebody else started is
never touched and its source is never changed. The rules are in
`core/launch/engine_start.h` and the command line in
`core/launch/engine_command.h`, with cases in `ui/tests/test_engine_start.cpp`,
and `core/launch/engine_launcher.cpp` is the part that talks to Windows. They
moved out of `ui/` so `revenant-webgate` starts an engine by the same rules;
`ui/models/engine_start.h` and `ui/models/engine_launcher.h` are thin headers
that keep the client's names. A development build of `ui/` has no engine beside
it and waits for one as it always did.

**One user at a time.** The engine serves one user (`docs/superpowers/specs/2026-11-03-single-user-engine-design.md`), and the
window claims its lease on every connection, with the holder text
"Revenant desktop on <computer>". A claim the engine refuses, or a lease
another client takes while the window is open, puts an opaque notice over the
whole window and the receiver window: "Revenant is in use by <holder> since
<time>" with "Take over" and "Quit", or "Taken over by <holder>" with "Take
back" and "Quit". The notice takes every click and key, application shortcuts
are off under it (`shortcut_live` in `ui/models/lease_gate.h`) and the command
palette and burst window are closed when it appears. After a takeover the window
does not log in again by itself; only the button does, once. The state machine
is `ui/models/lease_gate.h` with cases in `ui/tests/test_lease_gate.cpp`, and
`ui/qml/Main.qml` draws the notice. Liveness probes that time out under the
gateway's RPC deadlines (`rpc::CallDeadline`) are counted, and three in a row
count as the engine gone (`kProbeTimeoutsDown` in `ui/models/engine_link.cpp`);
one is a stalled engine and costs the window nothing.

**The radio panel** lists the radios and recordings to open, the calibration
section under them (`docs/calibration.md`), and since 2026-10-02 a vocoders
section under that: the plugin files the engine found in the `vocoders`
folder beside it, whether each loaded, what each offers and the modes it
serves ("serves dmr", "serves no mode"), and the loader's reason for one it
refused. `Session.vocoderPlugins` carries the report; an engine older than
that call is reported as not reporting plugins.

**The control row.** Under the top bar, always there and on one line: the
front end's gain and the detector's three settings. The gain slider is
labelled with the stage's own name, sits on the tuner's steps with a tick at
each, and reads the step the tuner took, including the one it opened at,
which the engine reports on the open source's gain stage (`inForceDb`,
`inForceAuto`) and keeps current across `setSourceGain`, "auto" while the
device's AGC has it, and "unset" only when the engine does not know. WHAT THIS
SENTENCE USED TO SAY: "reads the step the tuner took, "unset" until one is set
from here". On 2026-09-28 that put "unset" and a handle at 0 dB over a dongle
the radio panel had just opened at the backend's 20, because the gain applied
at open crossed nowhere; for a source with no stage it is
disabled and says why, "recording", "synthetic" or "no radio", with the
sentence on hover (`gain_absence` in `ui/models/gain_control.h`). Then the
detector: "detect" is the engine's detection threshold in dB of SNR in
2500 Hz, with the value in force beside it, in the warning colour when
another client has set something other than what this window asked for;
"held" is the confidence bar and "stronger" the margin bar, both this
window's own filters on what the engine sends back; and the count of tracks
the two bars let through. There is one of each control: the gain left the
radio panel and the detector's sliders left the detections panel, which is
gone.

The detector's settings hold across a tune, a new source and a restart. The
engine keeps the threshold when a retune, a calibration change or a source
close throws its detector away, and builds the next detector at it rather
than at 6 dB. This window remembers all three in `detections/confidenceBar`,
`detections/marginBar` and `detections/thresholdDb`, and sends the threshold
again on every connection, since a restarted engine starts at 6 dB.
`ui/models/detector_settings.h` has the rules, with cases in
`ui/tests/test_detector_settings.cpp`, and the engine's half is a case in
`tests/rpc/test_rpc_detect.cpp`. A smoke run draws the detector at its
defaults, sends no remembered threshold and writes none of the three.

WHAT THIS PARAGRAPH USED TO SAY: "the radio, the detection thresholds, the
bookmarks, and the status drawer". The bookmark row became the frequency
manager on 2026-09-23; see "Frequency manager" below.

AND WHAT IT SAID AFTER THAT, until later the same day: "the radio, the
detection thresholds, the frequency manager, and the status drawer" and
"Faults come forward in a strip under the bar that exists only while one
does, as chips naming the problem with the full sentence on hover." The pill
named the first of those faults as well, so the owner saw "receiver let go"
beside the receivers button and again in the strip under it. The strip's row
became the control row, and the detection thresholds left their panel for it.

The receivers are one panel, `ui/qml/ReceiverPanel.qml`: the receiver rack,
one strip per receiver in the receiver's colour with a live meter, and the
focused receiver's controls: its own dial, its mode, its bandwidth, the
fine-tuning display below with its own waterfall under it, RDS, decoding and
audio. RDS is offered only on a wfm
receiver granted enough filter to pass the subcarrier, and decoding only on a
receiver whose mode some decoder reads; see "Decoding" below. The passband waterfall keeps its
history in absolute hertz as the receiver moves, shifting rows by
`ui/render/history_shift.h`. AFT is a tick box beside the receiver's dial, off
until ticked; `ui/models/aft.h` carries the loop and the rules below, and it
drives the same `moveReceiverCentre` path as the wheel. The auto filter
sits beside it, also off until ticked; see "Auto filter" below.

**The filter expansion.** "filter ▸" opens what the engine reports about the
filter, the AGC switch, the squelch and the noise controls. The squelch is a
slider in whole dBFS from -119 to -10 with "open" at its bottom stop, which
sends the engine's own -200 dBFS default and so never shuts. Beside it are the
threshold in figures, the receiver's level, so the handle can be set just above
the noise, and, while a threshold is set, a "gate shut" or "gate open" chip
from the receiver's status. A shut gate mutes everything fed from the
receiver's audio, decoders included; the meter and the display carry on. A
move of the slider is a retune in place, as the AGC switch is, never a remove
and an add. `ui/models/squelch_control.h` has the rules, with cases in
`ui/tests/test_squelch_control.cpp`.

**Docked, or popped out.** The owner's call of 2026-09-23, after a live
playtest: the panel starts docked in the main window, under the span, behind a
divider that drags; the rack's "pop out" button or Ctrl+Shift+W moves it into
the receiver window for a second screen, and "dock", the same key or that
window's close button moves it back. It is one item moved between the two, so
the fine-tuning waterfall keeps its history across a pop. Docked, the strip is
much wider than it is tall, so RDS, decoding and audio take a column of their
own on its right; in the window they stack under the fine-tuning display as
they always did. `ui/models/receiver_placement.h` has both rules, with cases
in `ui/tests/test_receiver_placement.cpp`. The top bar's "receivers" button
and Ctrl+R hide and show the panel wherever it is.

Where the panel is, whether it is shown and how tall the dock was dragged are
remembered across runs (`receivers/poppedOut`, `receivers/shown` and
`receivers/dockHeight` in `ui/models/settings.h`), and the receiver window
remembers where it was. A smoke run reads and writes none of it and starts
docked; `--grab-receivers` pops the panel out to photograph the window.

The frame pacer, `ui/render/window_pacer.cpp`, stays installed while the panel
is docked. Its two-window parts act only on a receiver window that is shown,
and a hidden one asks for no frames; the half-refresh hold on the main
window's own requests is a one-window measure, which with the receiver window
closed cut the engine frames the client replaced from 42.4% to 12.8% (see
"Before and after" under "Frame budget").

WHAT THE LAST SENTENCE OF THE PARAGRAPH ABOVE USED TO SAY: "Both windows
remember where they were, and the top bar's "receivers" button brings the
second back after it is closed."

A frequency dial steps one digit per wheel notch, with carry and borrow, and
stops at the source's tuning limits; `ui/models/frequency_dial.h` has the
arithmetic. A wheel rolled away from the operator steps the digit down, the
way it tunes everything else; see "Which way" under the scroll section. The bands are `ui/models/band_plan.h`, which cites the band plans
its edges came from.

## Keys

Every frequent action has a key, and every action the window has is in the
command palette, which Ctrl+K or Ctrl+Shift+P opens over whichever window is
in front. The palette is not a dialog: nothing behind it is dimmed or
blocked, the spectrum keeps drawing under it, and Esc or a click anywhere
else closes it. Typing filters it. Each word of the query has to appear in
an entry with its letters in order, so "wid fil" is enough for "widen the
filter", "20m" for the 20 m band and "mode usb" for switching the receiver to
usb. It lists the bands beside the actions, and the three digital modes the
selector keeps behind its last segment. Return runs the entry at the top.
What cannot run now stays in the list, dimmed and saying what it needs,
below everything that can. `ui/models/palette_match.h` has the matching and
the ranking, and `ui/tests/test_palette_match.cpp` their cases.

The tuning keys step one digit of the radio's dial, the kilohertz digit
until Alt and the side arrows move it, and the dial marks that digit faintly
while the pointer is elsewhere. The filter keys act on the receivers' filter
display once it has focus, which a click on it or Ctrl+E gives it and an
outline in the accent shows, docked or popped out.

One table decides every key. `ui/models/key_actions.h` holds each action's
id, label, group, keys, where the keys apply, what it needs and the name of
its handler. The window binds one application-wide shortcut per action from
it in `ui/qml/Commands.qml`, the filter display looks its keys up in it, the
palette lists it and the key map F1 opens is drawn from it.
`ui/tests/test_key_actions.cpp` holds the table to three rules: no two
actions share a key where both apply, no window key is one the filter
display, the overlay or the frequency manager also takes, and the key map
below is the one the table prints. A smoke run of the client fails when `Commands.qml` lacks a
handler the table names. `revenant-ui --smoke-seconds N --palette QUERY
--grab-main FILE` photographs the palette with a query typed into it, and
`--keymap` in place of `--palette` the key map, on the offscreen platform.

The receiver keys act on the focused receiver in the rack; see "The receiver
rack" below. Next and previous need a second receiver to move to, and the
palette says so when there is none. The detections key puts the arrow keys on
the detection threshold in the control row; nothing in the client lists the
detections themselves.

WHAT THE SENTENCE ABOUT THE DETECTIONS KEY USED TO SAY: "The detections key
opens the detection thresholds, which is the panel there is". The panel went
on 2026-09-23 when its sliders moved into the control row.

WHAT THIS PARAGRAPH USED TO SAY: "Not bound, because the client cannot do
them: next and previous receiver, and solo. The engine holds any number of
receivers and this client holds one per window, so there is nothing to move
to and nothing to solo against." The rack holds up to 64 since 2026-10-02,
and all three are bound. AND WHAT THAT LAST SENTENCE USED TO SAY: "The rack
holds up to eight, and all three are bound." The limit went to 64 in "Raise the
receiver limit from eight to 64".

<!-- The key map. Generated from ui/models/key_actions.h and checked by ui/tests/test_key_actions.cpp: edit the table, not these lines. -->

**anywhere.** In either window, except that a text field keeps the keys it types with.

| Group | Action | Keys |
| --- | --- | --- |
| tuning | step the radio up by the tuning digit | `Alt+Up` |
| tuning | step the radio down by the tuning digit | `Alt+Down` |
| tuning | move the tuning digit left | `Alt+Left` |
| tuning | move the tuning digit right | `Alt+Right` |
| tuning | page the radio up a tenth of the span | `PgUp` |
| tuning | page the radio down a tenth of the span | `PgDown` |
| tuning | type a frequency for the radio | `Ctrl+G` |
| tuning | jump to a band | `Ctrl+J` |
| receiver | put a new receiver on the span centre | `Ctrl+N` |
| receiver | focus the next receiver | `Ctrl+PgDown` |
| receiver | focus the previous receiver | `Ctrl+PgUp` |
| receiver | solo the receiver or stop soloing | `Ctrl+Shift+S` |
| receiver | type a frequency for the receiver | `Ctrl+Shift+G` |
| receiver | remove the receiver | `Ctrl+Del` |
| receiver | turn AFT on or off | `Ctrl+T` |
| receiver | turn the auto filter on or off | `Ctrl+Shift+F` |
| noise | turn the noise blanker on or off | `Ctrl+Shift+B` |
| noise | turn the notch on or off | `Ctrl+Shift+N` |
| noise | turn the automatic notch on or off | `Ctrl+Shift+A` |
| noise | turn noise reduction on or off | `Ctrl+Shift+R` |
| mode | switch the receiver to am | `Alt+1` |
| mode | switch the receiver to nfm | `Alt+2` |
| mode | switch the receiver to wfm | `Alt+3` |
| mode | switch the receiver to usb | `Alt+4` |
| mode | switch the receiver to lsb | `Alt+5` |
| mode | switch the receiver to dsb | `Alt+6` |
| mode | switch the receiver to cw | `Alt+7` |
| mode | switch the receiver to raw | `Alt+8` |
| mode | switch the receiver to sam | `Alt+9` |
| filter | widen the filter | `Ctrl+=` |
| filter | narrow the filter | `Ctrl+-` |
| filter | put the mode's default filter back | `Ctrl+0` |
| filter | put the arrow keys on the filter edges | `Ctrl+E` |
| audio | mute or unmute the audio | `Ctrl+M` |
| audio | turn the volume up | `Alt+=` |
| audio | turn the volume down | `Alt+-` |
| speech | turn speech to text on or off | `Ctrl+Shift+T` |
| display | pin or unpin the spectrum floor | `Ctrl+[` |
| display | pin or unpin the spectrum ceiling | `Ctrl+]` |
| display | zoom the span in | `Ctrl+Alt+Up` |
| display | zoom the span out | `Ctrl+Alt+Down` |
| display | move the zoomed view up | `Ctrl+Alt+Right` |
| display | move the zoomed view down | `Ctrl+Alt+Left` |
| display | show the full span | `Ctrl+Home` |
| display | put the arrow keys on the detection threshold | `Ctrl+Shift+D` |
| panels | open the radio picker | `Ctrl+O` |
| panels | open the frequency manager | `Ctrl+B` |
| panels | open the settings | `Ctrl+,` |
| panels | open the capture | `Ctrl+Shift+C` |
| panels | save the receiver as a memory | `Ctrl+D` |
| panels | show or hide the receivers | `Ctrl+R` |
| panels | pop the receivers out or dock them | `Ctrl+Shift+W` |
| help | open the command palette | `Ctrl+K`, `Ctrl+Shift+P` |
| help | show the key map | `F1` |

**on the filter display.** After a click on the display, or Ctrl+E from anywhere. A step is 10 Hz, 100 Hz with Shift and 1 Hz with Ctrl.

| Group | Action | Keys |
| --- | --- | --- |
| filter edges | select the low edge | `[` |
| filter edges | select the high edge | `]` |
| filter edges | select both edges | `\` |
| filter edges | move the selection down | `Left` |
| filter edges | move the selection up | `Right` |
| filter edges | widen both edges | `Up` |
| filter edges | narrow both edges | `Down` |
| filter edges | put the mode's default filter back | `Home` |
| filter edges | cancel a drag | `Esc` |

**in the palette and the key map.** While the command palette or the key map is open.

| Group | Action | Keys |
| --- | --- | --- |
| palette | next entry | `Down` |
| palette | previous entry | `Up` |
| palette | run the chosen entry | `Return`, `Enter` |
| palette | close | `Esc` |

**in the frequency manager.** While the frequency manager is open. Its search field keeps Del and Ctrl+Z for its own text, and Down moves from the field into the list.

| Group | Action | Keys |
| --- | --- | --- |
| memories | next memory | `Down` |
| memories | previous memory | `Up` |
| memories | recall to the focused receiver | `Return`, `Enter` |
| memories | recall into a new receiver | `Shift+Return`, `Shift+Enter` |
| memories | rename the memory | `F2` |
| memories | delete the memory | `Del` |
| memories | undo the last delete | `Ctrl+Z` |
| memories | search the memories | `Ctrl+F` |
| memories | close the frequency manager | `Esc` |

<!-- End of the key map. -->

## The receiver rack

The receivers' left column is a rack of up to 64 receivers, the most the
engine carries audio for, scrolled when they do not fit, one strip each: its label, its frequency in a fixed-width readout, its mode, a
live level meter, a gain, mute, solo and remove. One receiver is FOCUSED, and
it is the one the rest of the receivers' panel is about: the dial, the mode,
the filter, the passband display, decoding and RDS all follow it. The others
are held: each keeps running on the engine with its own audio and its strip
shows its frequency, mode and level, but nothing retunes it until it is
focused again. `ui/models/receiver_rack.h` holds the rules with cases in
`ui/tests/test_receiver_rack.cpp`, and `ui/models/rack_link.cpp` is the wire
half.

WHAT THIS PARAGRAPH USED TO SAY, before 2026-10-02: "a rack of up to eight
receivers", eight because the palette is eight colours. The owner lifted the
limit for the automatic P25 receivers; above eight the colours repeat and the
strip's number tells two of a colour apart.

**Receivers opened elsewhere.** The rack also lists the receivers an engine
plugin opened, such as the built-in trunk follower's voice calls, and those
another session opened, the phone's among them, because the engine serves one
user and they are this operator's. They are named for whoever opened them and
are otherwise ordinary strips: they can be focused, tuned and removed. One
leaves the rack when the engine removes it, focused or not. A removed one's
slot and name are kept for 30 s so its late transcripts still land.
`ui/models/adopted_receivers.h` has the rules (`rack_adopts`), with cases in
`ui/tests/test_adopted_receivers.cpp`, and `ui/models/rack_link.cpp` applies
them.

**What a click does.** On the spectrum, the waterfall or the ruler:

| Gesture | Where | Does |
| --- | --- | --- |
| click | inside another receiver's band | focuses that receiver, retunes nothing |
| click | anywhere else | tunes the focused receiver there, or opens the first |
| double click | away from every receiver but the focused one | adds a receiver there and focuses it; the focused one goes back to where the first click found it |
| click | a strip in the rack | focuses that receiver |

A click on the span that focuses, retunes, opens or adds a receiver also
brings the receivers forward: shown in the dock if they were hidden there,
and when they are popped out, their window raised if it is on screen, shown
if it was closed, restored if it was minimised, and given the keyboard only
in those last two cases. `ui/models/window_raise.h` has the rule and what
Windows does with each call, with cases in `ui/tests/test_window_raise.cpp`.
Every key is an application-wide shortcut and the wheel goes to the window
under the pointer, so the next key or notch lands whichever window is
active; what follows activation is where the command palette opens.

A narrow receiver inside a wide one is the narrow one's band. The focused
receiver's own band is never a focus target, so a click inside it is the fine
retune it has always been. The first click of a double click has already
retuned the focused receiver by the time the second arrives, so the second
puts it back, mode and edges and all, before the new receiver opens; a
double click on a full rack keeps the first click's retune and says the rack
is full. The rule is said in one line under the strips and in the ruler's
tooltip. Ctrl+N and the rack's "+ add" put a new receiver on the span centre.

**Auto DV.** The owner's requests of 2026-10-02 and 2026-10-03: a switch in
the rack's header, "auto DV", which while it is on gives every P25, DMR,
D-STAR, TETRA or M17 detection on a frequency no receiver covers a held
receiver of its own, heard, in the mode a click on the same detection would
set (`label_tune`): p25p1, dmr, dstar and tetra for their own protocols and
p25p1 for M17. A detection counts when the detector verified that protocol's
frame sync on it, live or held, and a receiver of any mode within half the
protocol's channel of its centre covers it: 6250 Hz for P25, DMR and M17,
3125 Hz for D-STAR and 12500 Hz for TETRA. Two in one pass inside that
distance get one receiver, the stronger's. The switch never removes a
receiver. One the operator removes while it is on stays removed until the
switch is turned on again, and the switch itself is not remembered across a
restart. It stops opening receivers when the rack is full and says which
protocol on which frequency it had no room for. A TETRA receiver makes no
audio and an M17 one plays nothing, so those two are for the decode log once
focused. `ui/models/dv_spawn.h` has the rules with cases in
`ui/tests/test_dv_spawn.cpp`, and `ui/models/rack_link.cpp` opens them.

WHAT THIS PARAGRAPH USED TO SAY. It was headed "Auto P25" and began "a switch
in the rack's header, "auto P25", which while it is on gives every P25
detection on a frequency no receiver covers a held p25p1 receiver of its
own". The switch became "auto DV" on 2026-10-03 and spawns on every digital
voice protocol the detector verifies.

**Auto voice.** The owner's request of 2026-12-22, a switch beside auto DV:
"it's like autodv but only on analog transmissions where speech can be heard
with high confidence. A combination of signal ID confidence and speech
detection." While it is on, a detection gets a held receiver, heard, when both
of these hold:

- signal ID has confirmed it as AM, NFM, USB or LSB at a confidence of 0.6 or
  more, the bar the label tree itself confirms at, and nothing digital is
  gaining under it;
- the engine has listened to it and heard speech, at a confidence of 0.75 or
  more, which takes two looks that agree.

Neither opens a receiver alone. WFM broadcast is excluded whatever is on it,
and so are an HD hybrid station and CW.
Coverage, two detections of one signal, dismissal, a full rack and not being
remembered across a restart are auto DV's rules. A receiver covers what is
within 4000 Hz of it on AM, 6250 Hz on NFM and 1500 Hz on a sideband. A
sideband receiver is placed on the suppressed carrier, taken as 300 Hz outside
the near edge of the band the detector drew, so a voice can come out a little
high or low and want a nudge.

The two switches are independent and can both be on. They share coverage, so
a receiver either one opened is left alone by the other, and each keeps its own
list of dismissed frequencies. Clear all turns both off. Auto voice does not
hold plugin receivers off and never removes a receiver: a talker who has
stopped was still a talker. It has to name a signal and
then listen twice, so receivers arrive over the first minute or two: through
the client and an engine on 2026-12-22, over a made-up band with one recorded
talker on each, AM opened at 18 seconds, NFM at 28 and USB at 80, and a song
on AM and a bare carrier beside them stayed shut. `ui/models/voice_spawn.h` has the rule with cases in
`ui/tests/test_voice_spawn.cpp`; `docs/detection.md`, "Speech", has what the
speech detector gets right and wrong.

**Mute and solo** are the client's, not the wire's: the engine has no such
field, and a receiver nobody hears is simply not subscribed. With a solo in
force only the soloed receiver is heard, muted or not, and one solo replaces
another; with none, every receiver that is not muted is heard. The audio
section's listen switch and the player's volume and mute sit above all of it.

**The mix.** Each heard receiver has its own audio subscription and its own
ring, one per rack slot, and `ui/audio/audio_mix.h` mixes them at the output
device's own rate and channel count, each scaled by its strip's gain, which
runs from 0 dB down to -40 dB and then off. The underrun, gap and overrun
accounting is each ring's own, and the audio section describes the focused
receiver's stream. The owner approved this best-effort mix on 2026-09-23,
with cases in `ui/tests/test_audio_mix.cpp`, `test_resampler.cpp` and
`test_mix_stages.cpp`:

- Every receiver is resampled to the device's rate by a Kaiser-windowed sinc,
  flat to 0.42 of the lower rate and 80 dB down from its Nyquist, and a mono
  one is put on every output channel. From 171000 to 48000 a 20 kHz tone came
  through within 5.2e-5 of its value and a 30 kHz one 93 dB down. A receiver
  at the device's rate is copied while the clock trim below is exactly zero
  and goes through the same kernel otherwise. A wfm receiver at 114000 S/s
  or above hands out the multiplex, so it is filtered to 15 kHz, 85 dB down
  at the pilot, and de-emphasised at 75 us: the station in mono. Turning RDS
  on no longer puts a wfm receiver there. Since 2026-10-02 the engine reads
  its RDS from a companion receiver at 171000 S/s on the same tuning, so the
  receiver keeps its rate and its stereo; `docs/rpc.md` has the companion.
  WHAT THIS POINT USED TO SAY: "A wfm receiver RDS has raised to 171000 S/s
  hands out the multiplex ... the station in mono, which the RDS section's
  chip says." True until "Read a WFM receiver's RDS from a companion so it
  keeps its stereo", GitHub issue #1.
- Receivers are aligned. The focused one leads and is read from its oldest
  frame and never past its newest, holding the whole mix when it runs out;
  every other receiver is read at the index that falls at the lead's instant.
  Receivers' indices share no origin, so each ring keeps an arrival anchor,
  the least arrival time minus stream time seen, allowed to creep up 1/256
  of the way per chunk to follow the clocks drifting; the difference between
  two anchors is the offset between their timelines. A receiver more than
  5 ms from where the lead puts it is moved there, and audio that arrives
  after its instant has been played is skipped rather than played late.
- The engine's clock and the card's are held together by a clock trim,
  `ui/audio/drift_trim.h`. Every receiver is read up to 500 ppm off its
  nominal rate, 0.87 cent, chosen by a proportional and integral loop with
  both roots at 30 s on the lead's lag behind its arrivals: the pull's
  steady-clock reading less the ring's arrival anchor, less the playhead. The
  level held is the one measured over the first 2 s, measured again when the
  lead changes, is moved past a hole or starves. The trim moves at most 2 ppm
  per 100 ms, and the playhead stays continuous across a change, so there is
  no pitch step and no click. On ten simulated minutes of an engine 100 ppm
  fast and 100 ppm slow of the card, `ui/tests/test_drift_trim.cpp`, with
  27 ms chunks arriving up to 4 ms late and a P25 receiver beside the lead,
  the averaged lag stayed within 1.3 ms of where it locked, the trim within
  9 ppm of the drift after three minutes, and no frame was starved, evicted,
  skipped or realigned after the lock; at the nominal rate the same engines
  ran the level 59 ms over or starved the lead.
- Every stream arrives at a listening level and the mix does not level it.
  The engine applies the receiver AGC to what a subscription carries: am,
  usb, lsb, dsb and cw held at a -12 dBFS peak with at most 70 dB of gain and
  the receiver's own attack and decay, nfm and wfm through a fixed gain that
  puts full deviation at the same peak. The receiver panel's AGC switch, behind
  the filter expansion, turns it off, which holds the gain it had.
  `docs/rpc.md` has the stage and the measured levels.
- The sum goes through a soft limiter under -1 dBFS whose gain drops at once
  to what the loudest frame needs and recovers over 100 ms; below the
  threshold it multiplies by exactly one.

The audio section shows the trim in ppm at the end of the line of depths, as
a fixed-width readout. The mix's two counters are chips, there only while
they are not zero: "late audio skipped", in milliseconds across every heard
receiver, and "realigned", the times a receiver was moved to the lead's
instant since the output opened. `ui/models/audio_counters.h` has the wording.

A P25 receiver's audio is its decoded voice at 8000 S/s, which the mix
resamples like any other; `docs/rpc.md` has how the engine serves it. Since
2026-10-02 a D-STAR or DMR receiver's is too, through a vocoder plugin the
engine loaded, and silence with none; the audio section shows its listen
switch on all three, and a TETRA or raw receiver still makes no audio.

**The DV level.** Decoded voice is not levelled by the engine, and P25 played
far below an nfm receiver's noise, which the strip gain cannot make up because
it tops out at unity. A "DV" slider in the audio section, apart from the
volume, since 2026-10-02, boosts every p25p1, dstar and dmr receiver by 0 to
30 dB in whole decibels ahead of the soft limiter, and is remembered in
`audio/voiceGainDb`.
It is one fixed gain, not a second AGC, so it does not ride a talker between
syllables. `ui/audio/voice_gain.h` has the rules with cases in
`ui/tests/test_voice_gain.cpp`.

**Spatial audio.** The "spatial" switch in the audio section, also in the
Ctrl+K palette, places every heard receiver around the listener by its
absolute frequency: the low edge of the captured span hard left, the centre
ahead, the high edge hard right, and a receiver outside the span at the nearer
edge. It is for headphones. The span is the whole captured one and not the
zoomed view, so zooming moves nothing. It is off until switched on, and
remembered in `audio/spatial`. With it off the stage is not entered and the
mix is the one described above, bit for bit.

- The model is a rigid spherical head from published formulas, cited in
  `ui/audio/spatial.h`: Woodworth's time difference, 656 us at the edges, and
  Brown and Duda's one-pole head shadow, whose phase stretches that to 857 us
  at 300 Hz. The far ear is also turned down by up to 6 dB at every frequency,
  a figure chosen and not derived, because a head shadows little in the voice
  band. There is no measured HRTF. A receiver dead ahead comes through flat.
- Decoded voice takes the same path as analog, after the DV level. At
  8000 S/s and hard to one side the near ear measured 6.9 dB over the far one
  at 300 Hz and 8.1 dB at 500 Hz, and more than 12 dB at 1500 and 3000 Hz.
- The focused receiver plays at full level and the others 6 dB under it. When
  the focused one is not heard, nothing is turned down.
- A retune, a front-end move, a focus change and a strip's gain glide with a
  40 ms time constant, on fractional delays, and the switch crossfades over
  30 ms. A receiver that opens is at its place from its first sample, faded in
  over 5 ms, and one that closes decays over 5 ms. The two ears share a fixed
  delay of 18 frames at 48000 S/s, 0.4 ms, that the plain mix does not have.
- A stereo wfm station is folded to mono first, since one receiver is one
  place. An output of more than two channels gets the front left and right. On
  an output of one channel the switch is disabled and a chip says why. The
  limiter still holds the sum and turns both ears down together.
- With 64 receivers, half at 8000 S/s and half near 48000, all resampled, a
  10 ms pull took 3.9 ms at the median and 4.2 ms at the 99th percentile with
  the switch on, against 3.7 ms at the median with it off, on the 7950X on
  2026-12-23. The resampler is nearly all of it. Rerun it with
  `revenant_ui_tests "[cost]"`.

`ui/tests/test_spatial_audio.cpp` holds all of this against real rings. Those
are measurements of the output: nobody had listened to it when this was
written. The phone gateway's mix is its own and does not place anything.

The mix reads all 64 slots. WHAT IT DID UNTIL 2026-12-23: it kept its per-pull
state in arrays of sixteen, from when the rack held eight, so a receiver in
slot 17 or later was subscribed, shown as heard and silent.

WHAT THE THREE POINTS BEFORE THIS USED TO SAY, as the open decisions of the
first mix: "A ring at another rate or channel count than the lead's, the
focused receiver's when it is heard, is left out of the mix rather than
resampled, because the client holds no DSP"; "There is no alignment across
receivers. Each ring plays from its own head"; "The sum is plain, so several
loud receivers can exceed full scale and the device clips." The first is what
killed the audio when RDS raised the focused receiver to 171000 S/s, since the
sink was opened at the focused receiver's format and the device refused it, and
it also left every mono receiver out of the mix under a focused stereo one.

WHAT THE LEVEL POINT USED TO SAY, until the engine applied the AGC:
"Amplitude-detected receivers, am, usb, lsb, dsb and cw, are levelled by an
AGC with VrxParams' own 10 ms attack and 500 ms decay", in the mix, because
"their demodulators hand out audio in the input's units and the engine applies
no AGC, so on 2026-09-23 those five peaked at 3e-7 to 2e-6 through `tests/rpc`'s
harness, where nfm and wfm peaked at 10.0 and 4.6, and the owner heard nothing
from any of them." That AGC was the client's LevelAgc and it is gone; the
engine's is the one described above.

WHAT THE FIRST POINT USED TO SAY, until the clock trim: "a 30 kHz one 93 dB
down; equal rates are a copy." A receiver at the device's rate is read a few
ppm off its nominal step once the trim moves off zero, which a copy cannot do.

**The colours** are `ui/models/receiver_palette.h`: eight, taken by slot and
wrapping past the eighth, so the ninth receiver wears the first one's colour
and the strip's number tells the two apart. The same colour goes on the strip,
the marker on both displays, the ruler's band and the focused receiver's
passband display. WHAT THE FIRST SENTENCE USED TO SAY: "eight, one per slot".
True while the rack held eight; the slots went to 64 on 2026-10-02.

The eight are a search over an OKLCH grid,
seeded with the azure the marker always had, and `ui/tests/test_receiver_palette.cpp`
holds them to at least 10 in CIEDE2000 between any two, in normal vision and
in protan, deutan and tritan vision simulated with the severity 1.0 matrices of
Machado, Oliveira and Fernandes (IEEE TVCG 15(6), 2009), and to staying off
the detection magenta. The worst pair is 10.18, in tritan vision. The held
receivers are drawn fainter and without edge rules, so the focused one is the
one that stands out.

**The rack does not survive a restart.** The owner decided on 2026-09-27 that
the radio comes back: an engine the window started reopens the last radio
opened, "At launch" above. The receivers, their modes and their passbands are
not restored, so the rack comes up empty and its empty state says so. A
reconnect within a session puts every receiver back.

WHAT THIS PARAGRAPH USED TO SAY: "**Nothing survives a restart.** Whether a
session comes back as it was left is the owner's decision on session restore
and has not been taken". The radio half of it was taken with "Start the engine
from the client and reopen the last radio"; the receivers are still not
restored.

`revenant-ui --receiver FREQ:MODE` may be given as many times as the rack has
slots, 64; the first is focused and the rest are held, which is how the rack
is photographed with `--grab-receivers` and the span's markers with
`--grab-main`. WHAT THIS SENTENCE USED TO SAY: "`revenant-ui --receiver
FREQ:MODE` may be given up to eight times". Nothing in `main.cpp` counts them;
the rack's limit is the limit, and it went to 64 on 2026-10-02.

## Frequency manager

Bands, memories, tags and scan lists, in a panel the top bar's "memories"
button opens, or Ctrl+B. It is a popover and not a dialog: the span keeps
drawing under it, and a click elsewhere or Esc closes it. It works with no
engine connected, since importing, editing and exporting need no radio;
recalling needs an open source. Ctrl+D saves the focused receiver into it
from anywhere. The rules are Qt-free headers with cases in `ui/tests`:
`ui/models/memories.h` for the model, the file, search, sort, undo and scan
lists, `ui/models/memory_import.h` for the importers and the CHIRP export,
`ui/models/json_lite.h` for the JSON underneath both.
`ui/models/frequency_manager.cpp` is the Qt half and
`ui/qml/FrequencyManagerPanel.qml` the panel.

**A memory** is the bookmark grown up: a name, an absolute frequency in
integer hertz, a mode by the engine's name, filter edges in hertz from its own
centre (both zero for the mode's default), tags, a note, a group, and when it
was made and last recalled. Everything `ui/models/bookmarks.h` argues about a
bookmark holds for it, including that nothing is recalled until somebody picks
it, so remembering a thousand of them makes no claim about a band at startup.

**Where it lives.** One file, `memories.json`, in the application data
directory: `%APPDATA%\Locke Werks\Revenant\memories.json` on Windows. Not
QSettings, which held the bookmark list as one registry string rewritten whole
on each change; a file is what a thousand entries want and what an operator
can back up. The panel prints the path. It is rewritten whole on every change, to
a file beside it that is renamed over it, so a crash mid-write leaves the
previous file. The gateway for paired clients writes it too: both take the same
lock, and a change made to an older content is made again on the present one.
The client looks at the file each second and loads it when it has changed. A file
that will not parse, or that a newer client wrote, is read-only for the
session with the reason on a chip: rewriting it from an empty list is the one
way this could lose an operator's memories, so it is refused.

Every write puts `"shared": true` into the file, beside `version`. A file without
it was last written by a client up to v0.11.0, which rewrites the file from what
it read at its start. Before an import is written, the file is kept as
`memories.before-import.json`, replaced by the next import. The gateway keeps
`memories.before-gateway.json` once, before its first write, and
`memories.before-older-desktop.json` when an older client has written over a
shared list; that client's file is taken as it is. If a copy for an import or for
the gateway's first write cannot be made, the file is not written.

The schema, version 1:

```json
{
  "format": "revenant-memories",
  "version": 1,
  "memories": [
    { "id": 7, "name": "KXYZ", "hz": 98500000, "mode": "wfm",
      "low": -100000, "high": 100000,
      "tags": ["broadcast", "local"], "notes": "", "group": "FM",
      "created": "2026-09-23T21:04:11Z", "used": "2026-09-23T21:30:00Z" }
  ],
  "scan_lists": [
    { "name": "tower", "kind": "memories", "members": [7, 9] },
    { "name": "2 m", "kind": "range", "low": 144000000, "high": 148000000,
      "step": 12500, "mode": "nfm" }
  ]
}
```

`hz`, `low`, `high` and `step` are integers and are read from their literal,
never through a double. `id` is stable for a memory's life, which is what scan
lists name; only a desktop up to v0.11.0 gives a deleted memory's id out again.
New ids count on from the microseconds since 1970, or from the highest one in
the file if that is more, and stay below 2^53, so they need 64 bits. `created` and `used` are UTC to the second, and absent
when unknown. An entry with no frequency or no mode is skipped and
counted in the status line; a repeated id is given a new one rather than lost.

**The old bookmark list comes across once.** On the first run with no
`memories.json`, every entry the bookmark row showed becomes a memory with the
same name, frequency, mode and edges, in the same order, with no creation
time. An entry the old reader dropped without a word (no frequency, no mode)
is counted in the status line instead. The registry value `bookmarks/list` is
left where it was, so an older client still has its list.

**The list.** The search matches every typed word, without case, anywhere in a
memory's name, group, notes, tags, mode or frequency, the frequency both in
megahertz and in hertz, so "146.52" finds 146520000. The tag chips filter to
memories carrying every chosen tag. The column heads sort by name, frequency,
mode, tags or last use, and a second click turns the column round; ties fall
back to frequency and then id, so rows do not swap on a refresh. Frequencies
are in the monospace family. The current row's fields sit under the list and
are written as each is left, which is editing in place; changing a mode puts
the new mode's default filter on it. Delete is the cross or Del, and undo, the
button or Ctrl+Z, puts the memory back in its place and in every scan list it
was in, fifty deep.

**Recall** is Return, a double click or the row's "recall", into the focused
receiver; Shift+Return or "+rx" adds a receiver to the rack for it instead,
and refuses in words when the rack is full. Both go through
`EngineLink::recallPlace`, which is the bookmark recall with a flag, so a
memory outside the span retunes the front end first and is placed when the
granted centre arrives, on the two-turn rule in `ui/models/bookmarks.h`. A
recall stamps the memory's last use.

**Import** takes a path or a file dropped on the panel, reads it, and shows
what it would add and every entry it would not, with the line and the reason,
before anything is added. It de-duplicates against the list and within the
file: the same frequency to the hertz under the same name, without case or
surrounding space, is a duplicate, and two names on one channel are two
memories. Four formats, told apart by content first and file name second:

- SDR#'s `frequencies.xml`: `MemoryEntry` elements. `GroupName` becomes the
  group, `IsFavourite` a "favourite" tag, `FilterBandwidth` the edges. A
  non-zero `Shift` is recorded in the note and not applied.
- SDR++'s `frequency_manager_config.json`, whose lists become groups, or a
  bookmark export from it.
- CHIRP's CSV export, columns found by header so both of the headers CHIRP
  writes read. Frequency, name and mode are taken; duplex, offset, the tone
  fields, skip and the D-STAR call fields go into the note in CHIRP's terms,
  with the Comment column ahead of them.
- Revenant's own file, which is what an export or a backup is.

What each reader was written from is cited in `ui/models/memory_import.h`:
published descriptions and files other people published, CHIRP's wiki page on
the memory editor columns and its stock configuration CSVs, the SDR++ user
guide, and published SDR# and SDR++ files. No implementation's source was read.
SDR++'s mode numbers 0, 1 and 2 are confirmed by those files; 3 to 7 are taken
from the order its radio menu lays out the rest, which is the weaker evidence
and the first place to look if an SDR++ import comes in on the wrong mode.

A saved bandwidth becomes edges symmetric about the frequency, except usb, which
runs from the carrier up by the bandwidth, and lsb, down. Revenant's own SSB
default starts at 300 Hz; an imported width is kept as it was saved.

| Revenant | SDR# `DetectorType` | SDR++ `mode` | CHIRP `Mode` read | CHIRP `Mode` written |
| --- | --- | --- | --- | --- |
| am | AM | 2 | AM, NAM | AM |
| nfm | NFM | 0 | FM, NFM, empty | FM |
| wfm | WFM | 1 | WFM | WFM |
| usb | USB | 4 | USB | USB |
| lsb | LSB | 6 | LSB | LSB |
| dsb | DSB | 3 | none | left out |
| cw | CW | 5 | CW | CW |
| raw | RAW | 7 | none | left out |
| p25p1 | none | none | P25 | P25 |
| dstar | none | none | DV | DV |
| tetra | none | none | none | left out |

Anything else is refused and listed with its reason, never guessed: DMR and
DN (System Fusion), CWR because Revenant's cw has no reversed sideband, Auto
because a memory needs a mode, and every other value by name. DN is refused
because the engine does not demodulate System Fusion. DMR is refused with the
reason "DMR is not a mode the engine demodulates", which `map_chirp_mode` in
`ui/models/memory_import.h` still gives and which has been false since the
engine gained its dmr demodulator on 2026-09-23 ("Append a dmr demodulator
that hands DMR its fine stage"). WHAT THE FIRST SENTENCE USED TO SAY: "DMR and
DN (System Fusion) because the engine does not demodulate them".

**Export** writes what is listed now, so a search or a tag filter is also an
export selection: Revenant's JSON, with the scan lists trimmed to the memories
exported, or a CHIRP CSV with CHIRP's neutral tone and duplex values, the note
as the Comment and a memory whose mode CHIRP has no name for left out and
counted.

**Scan lists** are a named list of memories, made from what is listed, or a
range with a step and a mode, refused past 100,000 channels. They are the model
only: saved with the memories, and nothing scans them yet. The scanning engine
is a later task, and the panel says so where the lists are shown.

`revenant-ui --smoke-seconds N --memories FILE --panel memories --grab-main
PNG` photographs the panel on a sample list, and `--preview-import FILE` puts
an import preview in it first. A smoke run never writes a memory file: it
reads only what `--memories` names, and without it starts empty.

## Recordings

The owner asked on 2026-09-23: "I want to be able to load recordings from the
UI, switching from the dongle." A recording is a source in the radio panel,
in a section of its own under the radios and always drawn, since choosing a
file needs none of the device listing the radios need.

**Choosing one.** "open recording…" opens the platform's file dialog, the one
modal thing in the window: browsing a filesystem is the operating system's
job and a drawn browser in the panel would be a worse copy of it. Its first
filter is every type the engine opens, WAV, RF64, BW64, SigMF by either half
and the raw `.cu8`, `.cs8`, `.cs16`, `.cs24` and `.cf32`, then one filter per
kind and "All files" for a raw file with some other extension. Under the
button are the last ten opened, newest first, kept in QSettings under
`recordings/recent` (`ui/models/settings.h`). An entry holds the centre, rate
and format as they were typed, so a recording that states no centre reopens
with the one it needed. A file that is not there is hidden and not forgotten,
so a recording on an unplugged drive comes back with the drive.

**What the file says, before anything is sent.** Container, format and bit
width, rate, channels, length and centre, with the notes the engine would
attach and, when the engine would refuse the file, its reason in a chip and
the open button dead. `ui/models/recording_header.h` reads it.

The client reads the header, not the engine, because the wire has no call that
describes a file without opening it: `listSources` enumerates devices and a
file is named rather than enumerated, `sourceDescriptor` describes what is
already open, and neither carries a centre frequency. core/rpc is read-only
from `ui/`. So the reader follows `core/source/file_source.cpp` rather than
improving on it: the same container sniff in the same order, the same five
formats, the same refusals. **The path is resolved by the engine**, on the
engine's machine. `revenant-engine` binds loopback only, so today that is this
machine and the preview reads the file the engine will open; for an engine at
any other address the preview says the engine opens the path on its own
machine. After every open the window compares the length, rate, format and
centre the engine reports against what the preview read, and says so in the
strip when they differ.

**The centre.** Prefilled from the file when it records one, and then a
different one typed over it is refused with the engine's own reasoning, since
the engine refuses a centre that disagrees with the container. Required when
the file records none, which is every KF4FIC wideband WAV. For those the name
is read for a guess, offered beside the box and never filled in on its own:
"7000_7300kHz" gives the band's midpoint, 7150000, labelled as the band and not
necessarily the tuning, which is the assumption `docs/recordings.md` made and
says it made; "7100kHz" or "7100000Hz", as HDSDR and SDR# name theirs, gives
that frequency. A bare number is never read as one, because a date, a time and
a sample rate are bare numbers in the same names. A raw file also needs its
rate, and its format when its extension names none; a container's own rate is
not restated. `ui/models/recording_plan.h` has these rules, and a SigMF
recording that retunes is refused there because the engine opens one of its
segments only when `segment=` names it and this section does not offer that.

**Opening** builds `file:///C:/...?center=...&pace=1` (with `rate=` and
`format=` for raw) and hands it to `EngineLink::openSource`, the call and the close-then-open
the radios use. Receivers, audio, decoders, RDS and the detector go, the
waterfall starts again and `sourceEpoch` tells the window its indices
restarted, exactly as on a radio change; opening a radio from the list above
goes back. One thing had to be fixed for that to hold from the command line:
an open posted before the connection existed was applied on the first pass,
whose epoch poll then took the new epoch for a first sighting and kept the
closed source's spectrum subscription, so nothing was drawn. The connection now
records the epoch it opened on.

**While one plays**, a strip under the top bar, there only while a recording
is open, gives its name, its position against its length on a two-pixel line,
the pace in force, a 1x, 2x, 4x and max control, and "plays once".

- **Pace.** The section sends `pace=1`, and `openSource` adds it to a file URI
  with none, so a recording plays at realtime on an engine started for the
  dongle at `--pace 0`. Before that it played at the engine's `--pace`, which
  there replayed a recording as fast as the GPU retired it, measured at 319x
  realtime on the 60 s excerpt over a synthetic scene. The control sends
  `Session.setSourcePace` and fills the segment the engine then reports in
  `sourcePacedBy`, so a pick shows when it has landed and a `pace=3` typed
  into a URI fills none. The text beside it is the pace in force, plus what
  the source reaches only where that says something: "max, 11.8x", or "4x
  realtime asked, running at 2.1x" for a source that cannot keep up.
  `docs/rpc.md`, "A recording a client opens plays at realtime", has the rule.

Two things are not on the wire and are not drawn as though they were:

- **Seek.** `SourceDescriptor::seekable` is true for a file and its note in
  `core/rpc/revenant.capnp` says nothing seeks yet. The position is a readout.
- **Loop.** The file backend's URI grammar has no loop key and the source
  ends when the bytes do.

WHAT THIS PARAGRAPH USED TO SAY, before 2026-09-23, under **Pace**:
"`sourcePacedBy` is the `--pace` the engine was started with and nothing on
the wire sets it", and "Start the engine with `--pace 1` to listen to a
recording."

**At the end** the strip says "ended at" the length, and the engine keeps
serving. Until 2026-09-23 `revenant-engine` exited when any source ran out,
so a recording opened over the dongle took the engine with it when it
finished; only the command line's own source ends the process now.

**From the command line**, `--open-recording PATH[:CENTER]` does the same
open at startup, the centre in the frequency box's grammar and split off the
last colon, so a drive letter is never taken for one. Given more than once,
each earlier one goes on the recent list as though opened and the last is
opened; one that cannot be opened yet is left in the section with its reason
on stderr. `--open-panel radio` opens the panel, and with `--grab-main` the two
photograph the section and a recording playing on the offscreen platform,
where the native dialog cannot be driven.

**What opening costs that it did not choose.** A source change makes the
window ask for the device listing again, which `note_source_epoch` does so the
panel's rows do not describe the world before the switch, and listing opens
every device index to describe it. With a dongle held by another process that
open is refused, librtlsdr prints `usb_open error -3` on the engine's stderr,
and the row says the device is busy. Whether a refused open does anything to
the holder's stream was not measured. It is the radios' behaviour rather than
this section's, and a listing that waited for the panel to be open would avoid
it.

## Auto-scaling, both ends

The colour map's floor and ceiling both track the signal automatically, over a
time constant of about thirty seconds. Not a fixed floor with an automatic
ceiling, and not two sliders the operator is expected to ride.

Each display scales on what that display is showing. The wide spectrum scales
on its visible span, so zooming into a hundred kilohertz of a twenty megahertz
capture rescales to what is in that hundred kilohertz. The fine-tuning display
below scales on the receiver's passband. A display scaled by something it is
not showing is the version of this that looks broken for reasons nobody can
name.

Three things decide whether this feels right or feels like a fault.

**Percentiles, not extremes.** The minimum and maximum of a frame are a dead
bin and a spur. One stuck bin at the bottom of the range pins the floor there
forever, and a single carrier pins the ceiling, and between them the noise
floor and the signals all end up compressed into the middle of the colour map.
Track a low and a high percentile instead, so the scale follows the body of the
distribution. This was written as "something like the fifth and the
ninety-ninth" before either end had a number; both now do, in
`core/dsp/spectrum_levels_reference.h`, as `kSpectrumLowPermille` 50 and
`kSpectrumHighPermille` 990, which is the fifth and the ninety-ninth. That
header is the source of truth and carries why the high end is not higher.

**Asymmetric attack and decay.** Thirty seconds is the decay. Expansion has to
be much faster or a signal that appears suddenly is clipped flat for half a
minute, which on a waterfall reads as a solid bar with no structure in it.
Expand within a frame or two, contract over the thirty.
`core/engine/spectrum_scale.h` holds both as `decay_seconds` 30.0 and
`attack_seconds` 0.025.

**On the device.** The spectrum frame is produced on the GPU and the
percentiles are computed from it there. Reading a frame back to the host to
measure it would put the one thing this architecture exists to avoid back into
the path, per the note in `core/engine/engine.h` about what is permitted to
cross the bus.

**Where the noise sits.** Asked by the owner on 2026-10-07, at 145 MHz on
tuner auto gain with no strong signal, where noise filled the spectrum from
bottom to top. Both span displays now place their ends by one rule,
`place_ends` in `ui/render/spectrum_scale.h`: the drawn noise level goes 12% up
the map, the strong level at the top, and the map is never narrower than
40 dB. The old rule put the noise on the bottom edge with a 12 dB minimum, and
on an empty band the engine's ceiling decays into the noise, so the minimum
was the whole plot. The header carries the arithmetic for 40: at one bin per
column the noise's one-in-a-thousand spike is 8.4 dB over its mean, which on a
40 dB map reaches a third of the height. The passband pane and its waterfall
keep the old rule.

**The span waterfall scales as a whole.** Also 2026-10-07: "not with each new
row per se, but all together as signals come into the waterfall." Each row is
stored as 16-bit level codes beside its colours, and every row on screen is
coloured against one pair of ends. Those ends come from the history itself,
the level a quarter of its pixels sit below for the noise and the top
thousandth for the strong level, placed by the same rule as the spectrum, and
they ease over 3 s when expanding and 30 s when contracting, in source time.
Tiles coloured against ends more than a quarter decibel out are recoloured
from their codes a few a frame. `ui/render/waterfall_scale.h` has the design.

The operator can still pin either end. Automatic is the default because it is
right almost always, and the exception is comparing two captures, where a
scale that moves is a scale that lies about which signal was stronger.

A pinned end is drawn exactly where it was pinned. That reads as obvious and
is the rule a display will break as soon as it has a minimum span to enforce
or a correction of its own to apply, so it is written down: when something
has to give, it comes out of the end that is still automatic, and if both
ends are pinned nothing gives at all. The CLI got this wrong first and drew
a pinned ceiling up to 21.4 dB above where it was asked for, which defeats
the one job pinning has.

## The level scale, the noise floor and the peak

Asked for by the owner on 2026-09-23: a vertical scale on both spectrum
traces, and on the span spectrum alone a marker for the noise floor and one
for the strongest signal.

**The scale.** Both traces carry dBFS ticks up their right edge, with a
faint gridline across the pane at each labelled one and a short mark at the
edge for each minor one. The ticks are planned from the ends the trace is
actually drawn against, the item's `drawFloorDb` and `drawCeilingDb` on the
span, so they move with the auto-scale and sit still under a pin. The step is
the smallest of 1, 2 or 5 times a power of ten decibels that leaves a label's
height and a 14 px gap between neighbours: 10 dB on a 300 px span showing 70
dB, 20 dB on the passband pane at its 96 px minimum, single decibels between
two pins set 6 dB apart. A label that would reach into the detection labels
along the top of the span, or off either edge, is dropped and its tick kept.
`ui/models/level_scale.h` has the rule and `ui/tests/test_level_scale.cpp`
holds every height from 20 to 1200 px against every span from one decibel to
two hundred with no two labels touching. The gridlines are drawn under the
trace's fill, so a line never crosses a carrier; the numbers are outlined in
the background colour rather than set on plates, so they read over the trace
without hiding a strip of it. The passband pane's scale follows that pane's
own ends, which the span's pins do not reach.

**The noise floor is the detector's.** The detector keeps a floor per fine
bin and uses it on every decision, and `DetectionList.noiseFloorDbfs`
carries its median across the span on every detections poll; the marker
draws that, and its plate reads "noise ... dBFS". It sits under the band of
noise the trace shows, by about what the auto-scale's reduction correction
adds, because the trace draws the largest bin under each column and the
detector's floor is per bin. That gap is the display's; the detector's
figure is the one every detection's SNR is measured against.

Until the detector has decided, and from an engine older than the field, the
span falls back to measuring the floor off its own trace: the level a
quarter of the drawn columns sit below, eased over a second of source
time. A quarter rather than the median because a broadcast band can be
more than half stations. It is not the auto-scale floor, which is where the
colour map starts rather than where the noise is, and which parts from the
noise whenever it is pinned or still following noise that rose. Its plate
reads "noise ... dBFS est.", with the reasoning on hover. The line is dashed,
over the fill and under the trace; the plate goes under the bottom of the
noise, where there is only fill.

The next paragraph was measured before 2026-10-07, when the floor still went
on the noise; since then the noise is drawn 12% up the map (see
"Auto-scaling, both ends") and the estimate's line sits inside the pane.

On a flat band with the auto-scale free the estimate sat a few decibels
under the bottom edge, because the floor's reduction correction is built to
put an empty band's columns on that edge. Measured: the synthetic wideband
scene, seed 7 at 2.4 MS/s, drew its floor at -92.5 dBFS and the estimate
read -94.8; the labelled SigMF scene at 2.16 MS/s drew -92.5 and read -95.2.
The line is then not drawn and the plate, on the bottom edge, leads with a
down arrow. With the engine's floor held at -125 dBFS the same synthetic
scene drew its floor at -108.2 and the estimate, -95.1, sat in the middle of
the pane with its line.

**The peak is the whole source's.** The strongest bin across the whole frame,
which is every hertz the source delivers, whether or not a receiver is open;
the owner's correction of 2026-09-23 took it off the focused receiver's
passband. The largest bin of each frame cannot be read: two carriers a
decibel apart trade it on noise, and the loudest bin inside one broadcast
station wanders across it. So the marker is held on one signal until another
is 3 dB louder than both that signal's reading and the level on the plate,
and while it stays its level and position ease over a quarter second of
source time. The cost is that the signal named can be up to 3 dB quieter than
the loudest bin in the frame. A tick points down at the peak and the plate,
"peak ... dBFS ... MHz", sits over the tick, where the pane is empty because
nothing else is as tall. A peak above the top of the scale cannot be pointed
at, and its plate goes beside it, under the detection labels, leading with an
up arrow. Neither plate enters the detection labels' strip or covers the
ceiling's pin plate. `ui/models/span_markers.h` has both markers and both
placements, with cases in `ui/tests/test_span_markers.cpp`.

What the offscreen grabs show: the scale's numbers and both plates. The
trace, the gridlines, the edge marks and the noise line are scene graph
geometry and have not rendered in an offscreen grab, so they are held by the
tests above rather than by a picture.

## The fine-tuning display

A second spectrum and waterfall showing the receiver's passband and what is
around it rather than the wide span, in the manner of SDRuno's second
spectrum window. It is
what makes parking a filter on a signal precise rather than approximate, and
it is where a drifting carrier is visible as drift rather than as the audio
slowly going wrong.

**It is a transform of the receiver's own display stream, not a zoom of the
wide one, and the receiver's filter is not in it.** The pane shows the
neighbourhood the way SDRuno's does: an honest spectrum of what is on the air
around the receiver, with the filter drawn over it by the client as two rules
and a fill. `core/engine/vrx_stage.cpp` runs a display tap beside each
receiver's fine stage: the same kernel, `core/shaders/vrx_fine.comp`, reading
the same coarse channel and mixing by the same exact rational frequency, so
the pane's DC is the fine stream's DC to the hertz, then a fixed anti-alias
lowpass and an integer decimation, and none of the receiver's own filter.
`core/dsp/vrx_reference.h`, "The display tap", has the design; it is proved
bit-exact against its CPU twin on every rung in
`tests/reference/test_vrx.cpp`.

One small FFT of that stream gives native resolution across the pane.
Zooming the wide transform gives whatever its bins are worth there instead,
and the comparison is the point: at 20 MS/s on 64 channels the narrowest
display rate is 31.25 kS/s, where a 4096-point transform resolves 7.6 Hz,
and a 2^18 transform of the 20 MHz span resolves 76 Hz. Ten times coarser,
from a transform sixty-four times larger, and no amount of interpolation puts
the difference back.

**The rate rule.** The pane is the central half of the transform, which is
what `core/shaders/spectrum.comp` keeps natively, so it spans half the display
rate. The anti-alias filter is flat to the pane's edge and in its stopband by
three quarters of the display rate, the nearest frequency that folds back into
the pane, so nothing is aliased into what is shown. The display rate is the
channel rate divided by an integer R, which makes the resampler a pure
decimator with no fractional phase. R is the largest rung of the channel
rate's ladder that keeps the pane at least four passband reaches wide, where
the reach is how far the passband's further edge sits from the pane's centre:
a symmetric band B wide gets a pane of at least 2B, a one-sided USB band
[0, B] at least 4B. Each rung is the smallest divisor of the channel rate at
least twice the one below it, and the 256-tap filter reaches 80 dB across the
transition only up to R = 25, so at the canonical 75 kS/s and 625 kS/s
channels alike the ladder is 1, 2, 4, 8, 20. The narrowest pane at 625 kS/s is
therefore 15.6 kHz, and the widest, at R = 1, is one channel spacing.

**The pane holds still while an edge is dragged.** The display rate does not
track the passband; it steps only when the reach crosses a rung, and rungs
are at least a factor of two apart. Dragging a USB filter's high edge from
1 kHz to 20 kHz, twenty times wider, in 250 Hz steps on a 75 kS/s channel
moves the display rate three times, 9375 to 18750 to 37500 to 75000 S/s, and
at none of the other 73 positions. A retune that keeps the rate keeps the
display stream running, because the stream is a pure function of the
absolute sample index; one that changes it restarts the stream, and the graph
counts the frames it skips while the new window fills. The client's frozen
mapping below covers the drag itself.

**What it shows, measured.** White noise at -40 dBFS across a 2.4 MS/s
source, a 6 kHz NFM receiver 1 kHz off a 75 kS/s channel's centre, one tone at
-40 dBFS 1 kHz inside its passband and one 2 kHz outside it, a 1024-point
transform, one second of signal. `tests/engine/test_engine_passband.cpp`,
"the passband pane shows the neighbourhood rather than the filter", prints
both sets of figures.

| | fine stream, before | display tap, after |
| --- | --- | --- |
| pane | 48 kHz, 1024 bins at 46.88 Hz | 18.75 kHz, 512 bins at 36.62 Hz |
| noise floor inside the passband | -84.18 dB | -85.06 dB |
| noise floor outside it, averaged | -120.41 dB | -85.16 dB |
| noise floor by eighths of the pane | -88.47 to -175.43 dB, 88.69 dB spread | -85.01 to -85.42 dB, 0.41 dB spread |
| tone inside, peak bin | -40.36 dB | -40.31 dB |
| tone 2 kHz outside, peak bin | -123.98 dB | -40.72 dB |
| the two tones' main-lobe power | | -36.97 and -36.98 dB |

The display filter's own passband ripple, measured on the device with tones
across the pane at R = 2, is 1.8e-5 dB, and tones at the frequencies that
would fold into that pane came out at least 127 dB down, against a design
floor of 80 dB. The 0.41 dB spread across the eighths is the estimate's own
scatter: eight means of 64 correlated bins over one second of noise, by a
rough count of about 37 independent windows and 32 independent bins in each,
are expected to range over about 0.36 dB. The peak-bin difference between the
two tones is the analysis window's scalloping, since they fall at different
fractions of a bin; summed across their main lobes they agree to 0.01 dB.

What the pane still shows is the coarse channel's own shape. A receiver near
the edge of its channel, or one whose pane is a whole channel spacing wide,
sees the channelizer's prototype roll off at one side. That is what the
receiver's channel holds, and the fine stage filters the same samples.

**What it costs.** A receiver with no sink attached records no display
dispatch and no transform; what it holds is a display ring a window deep and
a 257-entry tap table. Attached, the display tap is one more dispatch of the
fine kernel beside the fine stage, and the transform is one pass where it
used to be two. Measured at 20 MS/s, 64 channels and 65536-sample blocks on
the RTX 4090 by the hidden cost case, each figure the minimum of five
end-to-end runs, twice over. Attached, per receiver per block with a
2048-point transform: 15.2 and 16.1 us at eight receivers, 20.0 and 15.3 at
thirty-two; with 512 points, 13.3 and 15.1 at eight. One receiver does not
repeat, 14.7 and 5.3, for the reason core/engine/graph.cpp gives. The
two-pass stage over the fine ring measured 14.6 to 16.2 us at eight, so
attaching a sink costs what it did before, within what this measurement
repeats to.
Detached, against an engine with no passband stage at all: -2.0 to 11.6 us
in the first set and -0.6 to 0.8 in the second, which is the wall clock's
own noise around zero.

WHAT THIS SECTION USED TO SAY. "It is a transform of the fine stream", whose
ring is "mixed to DC and limited to the requested bandwidth", with "Its span
is the demodulation rate" and "Wider is the right direction for this: the
display shows the filter's skirts and what sits just outside them". It showed
the skirts, and they were the fault the owner saw: a pane wider than the
filter carried the filter's own magnitude response in its noise floor, full
level inside the passband and stopband level outside, and the hump moved with
every dragged edge. The resolution figure was "a 4096-point transform of a
48 kS/s fine ring resolves 11.7 Hz". And the section closed "This is also why
the feature is cheap. The expensive part, getting a receiver's baseband onto
the device at the right bandwidth, is already paid for by the demodulator":
the display tap is a second dispatch, measured above.

### The filter is dragged here

The passband is drawn over that transform as two rules and a fill, and the
rules are handles. `ui/render/passband_item.cpp` holds the interaction and
`ui/models/receiver_link.cpp` the round trip; what belongs in this document
is the three decisions that are about the display rather than about the code.

**The rules and the picture are placed from one axis.** `PassbandGeometry`
carries bin zero as the exact rational the fine stage mixed to DC, and both
the trace and the rules go through it. That is what makes the display right
on CW without anything in it knowing about CW: on that one mode the axis sits
a sidetone below the receiver's centre, and a display that derived the axis
from `VrxParams::center` would draw the filter one pitch out of place there
and correctly on the other seven.

**The mapping freezes for the length of a gesture.** The pane's span is half
the display rate, and the display rate steps when the passband's reach
crosses a rung, so a drag across a rung widens or narrows the pane by a
factor of two or more. Left alone, the handle jumps out from under the
pointer at that moment, which is unusable. The pixel-to-hertz mapping is
therefore taken at drag start and held; frames arriving during the drag are
drawn into it by their own axis, so a narrower frame letterboxes and a wider
one is cropped, and neither is stretched. On release the axis eases back to
the live span over about 150 ms, so the change is seen rather than jumped.

WHAT THAT PARAGRAPH USED TO SAY: that the pane's span was the demodulation
rate, which is derived from the passband, "so widening the filter widens the
pane". The demodulation rate still moves that way; the pane no longer
follows it.

**Two shades, not one.** The requested edges are drawn from the client's own
copy of the request and move with the pointer. What the engine granted comes
back a round trip later on `VrxPlacement::grantedLow` and `grantedHigh` and
is drawn in a second, dimmer pair whenever it differs. One shade can say a
filter is 8 kHz wide; two can say it was asked to be 10 and lost the top,
which is the channel clamp finally visible instead of being a bool nobody
reads.

The keyboard equivalent is `[` and `]` to select an edge, `\` for both,
arrows to move the selection, up and down to widen and narrow symmetrically,
Home for the mode's default and Escape to cancel a drag. Shift is a hundred
hertz and control is one. They are the filter display's rows of the key
table under "Keys" above, and that table is where they are changed.

## Zooming the span, and picking a band

The spectrum, the waterfall, the band bar and the ruler draw one view: the
whole capture span, or a part of it. `EngineLink` holds it
(`ui/models/view_link.cpp`) and `ui/models/span_view.h` is the arithmetic,
with cases in `ui/tests/test_span_view.cpp`. `spanLowHz` and `spanHighHz`
stay the capture span, which is what recall, receiver placement and the
retune rules ask about; `viewLowHz`, `viewHighHz` and
`viewFrequencyAtFraction` are what every pixel-to-hertz mapping on the
displays uses, click-to-tune and the detection boxes included.

Picking a band from the band menu or the palette:

- If the band plus 5% each side fits the span, the front end goes to the
  table's landing frequency, moved only as far as keeps the whole band in
  the span, and the view narrows to the band and its margin once the retune
  lands. No DC offset: the tune path never avoided DC.
- If it does not fit, the band's low edge goes 2% of the span in from the
  left and the whole span stays on screen.

A band view lets go, back to the full span, when a retune moves the band
off the span or the receiver is tuned outside it. Zooming, panning or the
plain wheel's tune makes the view the operator's instead: it then stays
until they change it, and rides a retune in span fractions.

Ctrl+wheel over either display zooms about the pointer, Shift+wheel pans a
zoomed view, and the plain wheel still tunes. The keys are in the table
above (`Ctrl+Alt+Up`, `Ctrl+Alt+Down`, `Ctrl+Alt+Left`, `Ctrl+Alt+Right`,
`Ctrl+Home` for the full span), and the spectrum carries `−`, `+` and `full`
beside the ceiling plate. The view is clamped to the span and to at least
32 bins. A change of zoom clears the waterfall's history, the same rule a
change of hertz per pixel has always followed; a pan by whole pixels slides
it.

It is a display zoom. The engine computes the same FFT over the whole span,
and the view draws fewer of its bins across the same columns; past one bin
per column the trace steps rather than gaining detail. At 2.4 MS/s and 65536
bins that is 36.6 Hz per bin, so 40 m on a 1600 px pane is about 6 bins per
column and still above that limit. True extra resolution needs the engine:
a zoom FFT over the view (shift, decimate, transform) as a new spectrum
stage with its own RPC subscription carrying its frequency range, which the
client would draw in place of the span frame's bins while zoomed. That is
core work and is not started.

## The band plan strip

Directly under the ruler, in a row of its own, the band plan's channels as
tokens: "20 m FT8", "APRS", "NOAA weather", each with a tick up to the ruler
at its exact frequency. A click tunes there in the row's mode, and the hover
gives the frequency, the mode and the plan the row was read from. The strip
is as tall as the rows in use, three at most, and has no height with the
strip switched off or no channel in view. The toggle is beside the zoom on
the spectrum; the settings window has it too, with a switch per category.

Only the plan is in it. Until 2026-12-23 these were labels over the trace,
with the names of live detections among them, so every detection was labelled
twice. The plate across the top of the spectrum and the block under it are
what is left, and a click on either does what "The label on the bracket"
says. The "heard now" category went with them; `restore_label_categories`
drops its bit from a stored setting and keeps the rest.

Seven NOAA channels at a wide span are one token, "NOAA weather", until
zooming spreads them. An amateur row never folds into a group: at a span with
no room for all of them FT8 is placed first, then calling, SSTV and APRS
frequencies, then FT4 and WSPR, then the rest. A token with no room leaves a tick with no plate,
and the toggle counts them, "+12". Zooming in finds every one:
`ui/tests/test_live_labels.cpp` holds each amateur row to that at a 5 kHz
view, which is why the table puts at most three rows on one frequency.

The rows are `ui/models/band_plan/amateur.inc`, which lists its sources. For
a sideband mode the frequency is the dial, which is what the plans publish.
`ui/models/live_labels.h` chooses the tokens and `ui/render/label_layout.h`
places them.

## Scroll, and what each axis means

Two gestures, both context sensitive on which display the pointer is over.
The context is the point: one wheel does two different jobs and never has to
be told which, because the operator is already looking at the thing they mean
to change.

### Time runs down: newest at the top

The newest row of the waterfall is at the top edge and the history scrolls
down away from it. SDR#, SDRuno, GQRX, CubicSDR and HDSDR all default to
that, so an operator's eye goes to the top of a waterfall for "now" before
they have read a label, and a display that runs the other way is read
backwards for as long as it takes them to notice.

Written down because this section specified both gestures in detail without
ever saying which way the axis they act on runs, and the first implementation
ran it the other way. `ui/render/waterfall_item.cpp` holds the convention now:
the ring's write cursor decrements, so reading the ring forwards from just
past the cursor is newest to oldest, top to bottom, with no mirror anywhere.

The scrub gesture below inherits this axis. Older rows are the ones below the
bottom edge, so a scrub into the past moves the picture the way scrolling
down a document does, and a scrub back toward now moves it the other way.
Reversing one of the two without the other gives a display that scrolls one
way and scrubs the other, which is the failure this paragraph exists to
prevent.

### A detection means a different thing on each display

The spectrum has no time axis. A detection drawn over it is a frequency
marker and nothing more: this signal, this wide, live or held, with the fade
saying how much evidence the tracker still has for it.

The waterfall has a time axis, so a detection drawn over it is bounded in
both: frequency across, and down, the rows the signal was actually present
in. It scrolls with the history it annotates, so a burst that ended ten
seconds ago keeps its place as it ages and an operator can read off that it
lasted two seconds and started eight seconds ago. A band down the full height
says none of that and hides the history it is pointing at.

Two consequences. The waterfall has to remember which samples each stored row
covers, which is a ring of sample ranges beside the ring of pixels. And the
rectangle's closing edge is the last frame the signal was DETECTED in, never
the last frame the tracker considered: those differ by exactly the hold for a
held track, so closing on the second one would draw every held track as
lasting the length of its own hold.

The fade follows the same split. A held track's rectangle already ends where
the signal stopped, so down there it is drawn solid; fading belongs to the
spectrum marker alone, where it means the tracker has not dropped this track
yet and the signal has stopped.

**A box on the waterfall is history.** The owner asked on 2026-09-23 that a box
drawn on the waterfall be fixed once drawn, and it is: it stays on the rows it
was drawn on and scrolls off with them, where it used to vanish the moment the
detector's hold ran out. `ui/render/box_history.h` keeps each track as
segments of a fixed extent in absolute hertz over a stretch of the sample
clock. A live track grows its newest segment upward; when its measured edges
move by more than two pixels a new segment starts on the next row and the old
one is left as it was, so a drifting track leaves a staircase and nothing
already drawn is redrawn at a newer estimate. Because the segments are in
absolute hertz they slide with the rows on a retune. A segment is forgotten
once it ends before the oldest row the waterfall holds, a new engine or a new
stream clears them with the rows, and cases are in
`ui/tests/test_box_history.cpp`. The spectrum's bracket and its label still
follow the live tracks alone, and only a live track can be clicked, hovered or
labelled on the waterfall: one the detector has let go is nothing to tune to.

### Horizontal scroll tunes

Over the fine-tuning display, it moves the receiver. That is
`VrxParams::center` through `Engine::set_vrx_params`, the path AFT already
uses and the one measured continuous across a change.

Over the wide display, it moves the radio. That is `Source::tune`, and it is
a different kind of operation with three consequences the fine case does not
have.

**Which way.** A wheel rolled away from the operator tunes down and one
rolled towards them tunes up, on the spectrum, the waterfall and the ruler
moving the radio, on the passband pane moving the receiver, and on a
frequency dial's digit. A tilt or a swipe to the left tunes down, towards the
low end drawn on the left. The owner found the opposite backwards on the
RTL-SDR and turned it round on 2026-09-23. The direction is one constant,
`kWheelTuneDirection` in `ui/models/scroll_tune.h`, and every one of those
wheels resolves its angle through `scroll_tune_eighths` beside it, the dial by
way of `dial_wheel` in `ui/models/frequency_dial.h`; until then the dial read
the raw angle in its QML, and would have gone on turning the old way on its
own. `ui/tests/test_scroll_tune.cpp`, `test_receiver_scroll.cpp` and
`test_frequency_dial.cpp` each drive the raw angle through to a frequency.

**Both the surface and the gesture exist now.** `Engine` exposes
`set_source_center`, which tunes the front end and writes the landed centre
back into `EngineInfo::source_center`; `Session.setSourceCenter` carries it
and `Session.sourceCanRetune` says whether the source will take it at all, so
a client can grey the control out rather than discover the refusal by trying.
`ui/models/source_link.cpp` drives all three from the frequency entry, and
since 2026-09-21 the wheel over either span display drives them too.

The shipped numbers, both one line each in `ui/models/scroll_tune.h`: one
twentieth of the span per notch, and one tune per 400 ms. The step is a
fraction of the span rather than a hertz count so that 2.4 MS/s and 20 MS/s
feel the same to the same gesture. The interval is the measured 330 ms of dead
stream plus room for the round trip, the supervisor noticing, and the up-to-four
attempts the backend makes because, with librtlsdr v2.0.2, the first
`rtlsdr_set_center_freq` after a cancel usually failed. The first notch goes out
immediately and coalescing starts behind it, so an isolated scroll has no lag.

Both of those were v2.0.2's. Since 2026-09-23 the engine links the librtlsdr
in `vcpkg-overlays/rtlsdr/`, whose cancel stops in a median 7.7 ms rather than
249.8 ms and whose first control call after it lands 600 times in 600, per
`docs/rtlsdr-provenance.md`. So the dead stream behind a retune is shorter by
about a quarter of a second and the 400 ms has room to come down. Nobody has
re-measured the dead stream through the client yet, and the interval stays
where it is until somebody does.

One compromise worth knowing: each display holds its own accumulator, so moving
the pointer from the spectrum to the waterfall mid-sweep can put two tunes
inside one interval. A shared coalescer belongs on `EngineLink`, because the
settling interval is a property of the radio rather than of a display.

WHAT THIS PARAGRAPH USED TO SAY, the second time. Until the gesture shipped it
was headed "**The Engine surface exists and the gesture does not**" and ended
"What is missing is only the wheel over the wide display, which is a gesture
rather than a surface."

WHAT THIS PARAGRAPH USED TO SAY. Until 2026-09-21 it read "**There is no
Engine surface for it.** `Source::tune` exists; `Engine` does not expose it,
and `EngineInfo::source_center` is a snapshot taken once when the source was
opened", and quoted an `engine.cpp` comment saying that following the tune
was "the change to make then and not now". That change was made in 4463967,
and the comment it quotes no longer exists to be read. Left standing it told
anyone costing out this gesture that the engine work was still ahead of them,
when the only thing left is the gesture itself.

**Every receiver's absolute frequency changes meaning, and the engine handles
it.** The grid is in baseband, so it survives a retune untouched. What moves is
what baseband DC corresponds to, and a receiver left at a fixed baseband offset
drifts in absolute terms, which is not what anybody means by tuning the radio.

`Engine::set_source_center` rebases every receiver's offset to hold the
absolute frequency it was tuned to, and removes one whose centre falls outside
the new span. So this gesture does not have to recompute anything, and must not
try: a client adjusting offsets on top of the engine's would move every
receiver twice.

What the window does have to do is follow the engine in its own copy, and
until 2026-10-02 it did not. It kept the focused receiver's baseband offset
from before the retune, so the span marker and the rack strip read off by the
size of the retune, the passband display drew no filter because its edges
fell outside its own axis, and the next width or mode change would have sent
the stale offset back to the engine. The owner saw it after a 303 kHz retune.
`EngineLink::adopt_source_tuning` in `ui/models/source_link.cpp` now rebuilds
that copy from the receiver's absolute frequency once the granted centre
arrives, and sends nothing, because the engine made the change itself.

WHAT THESE TWO PARAGRAPHS USED TO SAY, and it is now false. They read that "the
receivers should hold their absolute frequencies and have their offsets
recomputed. Any that fall outside the new span have to be parked and said to be
parked", and then "The engine does not do that for you. `Engine::set_source_center`
re-places every receiver with the params it already held, which keeps each one's
baseband offset and so drifts every one of them by the whole retune. That is
the right default for an engine that is not told what the operator meant, and
it makes recomputing the offsets this gesture's work rather than something to
assume has happened."

Two things changed. The engine does it, so it is not this gesture's work. And
an out-of-span receiver is REMOVED rather than parked, which was the owner's
call on 2026-09-21: parked-and-said-to-be-parked is a state an operator then
has to tidy up, and what they asked for was a disappearing receiver.

**A SWEEP WILL DROP RECEIVERS, AND BOTH ENDS NOW SAY SO.** Scrolling far
enough takes the front end past whatever a receiver was tuned to, and that
receiver goes. The window posts `receiverGoneText` from
`ui/models/receiver_gone.h`, naming the frequency it had recorded, and offers
the retune as the cause only when that frequency really is outside the span,
because all it can see is the receiver missing from the inventory. Since
2026-09-23 the wire says it directly: `setSourceCenter` answers with `removed`,
each receiver's id and the frequency it was on, and every audio and decoder
subscription on it gets `ended()` with a reason naming the retune.
`Client::retune_source` reads the list, and the window tunes through it, so
for a receiver the answer names the sentence is the engine's cause rather than
the inferred one: each removal carries `cause` and the engine's `reason`, and
`receiver_retuned_away_sentence` words each cause its own way. A receiver the
engine refused only for its filter shape, which a retune by anything but a
multiple of the channel spacing can do to AM, DSB, the sidebands and CW, is
still inside the span, so "moved off" would be false there; the window says
the new place needs a different filter and offers an "add it back" chip beside
the notice, which puts a receiver on that frequency in the same mode. No other
cause gets the chip, because an add at the same frequency would be refused
again. The inferred sentence is what is left for a receiver that went some
other way, another client's `removeVrx` for one.

WHAT THE LAST SENTENCE OF THAT PARAGRAPH USED TO SAY: "The window still calls
`set_source_center`, which answers with the centre alone, so its sentence is
still the inferred one." The window had already moved to `retune_source`.

WHAT THIS PARAGRAPH USED TO SAY: "The engine is right to remove it and the
client empties its pane, but neither announces it". The window's half was
answered by "Say which receiver went, and refuse to guess why", and the
engine's by the list above.

**A device retune is not free and not instant.** An RTL-SDR takes time to
settle and the sample stream is discontinuous across it. Measured on 2026-09-21
on an R820T: about 330 ms with no samples at all, roughly 790,000 of them at
2.4 MS/s, because `rtlsdr_set_center_freq` fails on a dongle that has been
streaming for more than about half a second and the backend has to stop the
transfers around the tune. docs/rpc.md, under "The front end can be pointed
somewhere else", has the measurement and the boundary. A mouse wheel emits
events far faster than a tuner can follow, so the wide-scroll path has to
coalesce: accumulate the wheel delta, issue one tune per settling interval,
and let the picture step while it happens rather than queueing a hundred
retunes. The fine case needs none of that, which is the other reason the two
gestures are not the same operation wearing different hats.

**The waterfall's history slides with a retune.** Since 2026-09-23 the span
waterfall keeps its rows in absolute hertz the way the passband waterfall
does: a granted retune moves every stored row sideways by the whole pixels
the span moved, through the same `ui/render/history_shift.h`, and the columns
that slide in from outside the old span are the bottom of the colour map. A
tune a whole span or more away blanks the pixels and keeps the rows' sample
ranges, so the detection boxes below still know their times. The owner saw the
history wiped at every tune before this: a retune reaches the waterfall on the
same signal a new engine does, and the waterfall took it for one. It now tells
the two apart by the source epoch. A spectrum frame carries no centre on the
wire, so a frame made before a tune and delivered after the granted centre
arrives is drawn one tune out of place; the device streams nothing across the
tune, so that is a few rows at most.

WHAT THE SENTENCE BEFORE THIS USED TO SAY: "issue one tune per settling
interval, and let the waterfall smear while it happens rather than queueing a
hundred retunes."

### Vertical scroll scrubs, and it should sound like tape

Over the wide waterfall, on a recording rather than a live radio, vertical
scroll moves through the capture. Scrubbing that pitches the audio the way
dragging a tape reel does is the right behaviour.

The arithmetic works. With `Fs` the source rate, `Fc` the channel rate, `Fd`
the demodulation rate and `Fa` the 48 kHz the sound card wants: replay at `k`
times realtime and the source delivers `k*Fc` channel samples per wall
second, so the fine stage emits `k*Fd` audio samples per wall second against
a card that consumes `Fa`. Those balance when

    Fd = Fa / k

and playing an `Fd`-sampled stream out at `Fa` multiplies every frequency by
`Fa/Fd = k` and divides every duration by `k`. That is exactly tape, and the
relation was checked rather than asserted.

**The route through `Fd` does not exist, and this document said so before it
proposed it.** `plan_vrx` sets `demod_rate = decimation * audio_rate` with
the decimation at least one, so `Fd` is always an integer multiple of `Fa`
and never below it; `design_audio_taps` refuses the other case outright, as
"an interpolation rather than a decimation". So `Fd = Fa/k` has a solution
only at `k = 1/n`. Every `k` above one, which is the fast half of the gesture
and the half the worked example above uses, is unreachable by construction.
The section on the fine-tuning display states the same rounding rule a page
earlier, which is where the contradiction should have been caught.

Three further things sat under that. The first two still do, and they close
the route:

**`Fd` is not a knob.** Nothing in `VrxParams` sets it. It is derived from
the mode, the bandwidth and the CW pitch through `minimum_demod_rate`. The
only nearby input is `VrxParams::audio_rate`, which also becomes the plan's
output rate and therefore the rate the sound card is opened at, which defeats
the purpose.

**Even the reachable slow direction breaks on the common case.** At
`k = 0.25`, `Fd` would be 192 kHz, which is a legal multiple of `Fa`. But
`Fd` cannot exceed `Fc`: the fine filter's stopband edge clamps to `Fc/2` and
the resampler's whole step goes to zero. A 20 MS/s capture on a 64-channel
grid has `Fc = 625 kHz` and fits; a 2.4 MS/s dongle capture on the same grid
has `Fc = 75 kHz` and does not. Slow scrub would fail first on exactly the
recordings anybody actually has.

**`pace` is live now, and only upwards of zero.** `Engine::set_source_pace`
and `Session.setSourcePace` change a file's pace while it plays; the file
source holds it in an atomic, reads it once a block, and restarts its
stopwatch at a change, which is the behaviour a scrub wants too.

WHAT THIS PARAGRAPH USED TO SAY, before 2026-09-23: "**`pace` is not live
either.** `EngineConfig` is consumed at `Engine::create`, and the file
source's copy is a plain non-atomic double written once in `start()` and read
on the delivery thread. Changing `k` today means stopping and restarting the
source."

And a fourth, which is about the gesture rather than the plumbing: **`pace`
is validated non-negative everywhere**, so a backwards scrub, the single most
characteristic thing dragging a tape reel does, is not expressible anywhere
in the stack.

### So the varispeed goes in the monitor

Not in the DSP. The monitor backend reads the audio ring at `k` samples per
sample it delivers, and nothing upstream changes: the recording path stays
bit-correct, no plan is rebuilt, `Fd` never moves, and `k` above one and
below one are equally reachable. Rough resampling, which for a scrub is the
point, since the artefacts are indistinguishable from the effect being asked
for. It also keeps a user-interface convenience out of the sample path, which
`docs/conventions.md` has a rule about.

`AudioTap` supports it: `read`, `read_or_fill`, `readable_frames` and
`trim_to_frames`, all non-allocating and single-reader, and `read_or_fill`
already turns a shortfall into counted silence, so a starved varispeed read
degrades the way the rest of the monitor does. The device period does not
move, because the WASAPI backend opened with `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM`
and only the tap-side read count changes.

Three specifics that have to be got right:

- **`read` consumes and there is no peek.** The backend owns a carry buffer
  and a fractional phase across callbacks, or every period boundary is a
  click.
- **The render thread must not allocate.** The scratch input buffer is sized
  at `open()` from the largest `k` that will ever be asked for, so the scrub
  range is capped up front rather than discovered at the first fast drag.
- **`trim_to_frames` runs immediately before the read.** At `k` above one the
  250 ms default backlog cap discards exactly the samples the varispeed read
  is about to want. The cap has to scale with `k` or be suspended while
  scrubbing.

### What the gesture needs that does not exist

The scrub position itself is `Source::seek`, which is available where it is
needed: the file and synthetic sources both implement it, both defer to a
block boundary rather than tearing a block, and the file source resets its
pacing origin afterwards, which is the behaviour a scrub wants. A Paced
source refuses with a message naming the capability rather than the symptom,
so "live sources do not scrub" is already true and already well worded.

What is missing is the way through. `Engine` takes ownership of the source at
`open_source` and exposes only its capabilities and its stats: there is no
`seek` and no accessor that would let a caller reach past it. A tune arrived
as `set_source_center` and a live pace as `set_source_pace`, so horizontal
scroll, which tunes, has its surface, and vertical scroll, which scrubs, still
needs the seek.

WHAT THIS PARAGRAPH USED TO SAY: "there is no `seek`, no `tune`, no live
`pace`, and no accessor that would let a caller reach past it. Horizontal
scroll over the wide display needs one new surface and vertical scroll needs
two more."

## AFT

Automatic frequency tracking, as an option and off by default. It follows a
drifting carrier by nudging the receiver's centre so the signal stays where
the filter is.

It rides the retune path that already exists. A small frequency move is a push
constant and a new tap table, taken in place by the stage with no gap in the
audio; that is measured, not assumed, in the engine suite's retune case.

Two limits on that, because the measured case was a 300 Hz nudge and AFT will
not always be nudging. A move that crosses a coarse channel boundary changes
the channel the receiver reads and the whole residual with it, which is a
different tap table rather than a shifted one, so a track sitting near a
boundary needs hysteresis or it will flip channels on measurement noise. And
`retune()` refuses any change that alters the plan's derived shape, which a
frequency move can do at a channel edge, because `max_channel_bandwidth` is
`Fc - 2*|residual|` and a wide receiver's bandwidth clamps differently as the
residual grows. Neither bites a narrow receiver drifting slowly, which is the
case AFT is for.

Two properties it must have, because without them it is worse than nothing:

**A deadband.** A loop with no deadband hunts, and a receiver that walks
around its own signal while the operator is trying to tune it is infuriating
in a way that is hard to diagnose from a bug report.

**A rate limit, and it yields to the operator.** Drift is slow. Anything fast
is either a second signal or the operator turning the dial, and in both cases
the correct response is to stop tracking rather than to chase. Manual tuning
always wins; AFT resumes from wherever it was left.

### What counts as a signal on the flat pane

`ui/models/aft.h` carries the derivation; this is the result. Until the
display tap, the no-signal hold compared the loudest bin in the filter
against the frame's smoothed 5th percentile, at 10 dB for any signal and 15
dB for CW key-down. That percentile sat in the filter's stopband, so noise
inside the filter read about 85 dB above it and the hold could never trigger.
On the flat pane the same constants still pass noise: a frame is one windowed
transform, a noise bin's power is exponentially distributed with its 5th
percentile 12.90 dB under its mean, and the loudest of the 164 bins in a
6 kHz filter at 36.6 Hz sits about 7.5 dB over the mean, so noise alone read
about 20 dB "above the floor".

Three things replaced the two constants.

- **The noise reference is the mean**, each frame's raw 5th percentile plus
  12.90 dB, averaged over half a second. One frame's percentile of 512 bins
  scatters by about 0.86 dB, which would let noise through the gate in about
  18% of frames instead of the 5% it is sized for.
- **The per-frame gate is sized by the filter**: the level the loudest of N
  noise bins passes in one frame in twenty, 10 log10(ln(N / 0.05)) dB over the
  mean, which is 8.1 dB for 30 bins, 9.1 dB for 164 and 9.7 dB for 600.
- **Nothing is acted on until it is confirmed** across four distinct analysis
  windows. A peak must reappear within two bins of itself; a centroid must
  keep clearing the gate with no more than two frames missing, through its
  two-second average as well. One frame outside the jump allowance is an
  outlier, not acted on and not announced; two in a row are a jump.

The NFM and WFM centroid is taken over the occupied band only: the run of
bins over the threshold that contains the loudest, bridging gaps of four
bins, with the threshold at 12 dB under the loudest or 6 dB over the noise,
whichever is higher. Weighing every bin in the filter within 12 dB of the
loudest, as it did, pulled the centroid 167 Hz towards a second, weaker band
in the same filter in the case `ui/tests/test_aft.cpp` holds.

Measured in that file on synthetic flat-pane frames, 512 bins at 36.62 Hz and
a 6 kHz filter: two minutes of noise alone moved the receiver zero times on
each of the peak, keyed and centroid rules across twelve seeds, and a carrier
whose peak bin is 10 dB over the noise, 400 Hz off, was followed on both peak
rules and all twelve seeds in exactly four moves, the last of them 1.67 to
1.86 seconds in, ending 0.0 to 9.9 Hz from the carrier. The committed cases
run four of the seeds.

### What AFT should actually aim at

Not a peak, and not a centroid. Both are statistics of the instantaneous
spectrum, and for most modes neither one sits where the receiver wants to be.

RTTY is the clear case. It is two tones, mark and space, typically 170 Hz
apart, and which one is radiating depends on the character being sent. A peak
tracker follows whichever is loudest, so it sits on mark through an idle and
then jumps back and forth through traffic. A centroid tracker lands between
them and wobbles with the mark-to-space ratio, which is a property of the text
rather than of the tuning. The place the demodulator wants is the midpoint,
and the midpoint is not where the energy is. It is derived: either tone plus
or minus half the shift.

Single sideband is worse and quieter about it. There is no carrier at all, and
the energy centroid sits roughly half a bandwidth from the suppressed carrier
the receiver is trying to hold, wandering with whatever the speaker is saying.
RTTY dances in place; SSB walks off.

So the target is the LOGICAL centre of the signal, and that is a property of
the modulation rather than of the frame. Each mode carries its own rule for
deriving it:

| Mode | Where the logical centre is |
| --- | --- |
| AM | The carrier. A peak is correct here, which is why peak-tracking looks fine until it is tried on anything else |
| CW | The carrier, but keyed, so track only through key-down and hold through the gaps |
| NFM, WFM | The centre of the deviation swing, which is a long average rather than any one frame |
| USB, LSB | The suppressed carrier, which since the passband became two edges IS `VrxParams::center` by definition. Read, not derived, and never taken from the energy |
| RTTY and FSK | The midpoint of the tones, derived from one tone and the known shift |
| PSK | The centre, which for these is where the energy already is |

## Auto filter

The owner's request of 2026-09-23: when a receiver is tuned onto a signal,
fit its passband to that signal instead of leaving the edges to be dragged.
It is a tick box beside AFT in the receiver window, off by default and not
remembered across a restart, with a chip in AFT's style saying what the last
fit did. `ui/models/auto_filter.h` holds the rules and their cases are in
`ui/tests/test_auto_filter.cpp`; `ui/models/auto_filter_link.cpp` is when
it runs.

**Once, on a tune.** A fit is armed by a click on a detection while the box is
ticked, by ticking the box, and, since 2026-09-23, by a click on a detection
whose label sets the receiver, ticked or not: the owner asked that a label set
the receiver, and this fit is the filter half of that. See "The label on the
bracket" below. Nothing else arms one. A filter that refitted itself on every
retune would be a second pair of hands on the handles. Tuning by hand, the
wheel, a change of mode or a removed receiver drop a fit that is still
measuring and clear the chip.

WHAT THE FIRST SENTENCE USED TO SAY: "A fit is armed by a click on a detection
and by ticking the box, and by nothing else."

**Never against the operator.** A fit that comes due while an edge or the
band is under the pointer is dropped, and so is one still measuring when the
operator touches the filter by any route. The drag wins and the fit is not
held over to land after it.

**From the pane, which is why it could not exist before the display tap.**
The pane is the air around the receiver with none of its filter in it, so an
occupied band can be read off it. One frame is too noisy for that, so the
frames are averaged as power over at least 0.4 s and four distinct analysis
windows, starting only once the engine's status confirms the receiver is
where the client put it; a bin is occupied when the average stands 6 dB over
the noise mean, which is each frame's 5th percentile plus 12.90 dB as AFT
reads it. The detection's occupied width, when the tune came from a
detection, widens a fit and never narrows one.

| Mode | Fit |
| --- | --- |
| AM | Symmetric about the carrier, out to the outermost pair of lines mirrored either side of it, chained outward from the carrier across gaps of up to 4 kHz, plus two bins |
| USB, LSB | From the suppressed carrier, the receiver's centre, to the far edge of the occupied band on whichever side holds more occupied power by 3 dB. Neither side ahead is no change |
| CW, and sideband signals under 500 Hz | A window on the tone: its occupied run down to 20 dB under its peak, plus a bin, at least 100 Hz |
| NFM, WFM, DSB | Symmetric about the centre, out to the occupied band's further edge plus two bins, or the detection's width if wider |
| raw | Nothing |

Mirrored lines rather than the loudest nearby, because a neighbour sits on
one side and a station's sidebands on both. The side of an SSB fit comes from
the energy and not from the mode's name, because on this engine the edges are
the sideband: a USB receiver on a signal below its centre is fitted below it.

**What it does not use.** `core/detect/groups.h` follows the lines one
emitter puts on the spectrum as a set, which is what "out to the outer
sideband lines" wants. None of it reaches the client: `rpc::Detection`
carries no group and nothing in `core/rpc` reads that header. So the AM rule
finds its lines on the pane.

**Clamped and shown.** Every fit is clamped to the channel's edge limit and
the minimum width, and is not made until the engine has stated the limit and
the receiver's edges. The edges are written into the request without marking
them as the operator's, so a later change of mode still takes that mode's
default. The pane eases its rules from the old edges to the fitted ones over
150 ms, holds them in the active colour to 700 ms, and arms the same span
ease a drag's release gets, since a fit can cross a rung.

**Measured on the synthetic scene** `synthetic:wideband?rate=2400000&center=100000000&emitters=10&modes=am,nfm&span_low=-100000&span_high=100000&snr_min=20&snr_max=35&seed=3`
on 2026-09-23. The AM station at 99.9922 MHz, whose generator records a
5 kHz band from a 2.5 kHz tone, was fitted to ±2.86 kHz, taking both lines
and leaving the NFM neighbour whose upper edge is 3.8 kHz below the carrier
outside. The NFM station at 99.9090 MHz, recorded as 10.8 kHz wide, was
fitted from the 16 kHz default to ±6.59 kHz. The first run of the AM case
bridged only 1.5 kHz between line pairs and fitted the carrier alone, 0.73
kHz wide; the 4 kHz bridge is the correction.

## The label on the bracket

The owner's request of 2026-09-23: the pink bracket shows what the signal is
and a click sets the receiver from it. The engine names the signal, in
`Detection.label`, and `docs/detection.md`, "The label on the wire", says how.
This is the client's half, and `ui/models/label_tune.h` holds all of it with
its cases in `ui/tests/test_label_tune.cpp`.

**On the bracket.** A labelled plate is the name alone: `P25`, `NFM`,
`BPSK`. Plates that would collide are dropped, the weaker signal's first, and
on the labelled scene at 1280 pixels plates carrying the name and the
frequency showed seven of eleven labels where the names alone show one for
every emitter; the frequency is on the ruler under the bracket and in the
hover card. The weaker-first rule is what puts AM on an AM station, whose
carrier outranks its two sideband tracks. An
unlabelled plate reads as it did, the frequency and the SNR. Every plate is
set in the theme's monospace at its small size.

**In the hover card.** A first line with what the bracket has no room for:
the frequency and the SNR, the kind, the confidence, the symbol rate where one
was measured, and whether
the label sets the receiver. An unlabelled track says which of two things it
is, "not identified yet" or "probed 2 times, nothing identified".

**On a click.** The label chooses the mode where the width rule used to, on
the same condition, so a mode the operator named on the receiver still wins. A
protocol sets its decoder's mode and attaches that decoder with the decode
switch on: P25 and M17 to p25p1, D-STAR, TETRA and DMR to their own, POCSAG and
AX.25 to nfm, RTTY, SITOR-B and PSK31 to usb, CW to cw. An analogue label sets
its own mode and attaches nothing. A digital family with no protocol sets usb
when it is 3 kHz wide or less and otherwise leaves the width rule to choose.
The filter is one auto filter fit, ticked or not. A label that is unknown or
may not drive changes nothing about a click.

**What it cannot do yet.** Label USB or LSB, which the engine cannot tell
apart; fit a filter when the receiver window's pane is not open, because the
fit reads the pane.

WHAT THE LIST USED TO SAY after "apart": "attach a DMR decoder, which does
not exist yet". It landed the same day, and a DMR label sets the dmr mode and
attaches the dmr decoder.

## Decoding

The decode section sits under RDS in the receiver window and puts
`Session.subscribeDecoded` in front of the operator for the focused receiver.
`ui/models/decoded_log.h` holds the rules, with cases in
`ui/tests/test_decoded_log.cpp`; `ui/models/decoded_link.cpp` is the wire half
and `ui/qml/DecodePane.qml` the layout.

**The menu is the engine's own list**, cut to the decoders whose
`DecoderInfo::modes` include the receiver's mode, in the engine's order, with
auto first wherever it would attach anything. A decoder added to the engine
appears without the client knowing its name. The switch and the menu are
absent where nothing reads the mode, which is am, dsb and wfm, and sam since
it arrived on 2026-09-23; wfm keeps its RDS section. The log is shown under any
receiver while it holds lines, since 2026-10-03, because transcripts land in
it and an am or wfm receiver can be transcribed; see "Speech to text" below.

WHAT THIS PARAGRAPH USED TO SAY: "The section is absent where nothing reads the
mode". True until speech to text gave the log lines on receivers no decoder
reads.

| Receiver | Offered |
| --- | --- |
| usb, lsb | auto, rtty, sitor_b, navtex, psk31, psk63, qpsk31, cw |
| nfm | auto, ax25, pocsag, ais, dsc |
| cw | auto, cw |
| p25p1 | auto, p25p1, m17 |
| dstar | auto, dstar |
| tetra | auto, tetra |
| dmr | auto, dmr |
| raw | p25p1, dstar, tetra, dmr, m17 |

Read off `core/rpc/decoders.h`'s registry on 2026-10-03. WHAT THE TABLE USED TO
SAY, from 2026-09-23: an nfm row of "auto, ax25, pocsag" and a raw row of
"p25p1, dstar, tetra, m17", with no row for the four digital voice modes. DMR
reached the wire the same day, in "Serve DMR bursts over the wire as decoded
messages", and AIS and DSC that night, in "Serve AIS and DSC as decoded
messages over the wire". The window was never told: the menu is the engine's
list, so it offered them as they arrived.

**Auto is the window's and means what `revenant-cli --decode auto` means**:
the decoder named after the mode where there is one, and otherwise every audio
decoder that reads the mode. The wire has no auto. Its empty name is the first
half alone and is refused on a usb or nfm receiver, so the window resolves auto
to names and subscribes each. A raw tap gets no auto, as the CLI's does not:
five decoders read one and nothing in the samples says which protocol is
there. WHAT THAT SENTENCE USED TO SAY: "A raw tap gets no auto, as the CLI's
does not: four decoders read one and nothing in the samples says which
protocol is there." DMR is the fifth.
Auto on a sideband receiver runs seven decoders at once, and a start-stop or
PSK decoder listening to a signal that is not its own prints framing noise, so
a decoder picked by name is the quieter log whenever the mode is known.

**It follows the focused receiver**, reconciled on every supervisor pass the
way the audio is, so a retune, a mode change, a clear and a reconnect are one
path. Subscriptions are cancelled before the window removes a receiver, so an
`ended()` is only ever about a removal somebody else made. A refused
subscription is a chip carrying the engine's sentence; a stream the engine
ended is a chip too, and that receiver is not asked again until the pane holds
a different one or the switch goes round.

**The log.** Newest at the bottom, following the newest line unless the
operator has scrolled up, with a "newest" button while they have. Each line is
a time, the decoder and the text line, in Cascadia Mono with fixed-width
columns. The time is where the message ended in the receiver's own stream,
`end_sample / sample_rate` as hh:mm:ss.t: nothing on the wire anchors a
sample index to a wall clock, so this is the same reading for a live radio and
a replayed capture, and the wall clock the line reached the window at is in
its expansion, named as an arrival. A click opens a line's fields: its kind,
receiver, sample span, sequence and arrival, then every field the decoder
sent, with the P25 identifiers in hexadecimal as the line above writes them.
An encrypted P25 header is a dim chip, "encrypted: talkgroup N", and never an
error. The log keeps 2000 lines; a chip counts what the cap let go and what
the engine's 256-message queue lost, and its sentence names the two apart.
Copy acts on a line, with its fields, or on the whole log, and clear empties
it. A change of receiver does not: what was decoded stays decoded.

**Driven with nobody at the mouse.** `revenant-ui --receiver FREQ:MODE
--decode NAME` opens a receiver and attaches a decoder once a source reaches
the frequency, and `--grab-receivers FILE` pops the receivers out and writes
the receiver window to a PNG as a `--smoke-seconds` run ends, on the offscreen
platform; `--grab-main FILE` without it photographs them docked. Measured on
2026-09-23 against revenant-engine on the 30 dB captures
`tests/rpc/test_rpc_decode_audio.cpp` writes, each behind 4 s of silence and
played at `--pace 1` through a 4-channel grid at 288000 S/s: rtty on a usb
receiver logged "CQ DE N0CALL" and "RYRY 0123456789 73", then four lines of
framing noise from the capture's noise tail; psk31 on a usb receiver logged
"CQ DE N0CALL" and "TEST 73" after one two-character line of noise; auto on an
nfm receiver attached ax25 and pocsag and logged all four POCSAG pages, the
512 bit/s one among them, and all four AX.25 frames with the APRS position,
status and message. p25p1 on a raw receiver at the channel centre, fed
`siggen dv --mode p25p1 --rate 288000` twice clear on talkgroup 1201 and twice
with `--algid 132` on talkgroup 2402, logged every header: the clear ones as
lines, the encrypted ones as lines behind an "encrypted: talkgroup 2402" chip.

## Speech to text

Since 2026-10-03 the engine can transcribe what its receivers hear, and the
window puts the text on the span waterfall beside the transmission it came
from and in the decode log. The engine half, what is transcribed and how
utterances are cut, is in `docs/rpc.md`, "Speech to text".
`ui/models/transcription.h` holds the window's rules, with cases in
`ui/tests/test_transcription.cpp`; `ui/models/transcribe_link.cpp` is the wire
half; `ui/render/caption_layout.h` places the captions, with cases in
`ui/tests/test_caption_layout.cpp`.

**The switch.** "speech" in the top bar, beside the receivers button because
it acts on every receiver, and `Ctrl+Shift+T`. It is the engine's one switch,
shared by every session, so it is drawn from what the engine reports and
another session turning it on shows as on here. It is independent of the
rack's "auto DV" and "auto voice", which only open receivers. The window remembers the
operator's last setting, `speech/transcribe` in `ui/models/settings.h`, and
sends it again on every connection, the detection threshold's arrangement,
since a restarted engine comes up with it off. It is written only when the
operator moves it, and a window that has never been told anything sends
nothing, so it does not undo another session's switch. Against an engine that
does not transcribe the switch is greyed, with the engine's reason on hover,
rather than hidden.

**The chip beside it** says what the engine is doing in a word or two, with the
sentence on hover, and nothing while there is nothing to say: "model 42%"
while the model downloads, a floored percentage so 100% is only said of a
finished download; "checking model" while it is verified; "loading model";
"model failed" in the engine's own words, with the retry, which is turning the
switch off and on; "ready"; and "N queued" in place of "ready" whenever
utterances are waiting, because a number that climbs is a recogniser falling
behind the band. The hover over "ready" carries the device, the receivers
being transcribed, and the counters named apart: transcribed, dropped because
the queue was full, and heard and judged not to be speech.

**Per receiver.** "speech [auto|on|off]" in the receiver detail pane. Auto
follows the engine's rule, every mode that makes speech except wfm; on takes
the receiver in whatever its mode, which is how a wfm talk station is chosen;
off leaves it out. A note beside it explains the state in words, "waiting for
speech", "auto leaves wfm out", "no speech on cw", and the engine's own flag
outranks the rule: a receiver it reports as transcribing reads "transcribing"
whatever the rule would have said. A strip in the rack whose receiver is being
transcribed shows "STT" in the receiver's colour, and nothing otherwise.
Choices are reconciled rather than commanded, kept against the rack entry and
sent only where they differ from what this connection already sent, so a
receiver rebuilt under a new id gets its choice again and auto is never sent
to a receiver nobody chose for.

**Captions.** The owner's design of 2026-10-03. A caption is pinned to the
rows of the span waterfall where its utterance ended, beside the receiver's
passband, right of it where it fits and left where it does not, with a short
leader to it in the receiver's colour. It scrolls down with the rows, so it
stays next to the time the speech was on the air. At the bottom edge it does
not scroll off: it holds there and fades out over the same length of time it
took to cross the waterfall. Captions that would overlap stack rather than
being dropped, and those crowding the hold stack upward from the bottom edge,
oldest lowest. The owner first asked for half-speed scrolling and chose this
instead, because text that moves at half the rows' speed is no longer beside
the time it describes.

The placement is by samples, not by seconds. A transcript carries its
utterance in the engine's source sample index, the waterfall keeps the sample
range of every row it holds, and the caption goes on the row holding the
utterance's last sample. A nominal row rate would drift, because the engine
paces rows at its own setting, a fast source makes one per block, and the
client's hand-off drops rows when the GUI thread is late. The crossing time is
the history's own span in samples at the moment the caption reaches the hold.
For scale: a 2.4 MS/s dongle makes a row per 65536-sample block, 36.6 rows a
second, so a docked waterfall 240 rows tall is crossed in about 6.5 s and a
caption then fades for another 6.5 s. A retune moves nothing: a caption keeps
the passband its receiver had when it heard the speech, in absolute hertz,
and one whose passband the span no longer reaches is held inside the nearer
edge with no leader rather than dropped.

A caption is at most forty columns and three lines of Cascadia Mono, cut with
an ellipsis; the window keeps 64 at once and lets the oldest go past that. A
transcript the recogniser doubted, confidence under 0.5, is drawn dimmer.
Hovering a caption opens a card in the waterfall's top right corner with the
receiver, its mode and frequency, the call's talkgroup and source where the
protocol gave them, the whole text, the confidence and how long after the
speech the text was ready.

**In the decode log.** Every transcript is a line with decoder "speech",
under whichever receiver it came from, and the log is shown under any
receiver while it holds lines, since an am or wfm receiver can be transcribed
though no decoder reads it. The time column is the receiver's own stream, as
for every other line; the expansion carries the passband, both sample spans,
the confidence, the no-speech probability, the latency, the sequence and the
call's fields. A doubtful line is dim and carries an "unsure" chip.

**Testing it without an engine that transcribes.** `revenant-ui
--fake-transcripts`, or `REVENANT_UI_FAKE_TRANSCRIPTS=1` for a run
`scripts/frame-budget.ps1` starts with its own arguments, feeds a made-up
transcript every 3.5 s through the path a real one takes: 2.5 s long, ended
1.5 s before the newest row, beside a receiver in the rack. Every one says it
is a test caption. It is for looking at and timing the captions, the card and
the log lines, and nothing else.

## Identification, and why AFT does not have to wait for it

The rule above needs to know what the signal is, and most of the time the
operator has already said, by choosing a demodulator. That is the cheap half
of the problem and it needs no classifier.

It does need something that does not exist yet, and the RTTY example is
exactly where it shows. `Demod` has thirteen modes, the eight demodulators
`Raw, Am, Nfm, Wfm, Usb, Lsb, Dsb, Cw`, the four digital voice taps
`P25p1, Dstar, Tetra, Dmr` appended after them, and `Sam` after those; there
is no RTTY in it, and
`VrxParams` carries no shift field, only `cw_pitch`. The RTTY decoder reads a
usb or lsb receiver's audio, and the receiver itself still does not know it is
carrying RTTY. So "the operator selected RTTY with a 170 Hz shift" is not a state
this engine can currently be in. The centre rule for the modes that do exist
follows from `VrxParams` today; the modes the table below names as the
interesting cases need the enumeration and the parameters to grow first. That
is a small change and it is not a free one, because `Demod` is a frozen
contract and its value is the demodulator kernel's specialization constant.

WHAT THE FIRST SENTENCE OF THIS PARAGRAPH USED TO SAY: "`Demod` is `Raw, Am,
Nfm, Wfm, Usb, Lsb, Dsb, Cw`;". That was the enumeration when it was written,
and `P25p1`, `Dstar` and `Tetra` were appended to it since. AND WHAT IT SAID
AFTER THAT: "`Demod` has eleven modes, the eight demodulators ... and the three
digital voice taps `P25p1, Dstar, Tetra` appended after them". `Dmr` and `Sam`
arrived on 2026-09-23, in "Append a dmr demodulator that hands DMR its fine
stage" and "Recover the DSB carrier and add synchronous AM".

Classification is for the unattended case: a scan, a wideband survey, a
receiver parked on something the operator has not named. `core/detect/` holds
the wideband detector, which finds and tracks what is transmitting across the
span from the spectrum frames, the first identification tier in
`core/detect/shape.h`, and the second in `core/detect/tier_two.h`, which
places `core/engine/probe.h`'s probe receivers on tracks and hands what
`core/characterise` makes of them back to the detector. `docs/detection.md` is
the design. WHAT THE SENTENCE BEFORE THIS USED TO SAY: "`core/detect/` is
reserved for it and nothing is written there yet."

The useful property, and the reason this is not a dependency to be afraid of,
is that **a classification result is stable**. A transmission does not change
modulation halfway through. So the loop does not need realtime identification,
only eventual identification that sticks: spend a second or two deciding it is
RTTY and then track correctly for as long as the signal lasts. Classification
latency does not bound AFT quality, which decouples a hard problem from a loop
that has to run smoothly.

What AFT does need is a defined answer for "not identified yet, and nobody
told me". That answer is to hold still. An AFT that guesses a centre rule from
an unidentified signal is the dancing behaviour with extra steps.

## Frame budget

M2's exit criterion is that "the render pipeline hits its frame budget with
the full target load", with the spectrum and waterfall locked to monitor
refresh, and "if monitor-refresh rendering is not achievable here, the
architecture needs rethinking before more is built on it." This section is
what measures it, how, and what the first measurement found.

### What is measured

`revenant-ui --frame-stats FILE` writes JSON to FILE on the way out and one
line to stderr. `ui/models/frame_stats.h` holds the arithmetic, with cases in
`ui/tests/test_frame_stats.cpp`; `ui/render/frame_probe.cpp` reads the
timestamps off each `QQuickWindow`. Without the flag nothing is constructed,
and the hooks in the display items are a relaxed atomic load and a branch.

- **The budget** is one refresh period of the screen the main window is on,
  1000 / `QScreen::refreshRate()` ms.
- **Frame interval**, per window, from one `frameSwapped` to the next. An
  interval over 1.5 periods missed at least one refresh and is counted over
  budget; under vsync intervals land on whole periods plus jitter, and 1.5 is
  the line between the two. The budget is **met** when at most one interval
  in a hundred is over it, which is the same as a p99 under 1.5 periods.
- **Where an interval went**: `sync` (beforeSynchronizing to
  afterSynchronizing, the items' `updatePaintNode`), `render` (recording the
  render pass), `gpu` (Qt's `lastCompletedGpuTime`, with timestamps switched
  on through `QSG_RHI_PROFILE`), and three waits: `request` from the last swap
  to `beforeFrameBegin`, the render thread waiting to be asked for a frame;
  `begin`, from there to the sync, which is `QRhi::beginFrame` and where the
  swap chain waits for the display; and `present`, from the end of recording
  to the swap. Each is also summarised over the missed intervals alone, which
  is what says where a late frame was late.
- **Per item**, for the spectrum, the waterfall, the passband display and the
  passband waterfall: the cost of taking a frame from the engine on the GUI
  thread and of the sync on the render thread, and how many taken frames were
  drawn and how many were replaced by a newer one first. The ruler is QML, so
  what is timed for it is its tick plan, which runs on a retune or a resize
  and not per frame.
- **Engine frames**: received by the client, dropped by the engine, replaced
  in the client's latest-wins slot, and handed to the display, all differenced
  across the measured window.

Mean, p50, p95, p99 and max for every series. Percentiles are nearest rank,
so each one is a frame that happened. The first three seconds after the first
engine frame are thrown away as warm-up.

### Full target load

The handoff's M1 exit load was fifty receivers on one 20 MS/s grid, which the
engine runs at 3.28 times realtime (`docs/fft.md`). The client held eight when
this load was set, and draws one passband display, the focused receiver's, so
the load on the client is:

- a 20 MS/s grid, 64 channels, 65536 spectrum bins a frame and 65536-sample
  blocks, about 305 frames a second offered and every one asked for;
- eight receivers in the rack in five modes, the first focused, with the
  passband display and passband waterfall live in the receiver window;
- the detector running and its tracks drawn on both span displays;
- the main window maximised and the receiver window open.

WHAT THE SENTENCE BEFORE THE LIST USED TO SAY: "The client holds eight and
draws one passband display". It holds 64 since 2026-10-02. The load stays at
eight receivers, which is what M2 was measured and closed on, and
`scripts/frame-budget.ps1` still opens eight; no run at 64 is recorded here.

The scene has two emitters. The synthetic source renders on one CPU thread and
measured 1.42x realtime unthrottled with none, 1.08x with two, 0.96x with four,
0.36x with eight and 0.02x with sixty-four; a source below realtime offers
fewer frames than the screen refreshes and the interval is then the source's.
The client's work per frame does not depend on the emitter count, only the
number of detection boxes does, and the runs below had two tracks.

One command runs it, from the repository root, with the engine built by
`.\scripts\build.ps1 -Preset ci -NoTest` and the client from `ui\`:

```
.\scripts\frame-budget.ps1 -Seconds 60 -Visible
```

It refuses to start while a CI run is in progress or, since 2026-09-27, queued
for a runner, binds the engine to an
ephemeral loopback port with a token file of its own, runs the client as a
smoke run (no sound card, no settings written) that exits on its own, and
stops the engine. Without `-Visible` it runs offscreen. `-NoReceiverWindow`
leaves the receiver window closed, which is a control and not the load.
`-Phone` also runs `revenant-webgate` against the same engine with a simulated
phone connected (`-PhonePort`, default 27700). Since the single-user lease
(2026-11-03) the simulated phone holds the engine and the client draws no
frames, so `-Phone` no longer measures the client under phone load.

Since the receivers dock in the main window by default, 2026-09-23, the
script's full load pops them out with `--grab-receivers`, so it measures what
it always measured, and `-NoReceiverWindow` now leaves them docked: one window,
but one that draws the fine-tuning display and its waterfall as well as the
span. Every figure below predates that and was taken with the receivers either
in their window or not shown at all. The docked arrangement has not been
through the frame budget yet.

**The windows have to be in front.** A window the script starts opens behind
whatever is in front, and a window DWM is not composing is paced by nothing:
its swap chain never waits, and Windows 11 serves an occluded process's timers
at the 15.6 ms tick. A one-rectangle Qt Quick window measured 64.0 frames a
second behind two maximised windows and 119.3 kept on top, and the client came
out at 64 a second under both builds. `-OnTop` passes `--on-top`, which keeps
both windows above every other window for the run. That covers the screen, so
it is for a machine nobody is using or a slot agreed with whoever is; the
script warns when the median interval says the display was not pacing frames.

```
.\scripts\frame-budget.ps1 -Seconds 60 -Visible -OnTop
```

### Measured on 2026-09-23

Windows 11, RTX 4090, Qt 6.8.3, Direct3D 11, threaded render loop. The only
display attached was a virtual one, the SudoMaker Virtual Display Adapter that
streams the desktop, at 2752x2032, 120 Hz and 125% scaling; the frames were
drawn on the 4090 and presented to it. That is the refresh the budget was
taken from, 8.333 ms. The main window was maximised at 1614x1554 logical,
about 2018x1943 pixels. The engine held 1.000x realtime and 292.7 frames a second
reached the client over 61.1 s.

**At full target load the budget was not met.**

| window | frames | interval mean | p50 | p95 | p99 | max | over budget |
| --- | --- | --- | --- | --- | --- | --- | --- |
| main | 6591 | 9.250 ms | 8.480 | 16.474 | 23.268 | 33.757 | 1375 of 6590, 20.9% |
| receivers | 7192 | 8.478 ms | 8.398 | 9.165 | 16.668 | 27.665 | 142 of 7191, 2.0% |
| main, receiver window closed | 7159 | 8.515 ms | 8.400 | 9.022 | 16.856 | 21.367 | 170 of 7158, 2.4% |

The drawing is not what misses. On the main window at full load, sync averaged
0.115 ms (p99 0.352), render 0.383 ms (p99 0.762) and the GPU 0.085 ms (p99
0.324): about half a millisecond of an 8.333 ms budget, and no frame's work
exceeded it. Per item, taking a frame cost the spectrum 0.083 ms and the
waterfall 0.074 ms on average (p99 0.157 and 0.316), and their syncs 0.027 and
0.080 ms; the passband display and passband waterfall were under 0.05 ms each.

The late frames are waits:

- **With both windows open, the main window's late frames waited to be
  asked.** Over its 1375 missed intervals `request` averaged 15.1 ms and
  `begin` 0.05 ms. The receiver window's frames, meanwhile, spent 5.8 ms on
  average in `begin`, waiting for the display. Qt's threaded loop blocks the
  GUI thread while a window's render thread syncs, and Qt 6 begins the frame
  before the sync, which the nonzero `begin` times confirm, so the reading consistent with these numbers is that the
  GUI thread is held through the receiver window's vsync wait and asks the
  main window for its frame late. Qt's source has since confirmed it, below.
  WHAT THIS USED TO SAY: "That is an inference from the timings, not
  something read out of Qt." The client's latest-wins slot replaced 8408 of
  17871 frames in the same run against 130 of 17899 offscreen, which is the
  GUI thread spending much of its time blocked.
- **With the receiver window closed, the misses moved into `begin`.** 170
  intervals missed, 2.4%, and over them `begin` averaged 12.7 ms against 3.2
  ms of `request`: the swap chain waited a whole extra refresh. Whether that is
  the virtual display or would happen on a monitor this run cannot say. Kept
  on top of the other windows, the same control missed 0.4% and 0.5%, below.

Offscreen, the same load on Qt's software rasteriser with no vsync and the
basic loop drew the main window 8181 times in 61 s, interval mean 7.452 ms,
p95 12.531, p99 16.497, and its sync and render averaged 0.067 and 0.640 ms.
Those are offscreen numbers only and say nothing about a refresh.

### Why the main window missed

Read out of Qt 6.8.3's source and measured the same day.

**The GUI thread waits for every window's vsync, in turn.** The threaded loop
gives each window a render thread, but the GUI thread hands every frame over
in `QSGThreadedRenderLoop::polishAndSync`, which posts the sync to that
window's render thread and blocks until it is done. `QSGRenderThread::
syncAndRender` begins the frame before it syncs ("Begin the frame before
syncing"), and on Direct3D 11 beginning the frame is where the swap chain
waits for the display: `QRhiD3D11::beginFrame` waits on the frame latency
waitable object. So the block Qt's scene graph documentation describes as a
brief one, while QML state is synchronised into the scene graph, includes the
window's whole vsync wait, and with two vsync-paced windows the one GUI thread
sits through each of them. Qt's documentation also presents a render thread
per window as what keeps windows from throttling each other; the render
threads are independent, the GUI thread they hand over from is not.

**What the render loop settings do about it**, both windows open, 120 Hz, 60
s each unless marked. These ran before the stacking finding below, with the
windows wherever they opened, which was in front: every one of them paced at
120 Hz.

| configuration | main window over budget | receiver window over budget | engine frames replaced |
| --- | --- | --- | --- |
| as shipped: threaded loop, Direct3D 11 | 1413 of 6582, 21.5% | 159 of 7168, 2.2% | 8602 of 17853 |
| `QSG_RENDER_LOOP=basic` | 1651 of 6812, 24.2% | 171 of 7162, 2.4% | 7396 of 17890 |
| `QSG_RHI_BACKEND=vulkan` | 2753 of 6739, 40.9% | 2454 of 7187, 34.1% | 7768 of 17922 |
| `QT_D3D_MAX_FRAME_LATENCY=0`, 30 s | 787 of 2888, 27.3% | 283 of 3129, 9.0% | 3009 of 7223 |
| `QT_D3D_MAX_FRAME_LATENCY=1`, 30 s | 383 of 3312, 11.6% | 104 of 3612, 2.9% | 4319 of 9010 |
| receiver window at swap interval 0 | 181 of 7154, 2.5% | 1387 of 8173, 17.0% | 7437 of 17913 |

The basic loop does the same waits on one thread and misses as often.
Vulkan is worse on both windows; a trivial one-window Qt Quick scene missed
45% of refreshes under it on this machine, so it is the backend's
presentation here and not the client. Frame latency moves the wait without
removing it. A swap interval of 0 on the receiver window alone, set per
window through its `QSurfaceFormat`, is the one setting that takes a wait off
the GUI thread: Qt then makes that window's swap chain without the waitable
object (`qrhid3d11.cpp`, `useFrameLatencyWaitableObject`) and presents it
without waiting. The main window fell to the single-window level. The
receiver window, drawn whenever the GUI thread was free, then came 17.0% of
its frames more than 1.5 refreshes apart, which is why it is also paced.

**A covered window measures the covering.** Later the same day both builds
drew 64 frames a second, at a median interval of 15.6 ms. Nothing in the
client had changed: its windows had opened behind two maximised windows. DWM
does not compose a covered window, so its swap chain never waits, and Windows
11 serves an occluded process's timers at the 15.6 ms tick, which is where
Qt's update requests come from. A one-rectangle Qt Quick window, timed through
Qt's own render loop log, gave 64.0 frames a second covered and 119.3 kept on
top, where 46 of its 7206 intervals (0.64%) were over 1.5 refreshes. That is
the floor this display gives any window. The runs below keep both windows on
top with `--on-top`.

### What was changed

`ui/render/window_pacer.cpp`, installed from `ui/main.cpp`:

- The receiver window has a swap interval of 0, so neither its render thread
  nor the GUI thread on its behalf waits for the display.
- The receiver window's update requests are held and it is drawn straight
  after each main-window frame is handed over, which is just after the main
  window's vsync: once a refresh, in step with the main window. When the main
  window is not drawing, a held request goes through after 1.5 refresh
  periods. Drawn at each main-window swap instead, it missed 28.4%; drawn
  after each hand-over but only when its request had already arrived, 27.6%
  with 5679 frames against the main window's 7154.
- The main window's own request is held for half a refresh after its last
  frame was presented. Its render thread cannot begin the next frame before
  the next vsync, so a request made sooner only parks the GUI thread in the
  hand-over, where it cannot take engine frames. Over 60 s each, held 0, 3
  and 4 ms: 41.0%, 24.2% and 7.8% of engine frames replaced, with 0.9%, 0.4%
  and 0.6% of main-window frames over budget.

A window at swap interval 0 may tear where Windows gives it an independent
flip, which it does only to a window covering a whole screen with no frame.
The receiver window keeps its frame.

### Before and after

Same machine, display and load as above, both windows kept on top with
`--on-top`, the main window maximised, the stream to the virtual display
connected and the engine at 1.000x realtime, 60 s each. The before build is the
commit this work started from with `--on-top` added and nothing else.

| build | window | frames | interval mean | p50 | p95 | p99 | max | over budget |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| before | main | 7011 | 8.694 ms | 8.428 | 15.124 | 22.192 | 45.867 | 1182 of 7010, 16.9% |
| before | receivers | 7301 | 8.350 ms | 8.435 | 8.819 | 10.034 | 31.421 | 56 of 7300, 0.8% |
| after, run 1 | main | 7260 | 8.399 ms | 8.423 | 8.893 | 12.571 | 31.709 | 75 of 7259, 1.0% |
| after, run 1 | receivers | 7233 | 8.430 ms | 8.440 | 9.035 | 16.390 | 31.696 | 101 of 7232, 1.4% |
| after, run 2 | main | 7312 | 8.341 ms | 8.426 | 8.801 | 9.681 | 36.272 | 26 of 7311, 0.4% |
| after, run 2 | receivers | 7289 | 8.368 ms | 8.442 | 8.842 | 11.062 | 36.386 | 55 of 7288, 0.8% |
| before, receiver window closed | main | 7302 | 8.352 ms | 8.424 | 8.787 | 9.113 | 28.251 | 29 of 7301, 0.4% |
| after, receiver window closed | main | 7298 | 8.357 ms | 8.422 | 8.809 | 9.666 | 30.737 | 33 of 7297, 0.5% |

Engine frames replaced in the client's latest-wins slot: 8036 of 18129 (44.3%)
before, 1563 of 18059 (8.7%) and 1299 of 18107 (7.2%) after; with the receiver
window closed, 7718 of 18221 (42.4%) before and 2325 of 18127 (12.8%) after.
Offscreen, where the half-refresh hold now paces the main window at the
offscreen screen's nominal 60 Hz, 84 of 18182.

A second before run gave the main window 1166 of 6792 (17.2%) with the engine
catching up at 1.108x realtime. Two after runs were disturbed and are not in
the table: one with the engine starved to 0.598x realtime, main window 5.2%;
and one of 300 s during which the owner was at the desktop, engine 0.932x,
main window 654 of 35402 (1.8%) with a 248.8 ms stall in it.

The work per frame is unchanged: sync about 0.1 ms, render 0.3 and the GPU
0.1. The main window's late frames after the change are split between the
two waits, `request` 8.3 and `begin` 7.7 ms on average in run 1, where before
they were all `request`, 14.9 ms.

### The long run

`.\scripts\frame-budget.ps1 -Seconds 300 -Visible -OnTop` on 2026-09-23, from
commit "Record the frame budget with the two windows paced", with the owner
away from the desktop, no CI run and no build going, the stream to the virtual
display connected (2202x1626 logical at 1.25, 120 Hz), and the engine at
1.000x realtime over 301 s:

| window | frames | interval mean | p50 | p95 | p99 | max | over budget |
| --- | --- | --- | --- | --- | --- | --- | --- |
| main | 36107 | 8.336 ms | 8.447 | 8.809 | 10.630 | 38.226 | 154 of 36106, 0.43% |
| receivers | 36046 | 8.350 ms | 8.448 | 8.852 | 11.009 | 31.742 | 233 of 36045, 0.65% |

Engine frames: 90442 received, 1407 dropped by the engine, 3625 replaced in the
client's latest-wins slot (4.0%), 86817 to the display. The main window's late
frames waited in `request`, 14.2 ms on average, and hardly at all in `begin`
(p50 0.009 ms); sync, render and GPU work stayed at 0.07, 0.23 and 0.10 ms.

With both windows open at full target load the main window misses a refresh
on 0.43% of frames over five minutes, under the one-in-a-hundred line and
about what it misses alone.

### The regression of 2026-09-27, and where M2 closed

The same command four days later, on an idle machine and the same virtual
display, 300 s: the main window 334 of 36103 over budget, 0.93%, and the
receiver window 1873 of 34574, 5.42%, p99 17.055 ms. The receiver window's
late frames had waited in `request`, 16.0 ms on average, which is a whole
refresh in which it was never asked for a frame; its own work stayed under a
millisecond. The client of `b9719e7`, the commit that measured the table
above, built and run a minute apart against the same engine, missed 1.43%
over 60 s against the current client's 5.28%, so the cause was in the client.

Two causes, each measured by timing it in a scratch build.

- **The spectrum's readouts.** Since `d8c79e0` and `90b9016` the span's
  floor and peak markers, the level scale and the plates were notified to QML
  on every engine frame, about 258 a second, and the plates' bindings
  allocated a map each time. Taking a spectrum frame went from p99 0.084 ms
  to 3.595 ms, and in 60 s 153 takes spent over 1 ms in `endsChanged` and 62
  in `markersChanged`, up to 4.8 ms, on the GUI thread. `551ecf9` sends them
  once a refresh; the take's p99 came back to 0.193 ms and the main window's
  p99 interval from 11.8 to 9.2 ms.
- **The receiver window asking too late.** Handing a main-window frame over
  holds the GUI thread through its vsync wait, 3.1 ms on average and up to
  12 ms, and engine frames that arrive meanwhile are taken after it returns.
  In 60 s, 321 of 7663 main-window frames went by with the receiver window
  not yet asking, against 317 missed refreshes, and its request then waited
  a whole refresh for the next one. `91b5c9f` draws a request that arrives
  within half a refresh at once. `ui/render/window_pacer.h` has what else
  was tried.

With both, 300 s at full load, engine at 1.001x realtime:

| Window | Frames | Mean interval | p50 | p95 | p99 | Max | Over budget |
| --- | --- | --- | --- | --- | --- | --- | --- |
| main | 36090 | 8.340 ms | 8.341 | 9.063 | 9.656 | 24.956 | 128 of 36089, 0.35% |
| receivers | 35759 | 8.417 ms | 8.425 | 9.923 | 15.187 | 23.081 | 473 of 35758, 1.32% |

And 60 s with the receivers docked, `-NoReceiverWindow`, which since
2026-09-23 is the default layout and draws the fine-tuning display and its
waterfall in the main window: 16 of 7314 over, 0.22%, p99 10.386 ms.

The owner closed M2 on the docked layout on 2026-09-27. The popped-out
receiver window is an option and is not within budget, which is the first
item below.

### What is still open

- the popped-out receiver window, 1.32% over 300 s against 0.65% on
  2026-09-23. Every late frame is still a refresh in which it was not asked,
  and the lead is the main window's `begin`, where its render thread waits
  for the display while the GUI thread is held: p50 2.997 ms now against
  0.009 ms in the table above. Why that moved is not known;

  WHAT THIS ITEM USED TO SAY. "an idle rerun of the full load", after the
  owner's run of 2026-09-27 missed 4.56% in the receiver window with a CI
  run testing on the same GPU under it. The idle rerun is the section above.
  Before that it said "the same on a physical monitor on the 4090." The
  owner decided on 2026-09-27 that the virtual display is the one the budget
  is measured on: the only other display is a television on HDMI, which runs
  at 60 Hz and would halve the test, and the virtual display is composed by
  DWM at a real 120 Hz;
- the engine frames the client still replaces, 7 to 9%, which are waterfall
  rows lost while the GUI thread waits in the hand-over. Holding the main
  window longer cut them further (1.4% at 6 ms, over 30 s) at the cost of more
  late frames (1.7%); keeping every row would mean the hand-off queuing rows
  for the waterfall rather than keeping only the latest, in
  `ui/models/engine_link.cpp`.
