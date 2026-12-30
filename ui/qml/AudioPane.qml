// Audio.
//
// EVERY HEARD RECEIVER, MIXED. The engine serves an audio subscription
// per receiver and this window takes one on every receiver in the rack
// that is heard, and the player sums them with each strip's gain. This
// section is the master: the listen switch, the output and its volume,
// and the focused receiver's stream described in full. Mute, solo and
// gain per receiver are on the strips. docs/ui-spectrum.md, "The
// receiver rack", has what the mix decides and what it leaves open.
//
// WHAT THIS PARAGRAPH USED TO SAY: "ONE RECEIVER AT A TIME, AND IT IS
// THE PANE'S. The engine serves an audio subscription per receiver and
// this window takes exactly one, on whichever receiver the pane above
// holds", and that "Mixing two streams into them is a mixer with a gain
// and a pan per source". The rack is that mixer, with a gain per strip, and
// a place for each receiver between the ears while the spatial switch here is
// on, taken from its frequency and not set by hand.
//
// WHAT THE LAST SENTENCE USED TO SAY: "The rack is that mixer, with a gain
// and no pan."
//
// WHY THIS SECTION OUTLIVES THE PANE ABOVE IT. Its visibility is not
// receiverId alone. A receiver removed out from under a live stream
// is the one failure on this path with no symptom of its own, and
// the words explaining it would disappear with the pane exactly when
// they are needed. The same holds for a device that refused the
// format.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

ColumnLayout {
    id: pane

    Layout.fillWidth: true
    spacing: 4
    // audioWanted is in here and not only receiverId. The switch is
    // sticky across a retune, a mode change and a reconnect, which
    // is what makes listening survive a rebuild, and a sticky
    // switch that cannot be seen is one the operator cannot turn
    // off: clearing the receiver would hide it armed, and the next
    // receiver they tuned would start making noise with no control
    // on screen that explains why. Observed 2026-09-20 by clearing
    // a receiver while listening.
    //
    // HIDDEN ON A RECEIVER THAT MAKES NO AUDIO: raw and TETRA hand out
    // complex baseband for a decoder, and the engine refuses audio on
    // them, so the section would only ever show the refusal. The link
    // does not subscribe there either. The switch keeps its state
    // underneath and is on screen again the moment the receiver is back
    // in a mode that makes audio, before anything plays. P25, D-STAR and
    // DMR receivers show it, and what plays is the decoded voice, silent
    // between calls and through an encrypted one; D-STAR and DMR through
    // a vocoder plugin, and silent with none loaded.
    // WHAT THIS USED TO SAY: "raw, P25, D-STAR and TETRA hand out
    // complex baseband", and later "raw, D-STAR, TETRA and DMR".
    // Whether there is anything to show, which the pane holding this reads to
    // step aside when there is not. Not visible, which is false while the pane
    // is waiting to be placed.
    readonly property bool shown: engineLink.receiverId > 0
    visible: shown
             ? engineLink.audioOffered
             : (engineLink.audioWanted
                || engineLink.audioEndedReason.length > 0
                || engineLink.audioFault.length > 0
                || audioPlayer.fault.length > 0)

    // The switch, the receiver and the level on one row and the output on the
    // next, where one row would not hold both: the docked strip's column
    // beside the receiver.
    readonly property bool compact: width < 700

    GridLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        columns: pane.compact ? 1 : 2
        columnSpacing: 8
        rowSpacing: 4

        RowLayout {
            Layout.minimumWidth: 0
            spacing: 8

            // The switch, which is also the section's name, as the rds and
            // decode switches are theirs. It is what the operator asked for and
            // stays on across a retune, a mode change and a reconnect;
            // audioActive beside it is whether there is a stream.
            //
            // WHAT THIS USED TO BE: an "audio" title in the larger size and a
            // flat "listen" button beside it that read "listening" while on, the
            // one section of the three with a title of its own, and a button whose
            // word changed with the state its colour already showed.
            RButton {
                flat: true
                checkable: true
                checked: engineLink.audioWanted
                text: "listen"
                iconName: "speaker"
                tint: Theme.receiverColour(engineLink.focusedSlot)
                ink: Theme.inkDim
                font.bold: true
                onClicked: engineLink.audioWanted = !engineLink.audioWanted
            }

            // Which receiver, named rather than assumed, by the label its
            // strip carries. The switch can be on with nothing subscribed,
            // which is the ordinary state before anything is tuned, and the
            // focused receiver can be the one not heard, muted or soloed away.
            Label {
                text: engineLink.audioActive
                      ? engineLink.focusedLabel
                      : !engineLink.audioWanted ? ""
                      : engineLink.rackCount > 0 ? "focused receiver not heard"
                      : "no receiver"
                color: engineLink.audioActive ? Theme.ink : Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RButton {
                flat: true
                checkable: true
                checked: audioPlayer.muted
                text: "mute"
                iconName: "mute"
                tint: Theme.inkWarn
                ink: Theme.inkDim
                onClicked: audioPlayer.muted = !audioPlayer.muted
            }

            RSlider {
                id: volumeSlider

                Layout.preferredWidth: 110
                from: 0.0
                to: 1.0
                enabled: !audioPlayer.muted

                // A step, and it is load-bearing rather than
                // cosmetic. The volume is persisted on every distinct
                // value and QSettings on Windows reaches the registry
                // per setValue, so a continuous slider would be one
                // registry write per frame of a drag. A hundredth is
                // below anything audible on a perceptual curve and
                // bounds a full-travel drag at a hundred writes.
                stepSize: 0.01

                // Seeded once rather than bound, because a binding to
                // audioPlayer.volume is broken by the first drag
                // anyway and a half-live binding is worse than none.
                Component.onCompleted: value = audioPlayer.volume
                onMoved: audioPlayer.volume = value

                // WHAT THE COMMENT ABOVE USED TO SAY, in full: "a binding to
                // audioPlayer.volume is broken by the first drag anyway and a
                // half-live binding is worse than none. This control is the
                // only writer." The volume keys write it too, so a change that
                // did not come from this handle moves it here, except while the
                // handle is held, when it is the operator's.
                Connections {
                    target: audioPlayer
                    function onVolumeChanged() {
                        if (!volumeSlider.pressed)
                            volumeSlider.value = audioPlayer.volume
                    }
                }
            }

            // A readout, so the row does not shift as the figure gains a digit.
            Readout {
                widest: "100%"
                text: Math.round(audioPlayer.volume * 100) + "%"
                color: audioPlayer.muted ? Theme.inkDim : Theme.ink
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: 8

            RComboBox {
                id: deviceBox

                Layout.preferredWidth: 220
                // Down to a sliver in a narrow dock at a large display
                // scale, before the status word at the row's end is cut off.
                Layout.minimumWidth: 70
                Layout.fillWidth: pane.compact
                model: audioPlayer.devices
                font.pixelSize: Theme.sizeBody
                onActivated: audioPlayer.device = currentIndex

                // NOT currentIndex: audioPlayer.device. ComboBox writes
                // its own currentIndex when the user picks, and a
                // direct assignment to a property destroys the binding
                // on it, so the picker followed audioPlayer.device
                // exactly until the first selection and never again.
                // After that, a device pulled out of its socket moved
                // the property and left the picker showing a device
                // that has gone.
                //
                // A Binding object is the standard answer: it WRITES
                // the value rather than installing a binding on the
                // property, so the ComboBox's own assignment does not
                // destroy it and it reasserts on the next change.
                Binding {
                    target: deviceBox
                    property: "currentIndex"
                    value: audioPlayer.device
                    restoreMode: Binding.RestoreNone
                }

                // And a reassert for the case the Binding cannot see:
                // refresh_devices can rebuild the list without moving
                // the selection, ComboBox resets currentIndex to 0 on
                // a model change, and audioPlayer.device has not
                // changed so nothing above re-fires.
                onCountChanged: currentIndex = audioPlayer.device
            }

            // Every receiver placed left to right by where it is in the
            // radio's span, for headphones. The whole span and not the zoomed
            // view, and the decoded voice as well as the analog receivers.
            // audio/spatial.h. On an output of one channel it cannot do
            // anything, and the chip below says why. Labelled, because the
            // same icon alone is solo on a receiver's strip.
            RButton {
                flat: true
                checkable: true
                checked: audioPlayer.spatialAudio
                enabled: audioPlayer.spatialNote.length === 0
                text: "spatial"
                iconName: "headphones"
                label: "spatial"
                tint: Theme.receiverColour(engineLink.focusedSlot)
                ink: Theme.inkDim
                onClicked: audioPlayer.spatialAudio = !audioPlayer.spatialAudio
                tip: audioPlayer.spatialAudio
                     ? "spatial audio: on. Each receiver is heard from its place in the span, low frequencies on the left"
                     : "spatial audio: hear each receiver from its place in the span, low frequencies on the left. For headphones"
            }

            // The digital voice level, apart from the volume because it answers
            // a different question: not how loud the output is, but how loud a
            // P25 call is against the analog receivers beside it, which the
            // engine levels and decoded voice it does not. audio/voice_gain.h.
            Label {
                text: "DV"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RSlider {
                id: voiceSlider

                Layout.preferredWidth: 90
                from: 0
                to: audioPlayer.voiceGainMaxDb

                // Whole decibels, for the registry-write reason the volume
                // slider's step gives.
                stepSize: 1

                // Seeded and resynced the way the volume slider is, for the
                // same reasons.
                Component.onCompleted: value = audioPlayer.voiceGainDb
                onMoved: audioPlayer.voiceGainDb = value

                Connections {
                    target: audioPlayer
                    function onVoiceGainChanged() {
                        if (!voiceSlider.pressed)
                            voiceSlider.value = audioPlayer.voiceGainDb
                    }
                }
            }

            Readout {
                widest: "+30 dB"
                text: audioPlayer.voiceGainText
                color: Theme.ink
            }

            Item {
                visible: !pane.compact
                Layout.fillWidth: true
            }

            // WHAT IS COMING OUT OF THE SPEAKER, in a word. Four of the
            // five are silence and they are four different things: see
            // FrameSource in ui/audio/audio_ring.h. It follows the frames
            // reaching the card and not the newest chunk off the wire, so
            // it is in step with what is audible. There was a sixth, the
            // player's own "format mismatch", until the sink opened at the
            // device's format on 2026-09-23.
            //
            // Playing audio is the plain ink in bold. It was the detection
            // magenta, which everywhere else in the window means a signal the
            // detector found.
            Readout {
                widest: "squelched"
                font.family: Theme.uiFont
                text: audioPlayer.source
                color: audioPlayer.source === "audio" ? Theme.ink
                       : audioPlayer.source === "squelched" ? Theme.inkDim
                       : audioPlayer.source === "waiting" ? Theme.inkDim
                       : Theme.inkWarn
                font.pixelSize: Theme.sizeBody
                font.bold: audioPlayer.source === "audio"
            }
        }
    }

    // A decoder that plays in place of this receiver, where a plugin reads it.
    SignalDecoderControl {
        Layout.fillWidth: true
        visible: pane.shown && engineLink.signalDecoderAvailable
    }

    // The three depths, so the derivation is on screen. The
    // grant is what the engine holds and what the ring is sized
    // from; the last figure is the sink's own buffer, which is
    // the only one of the three that is always latency.
    //
    // On a line of its own under the controls rather than at the end of
    // their row: in the receiver window that row is narrower than it was
    // across the main window, and the depths were the part squeezed out.
    //
    // The clock trim ends the line: how far off its nominal rate the mix is
    // reading every receiver to hold the ring between the engine's clock and
    // the card's, audio/drift_trim.h. A Readout, so the line does not
    // shuffle as the figure moves.
    RowLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        visible: engineLink.audioActive
        spacing: 0

        // Its own width at most and less when the window is narrow, so the
        // trim sits right after it rather than at the far edge.
        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            Layout.maximumWidth: implicitWidth
            elide: Text.ElideRight
            font.family: Theme.monoFont
            text: engineLink.audioGrantedMillis + " ms granted  ·  "
                  + audioPlayer.bufferedMillis + "/" + audioPlayer.ringMillis
                  + " ms buffered  ·  " + audioPlayer.sinkMillis + " ms out  ·  clock"
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
        }

        Readout {
            widest: UiRules.trimWidest()
            text: UiRules.trimText(audioPlayer.driftTrimPpm)
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
        }

        Item { Layout.fillWidth: true }
    }

    // Chips, each naming a problem with its sentence on hover. These were
    // five rows of text under the controls; the words are unchanged.
    Flow {
        Layout.fillWidth: true
        spacing: 6

        // The counters, and only when there is something to say. Split
        // by cause, because a wire drop, a starved card and a resync
        // sound alike and have three different fixes.
        StatusChip {
            visible: engineLink.audioActive
                     && (audioPlayer.gapEvents > 0 || audioPlayer.starvedFrames > 0
                         || audioPlayer.overrunFrames > 0
                         || engineLink.audioFramesDropped > 0)
            label: "dropouts"
            detail: "gaps " + audioPlayer.gapEvents + " ("
                  + audioPlayer.gapWireFrames + " wire, "
                  + audioPlayer.gapUpstreamFrames + " upstream frames, "
                  + audioPlayer.gapFilledFrames + " filled with silence)"
                  + "  ·  resyncs " + audioPlayer.resyncs
                  + "  ·  starved " + audioPlayer.starvedFrames + " frames"
                  + "  ·  overran " + audioPlayer.overrunFrames + " frames"
                  + "  ·  engine dropped " + engineLink.audioFramesDropped
                  + " in " + engineLink.audioDropEvents + " events"
            ink: Theme.inkWarn
        }

        // The mix's own two: audio that reached the mix after its instant
        // had played, across every heard receiver rather than the focused
        // one's ring the chip above reads, and a receiver moved to the
        // focused one's instant. Each is a jump someone heard, so each is a
        // chip, and only while it is not zero; models/audio_counters.h.
        StatusChip {
            visible: engineLink.audioActive
                     && UiRules.showLateSkipped(audioPlayer.lateSkippedMillis)
            label: "late audio skipped"
            detail: UiRules.lateSkippedDetail(audioPlayer.lateSkippedMillis)
            ink: Theme.inkWarn
        }

        StatusChip {
            visible: engineLink.audioActive
                     && UiRules.showRealigned(audioPlayer.realignments)
            label: "realigned"
            detail: UiRules.realignedDetail(audioPlayer.realignments)
            ink: Theme.inkWarn
        }

        // THE RECEIVER WENT AWAY. This is the sentence the whole ended
        // callback exists for: audio that simply stops is what a quiet
        // channel sounds like, so the engine says so and this is where
        // its words go. inkBad rather than inkWarn because the stream
        // is over and will not come back on its own.
        StatusChip {
            visible: engineLink.audioEndedReason.length > 0
            label: "audio stopped"
            detail: "the audio stopped: " + engineLink.audioEndedReason
                  + ". Tune a receiver and click listen again."
            ink: Theme.inkBad
        }

        // The engine refused the subscription, in its own words.
        StatusChip {
            visible: engineLink.audioFault.length > 0
            label: "audio refused"
            detail: engineLink.audioFault
            ink: Theme.inkWarn
        }

        // The sound card refused, or went away. Kept apart from the
        // line above it because one is fixed by picking another output
        // and the other is not.
        StatusChip {
            visible: audioPlayer.fault.length > 0
            label: "sound card"
            detail: audioPlayer.fault
            ink: Theme.inkWarn
        }

        // Why the spatial switch is off the table on this output.
        StatusChip {
            visible: audioPlayer.spatialNote.length > 0
            label: "spatial needs stereo"
            detail: audioPlayer.spatialNote
            ink: Theme.inkDim
        }

        // Something the player adapted, which is not a fault and is not
        // coloured as one: the focused receiver resampled to the device's
        // rate, which is every receiver RDS has raised to 171000 S/s and
        // every P25 receiver's 8000, and a mono stream copied to every
        // channel of a stereo device, which is the ordinary case.
        StatusChip {
            visible: audioPlayer.note.length > 0
            label: "adapted"
            detail: audioPlayer.note
            ink: Theme.inkDim
        }
    }
}
