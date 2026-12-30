// The device picker.
//
// WHAT THIS REPLACES. Until openSource landed the source URI was a
// command-line argument to revenant-engine, so changing radio meant
// restarting the process and losing the operator's receivers, their
// waterfall history and their audio. Retuning the front end has worked
// over the wire since 2026-09-20; opening one did not.
//
// AN INLINE PANEL AND NOT A MODAL DIALOG. A modal would be the obvious
// shape and is the wrong one here: choosing a radio is something an
// operator does while watching the waterfall they are about to lose,
// and a dialog covering it takes away the one thing that says whether
// the change was worth making.
//
// EVERY RULE UNDER IT IS IN ui/models/source_choice.h WITH ITS OWN
// CASES IN ui/tests, which is the rule the whole window follows: which
// keys a backend takes, where a rate lands, which gain step a request
// rounds to and whether a control is offered at all. This file binds
// names and chooses colours.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

ColumnLayout {
    Layout.fillWidth: true
    spacing: 6

    // IN THE RADIO PANEL, WHICH OPENS OVER THE SPAN FROM THE TOP BAR. It was
    // three rows at the top of the window's column, always drawn, and it
    // pushed the spectrum down for a control an operator uses once a
    // session. The rows and their reasoning are unchanged; a refusal is also
    // a notice in the top bar, so it is seen with this panel closed.
    //
    // WHAT THE END OF THAT SENTENCE USED TO SAY: "the refusal row is also in
    // the banner under the top bar". The banner went on 2026-09-23.
    Layout.preferredWidth: 780

    RowLayout {
        id: sourceRow

        // What the operator has picked in the list, as an index into
        // engineLink.sources. -1 is nothing picked.
        //
        // AN INDEX AND NOT A COPY OF THE ROW. composeSourceUri takes the
        // index and reads the descriptor C++ side, so the settings are
        // applied against the device's own description rather than against
        // whatever a QML copy still held after a refresh replaced the list.
        property int chosen: -1
        property bool open: false

        // A refresh replaces the list wholesale, so an index into the old
        // one means nothing against the new. Cleared rather than kept,
        // because the alternative is a selection that silently moves to
        // whichever device now sits at that position.
        Connections {
            target: engineLink
            function onSourcesChanged() {
                if (sourceRow.chosen >= engineLink.sources.length)
                    sourceRow.chosen = -1
            }

            // The window started an engine and has no radio to open on it,
            // so the list is opened and asked for, as the "change radio"
            // button would: the panel alone would show a "no source open" line
            // and a button, and the person would still have to find the list.
            function onSourcePickerWanted() {
                if (!sourceRow.open) {
                    sourceRow.open = true
                    engineLink.refreshSources()
                }
            }
        }

        // The chosen row, or null when there is not one.
        //
        // EVERY GUARD BELOW TESTS THIS FOR TRUTH AND NOT FOR `!== null`,
        // and the difference is not style. `chosen` can point past the end
        // of `sources`: it is set from a list that a refresh replaces
        // wholesale, so a device unplugged between two refreshes leaves an
        // index with nothing at it. `sources[n]` is then `undefined`, and
        // `undefined !== null` is TRUE in JavaScript, so a guard written
        // that way passes and the next line dereferences it.
        //
        // Measured rather than reasoned about: with the panel forced open
        // and chosen at 0 before the first listing arrived, the window
        // logged eight "TypeError: Cannot read property ... of undefined"
        // on startup. They are invisible without QT_FORCE_STDERR_LOGGING,
        // because this is a GUI-subsystem binary and Qt's warnings do not
        // reach stderr in one by default. A binding that throws leaves its
        // property at the last value it held, so the panel would have shown
        // the previous device's controls for the new one.
        readonly property var picked:
            (chosen >= 0 && chosen < engineLink.sources.length)
            ? engineLink.sources[chosen] : null

        Layout.fillWidth: true
        spacing: 8
        visible: engineLink.connected

        Label {
            text: "source"
            color: Theme.inkDim
            font.pixelSize: Theme.sizeTitle
            font.bold: true
        }

        // WHAT IS OPEN, WHICH IS A STATE THE WINDOW COULD NOT BE IN BEFORE
        // closeSource EXISTED. An engine with no source is connected, has a
        // device, and has no rate, no grid and no spectrum; without this
        // line it reads as an engine that is somehow broken.
        Label {
            Layout.minimumWidth: 0
            text: engineLink.sourceOpen
                  ? engineLink.sourceRate + " S/s"
                  : "no source open"
            color: engineLink.sourceOpen ? Theme.ink : Theme.inkWarn
            font.pixelSize: Theme.sizeBody
            font.bold: !engineLink.sourceOpen
            elide: Text.ElideRight
        }

        RButton {
            text: sourceRow.open ? "hide" : "change radio"
            iconName: "antenna"
            label: text
            font.pixelSize: Theme.sizeBody
            onClicked: {
                sourceRow.open = !sourceRow.open

                // Asked when the panel opens rather than on a timer. The
                // listing opens every device index to answer, including
                // ones with nothing behind them, so it pays a libusb
                // timeout per absent dongle: that is a cost to pay when
                // somebody is looking at the list, not once a second
                // forever.
                if (sourceRow.open)
                    engineLink.refreshSources()
            }
        }

        RButton {
            text: "close source"
            iconName: "power"
            label: "close"
            font.pixelSize: Theme.sizeBody
            enabled: engineLink.sourceOpen
            onClicked: {
                sourceRow.chosen = -1
                engineLink.closeSource()
            }
        }

        // THE FRONT END'S GAIN IS NOT HERE. It moved to the control row under
        // the top bar on 2026-09-23, ui/qml/GainControl.qml, so it is on
        // screen while the band it is judged against is, and there is one
        // slider for it rather than two.
        Item { Layout.fillWidth: true }

        Label {
            Layout.minimumWidth: 0
            visible: engineLink.sourcesBusy
            text: "asking every device…"
            color: Theme.inkDim
            font.pixelSize: Theme.sizeBody
        }
    }

    // What the front end is doing.
    //
    // The wording is in models/front_end_note.h with its own cases in
    // ui/tests, and the measurement is core/detect/front_end.h. This file
    // chooses the colour and nothing else. The status drawer carries the same
    // line, and the top bar names it while it is a fault.
    //
    // WHAT THE FIRST AND LAST LINES USED TO SAY: "under the control that
    // changes it" and "the banner brings it forward while it is a fault". The
    // gain slider moved to the control row and the banner went, both on
    // 2026-09-23; the row stays here with the radio it describes.
    //
    // WHAT THIS PARAGRAPH USED TO SAY. It sat under the tune box and began
    // "HERE AND NOT BESIDE A GAIN CONTROL, because this window has no gain
    // control: gain is set in the source URI the engine was started with and
    // nothing in the client can change it", and ended "When a gain control
    // lands, this row moves to sit under it." The gain slider above had
    // landed and the row had not moved. It has now.
    NoticeRow {
        visible: engineLink.connected && engineLink.frontEndText.length > 0
        heading: "front end:"
        headingColor: engineLink.frontEndFault ? Theme.inkBad : Theme.inkDim
        headingBold: engineLink.frontEndFault
        body: engineLink.frontEndText
        bodyColor: engineLink.frontEndFault ? Theme.ink : Theme.inkDim
        bodyBold: engineLink.frontEndFault
        lines: 3
    }

    // THE RTL-SDR FRONT END. Every switch here reopens the source with one
    // URI key changed, so each costs what a direct sampling switch costs.
    // models/front_end.h has the rules and why the bias tee is never
    // remembered.
    ColumnLayout {
        id: frontEnd

        property bool expanded: false
        property bool confirmBias: false
        readonly property var state: engineLink.frontEnd

        Layout.fillWidth: true
        spacing: 4
        visible: engineLink.connected && engineLink.sourceOpen && frontEnd.state.available

        function bandwidthText(hz) {
            return hz > 0 ? (hz >= 1e6 ? (hz / 1e6) + " MHz" : (hz / 1e3) + " kHz") : "auto"
        }

        function gainMode() {
            if (frontEnd.state.digitalAgc)
                return 2
            return engineLink.sourceGainAuto ? 1 : 0
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RButton {
                flat: true
                ink: Theme.inkDim
                text: "front end"
                iconName: frontEnd.expanded ? "chevron-down" : "chevron-right"
                label: "front end"
                onClicked: frontEnd.expanded = !frontEnd.expanded
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: (frontEnd.state.biasTee ? "BIAS TEE ON  ·  " : "")
                      + "bandwidth " + frontEnd.bandwidthText(frontEnd.state.bandwidthHz)
                      + "  ·  " + ["manual gain", "tuner AGC", "manual + RTL AGC"][frontEnd.gainMode()]
                      + (frontEnd.state.offsetTuning ? "  ·  offset tuning" : "")
                color: frontEnd.state.biasTee ? Theme.inkWarn : Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: frontEnd.expanded

            Label {
                text: "gain loop"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RComboBox {
                Layout.preferredWidth: 170
                font.pixelSize: Theme.sizeBody
                model: ["manual", "tuner AGC", "manual + RTL AGC"]
                currentIndex: frontEnd.gainMode()
                onActivated: (i) => engineLink.setGainMode(["manual", "tuner", "digital"][i])

                Tip {
                    visible: parent.hovered
                    delay: 400
                    text: "Tuner AGC is the R820T's own loop, set by the loudest thing in the "
                          + "span. RTL AGC is a digital gain after the ADC: it adds no signal "
                          + "and costs dynamic range, so leave it off for weak signals."
                }
            }

            Label {
                text: "bandwidth"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RComboBox {
                Layout.preferredWidth: 110
                font.pixelSize: Theme.sizeBody
                model: engineLink.tunerBandwidths.map((hz) => frontEnd.bandwidthText(hz))
                currentIndex: Math.max(0, engineLink.tunerBandwidths.indexOf(frontEnd.state.bandwidthHz))
                onActivated: (i) => engineLink.setFrontEnd("bandwidthHz", engineLink.tunerBandwidths[i])

                Tip {
                    visible: parent.hovered
                    delay: 400
                    text: "The tuner's IF filter. Auto follows the sample rate. Narrower rejects "
                          + "strong signals outside the span before they reach the ADC, at the "
                          + "cost of the span's edges."
                }
            }

            RCheckBox {
                visible: frontEnd.state.offsetAvailable
                text: "offset tuning"
                checked: frontEnd.state.offsetTuning
                onToggled: {
                    engineLink.setFrontEnd("offsetTuning", checked)
                    checked = Qt.binding(function() { return frontEnd.state.offsetTuning })
                }
            }

            Item { Layout.fillWidth: true }
        }

        // THE BIAS TEE ASKS TWICE TO GO ON AND ONCE TO GO OFF. On is 4.5 V on
        // the antenna port, which a DC short at the other end of the coax
        // does not survive well. It is never remembered, so a new session
        // starts with it off whatever the last one did.
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: frontEnd.expanded

            RCheckBox {
                text: "bias tee (4.5 V on the antenna port)"
                checked: frontEnd.state.biasTee
                onToggled: {
                    if (checked) {
                        frontEnd.confirmBias = true
                    } else {
                        frontEnd.confirmBias = false
                        engineLink.setFrontEnd("biasTee", false)
                    }
                    checked = Qt.binding(function() { return frontEnd.state.biasTee })
                }
            }

            Label {
                visible: frontEnd.confirmBias
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: "Only with an LNA or active antenna that wants power. A passive antenna, "
                      + "splitter or anything with a DC short will be loaded."
                color: Theme.inkWarn
                font.pixelSize: Theme.sizeSmall
                wrapMode: Text.WordWrap
            }

            RButton {
                visible: frontEnd.confirmBias
                text: "power it"
                font.pixelSize: Theme.sizeBody
                onClicked: {
                    frontEnd.confirmBias = false
                    engineLink.setFrontEnd("biasTee", true)
                }
            }

            RButton {
                visible: frontEnd.confirmBias
                flat: true
                text: "cancel"
                font.pixelSize: Theme.sizeBody
                onClicked: frontEnd.confirmBias = false
            }

            Item { Layout.fillWidth: true; visible: !frontEnd.confirmBias }
        }
    }

    // THE DEVICE'S CALIBRATION, BEHIND AN EXPANSION. Set once per dongle and
    // then left alone, so it is one quiet line until asked for. The engine
    // keeps it by the device's serial and restores it on open; every rule
    // under these controls is in models/calibration.h with its cases in
    // ui/tests, and docs/calibration.md is the operator's account.
    ColumnLayout {
        id: calibration

        property bool expanded: false

        Layout.fillWidth: true
        spacing: 4
        visible: engineLink.connected && engineLink.calibrationOpen

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RButton {
                flat: true
                ink: Theme.inkDim
                text: "calibration"
                iconName: calibration.expanded ? "chevron-down" : "chevron-right"
                label: "calibration"
                onClicked: calibration.expanded = !calibration.expanded
            }

            // What is in force, in one line, so the collapsed state still
            // says whether this dongle has been calibrated at all.
            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: engineLink.calibrationPpm
                      + (engineLink.calibrationDcRemoval ? "  ·  DC removed" : "")
                      + (engineLink.calibrationIqCorrection ? "  ·  I/Q corrected" : "")
                      + (engineLink.calibrationKey.length > 0
                         ? "  ·  " + engineLink.calibrationKey : "")
                color: Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: calibration.expanded

            Label {
                text: "crystal"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: ppmField

                Layout.preferredWidth: 90
                font.pixelSize: Theme.sizeBody
                placeholderText: engineLink.calibrationPpm
                selectByMouse: true
                onAccepted: engineLink.setCalibrationPpm(text)
            }

            RButton {
                text: "set"
                font.pixelSize: Theme.sizeBody
                enabled: ppmField.text.length > 0
                         && engineLink.calibrationPpmProblem(ppmField.text) === ""
                onClicked: engineLink.setCalibrationPpm(ppmField.text)
            }

            RCheckBox {
                text: "remove DC"
                checked: engineLink.calibrationDcRemoval
                onToggled: {
                    engineLink.setCalibrationDcRemoval(checked)
                    checked = Qt.binding(function() { return engineLink.calibrationDcRemoval })
                }
            }

            RCheckBox {
                text: "correct I/Q"
                checked: engineLink.calibrationIqCorrection
                onToggled: {
                    engineLink.setCalibrationIqCorrection(checked)
                    checked = Qt.binding(function() { return engineLink.calibrationIqCorrection })
                }
            }

            Item { Layout.fillWidth: true }

            Label {
                // Filling from a preferred width of nothing, so it gives way. A layout
                // fixes an item that does not fill at its preferred width, which for
                // this text is all of it, and that pushed the whole panel past its
                // edge and over the waterfall.
                Layout.fillWidth: true
                Layout.preferredWidth: 0
                Layout.minimumWidth: 0
                Layout.maximumWidth: 360
                horizontalAlignment: Text.AlignRight
                text: engineLink.calibrationPpmProblem(ppmField.text)
                color: Theme.inkWarn
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        // MEASURE THE CRYSTAL AGAINST A CARRIER WHOSE FREQUENCY IS KNOWN. The
        // detection nearest the typed frequency is the one used; the line
        // under the box says which it found, and what it would set, before
        // anything is sent.
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: calibration.expanded

            Label {
                text: "known carrier"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: knownField

                Layout.preferredWidth: 120
                font.pixelSize: Theme.sizeBody
                placeholderText: "162.55M"
                selectByMouse: true
                onTextChanged: engineLink.setKnownCarrier(text)
            }

            // Offered once the window of readings is full, and not before: a
            // single pass of a carrier with anything on it is not a
            // measurement. models/calibration.h, CarrierAverage.
            RButton {
                text: "use"
                iconName: "check"
                label: "use"
                font.pixelSize: Theme.sizeBody
                enabled: engineLink.knownCarrierReady
                onClicked: engineLink.applyKnownCarrier()
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: knownField.text.length > 0 ? engineLink.knownCarrierText : ""
                color: Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: calibration.expanded
            text: engineLink.calibrationMeasured
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WordWrap
        }

        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: calibration.expanded && engineLink.calibrationNote.length > 0
            text: engineLink.calibrationNote
            color: engineLink.calibrationPersisted ? Theme.inkDim : Theme.inkWarn
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WordWrap
        }

        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: engineLink.calibrationFault.length > 0
            text: engineLink.calibrationFault
            color: Theme.inkBad
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WordWrap
        }
    }

    // The vocoder plugins the engine loaded from the vocoders folder beside
    // it when it started, and every file there it refused, with the reason.
    // One line until opened, like calibration. Shown whether or not a radio is
    // open, because the plugins belong to the engine and not to the source.
    // core/decode/vocoder_plugin.h is the loader.
    ColumnLayout {
        id: vocoders

        property bool expanded: false

        Layout.fillWidth: true
        spacing: 4
        visible: engineLink.connected && engineLink.vocoderStatus.length > 0

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RButton {
                flat: true
                ink: Theme.inkDim
                text: "vocoders"
                iconName: vocoders.expanded ? "chevron-down" : "chevron-right"
                label: "vocoders"
                onClicked: vocoders.expanded = !vocoders.expanded
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: engineLink.vocoderCount > 0
                      ? engineLink.vocoderCount + " loaded  ·  " + engineLink.vocoderStatus
                      : engineLink.vocoderStatus
                color: engineLink.vocoderCount > 0 ? Theme.ink : Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        // The whole line, wrapped, once opened: it names the folder.
        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: vocoders.expanded
            text: engineLink.vocoderStatus
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WrapAnywhere
        }

        Repeater {
            model: vocoders.expanded ? engineLink.vocoderFiles : []

            ColumnLayout {
                id: vocoderFile

                required property var modelData

                Layout.fillWidth: true
                spacing: 2

                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: vocoderFile.modelData.file + "  ·  "
                          + (vocoderFile.modelData.loaded ? "loaded"
                                                          : vocoderFile.modelData.refusal)
                    color: vocoderFile.modelData.loaded ? Theme.ink : Theme.inkWarn
                    font.pixelSize: Theme.sizeSmall
                    font.bold: true
                    elide: Text.ElideRight
                }

                Repeater {
                    model: vocoderFile.modelData.offers

                    Label {
                        required property string modelData

                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        leftPadding: 12
                        text: modelData
                        color: Theme.ink
                        font.family: Theme.monoFont
                        font.pixelSize: Theme.sizeSmall
                        elide: Text.ElideRight
                    }
                }

                // The loader's sentence, which says what to do about a refusal.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: !vocoderFile.modelData.loaded
                    leftPadding: 12
                    text: vocoderFile.modelData.detail
                    color: Theme.inkDim
                    font.pixelSize: Theme.sizeSmall
                    wrapMode: Text.WordWrap
                }
            }
        }
    }

    // The engine plugins the engine loaded from the plugins folder beside it
    // when it started, each with whether it is running, and every file there
    // it refused, with the reason. Laid out like the vocoders above, for the
    // same reason. core/plugin/engine_plugin.h is the loader.
    ColumnLayout {
        id: enginePlugins

        property bool expanded: false

        Layout.fillWidth: true
        spacing: 4
        visible: engineLink.connected && engineLink.pluginStatus.length > 0

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RButton {
                flat: true
                ink: Theme.inkDim
                text: "engine plugins"
                iconName: enginePlugins.expanded ? "chevron-down" : "chevron-right"
                label: "engine plugins"
                onClicked: enginePlugins.expanded = !enginePlugins.expanded
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: engineLink.pluginCount > 0
                      ? engineLink.pluginCount + " running  ·  " + engineLink.pluginStatus
                      : engineLink.pluginStatus
                color: engineLink.pluginCount > 0 ? Theme.ink : Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        // The whole line, wrapped, once opened: it names the folder.
        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: enginePlugins.expanded
            text: engineLink.pluginStatus
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WrapAnywhere
        }

        Repeater {
            model: enginePlugins.expanded ? engineLink.pluginFiles : []

            ColumnLayout {
                id: pluginFile

                required property var modelData

                Layout.fillWidth: true
                spacing: 2

                // A plugin that loaded and then declined to start reads as
                // loaded but stopped, which is not the same as refused.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: pluginFile.modelData.file + "  ·  "
                          + (!pluginFile.modelData.loaded ? pluginFile.modelData.refusal
                             : pluginFile.modelData.running ? "running"
                                                            : "loaded, not running")
                    color: pluginFile.modelData.running ? Theme.ink : Theme.inkWarn
                    font.pixelSize: Theme.sizeSmall
                    font.bold: true
                    elide: Text.ElideRight
                }

                // What the plugin called itself, when it got that far.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: pluginFile.modelData.name.length > 0
                    leftPadding: 12
                    text: pluginFile.modelData.version.length > 0
                          ? pluginFile.modelData.name + " " + pluginFile.modelData.version
                          : pluginFile.modelData.name
                    color: Theme.ink
                    font.family: Theme.monoFont
                    font.pixelSize: Theme.sizeSmall
                    elide: Text.ElideRight
                }

                // The loader's sentence, which says what to do about a refusal.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: !pluginFile.modelData.running
                    leftPadding: 12
                    text: pluginFile.modelData.detail
                    color: Theme.inkDim
                    font.pixelSize: Theme.sizeSmall
                    wrapMode: Text.WordWrap
                }
            }
        }
    }

    // The signal decoders the engine loaded when it started, each with the
    // modes it reads, and every file it refused, with the reason. Laid out
    // like the vocoders above. Shown only when the engine reports a scan, so
    // an older engine has no line here.
    ColumnLayout {
        id: signalDecoders

        property bool expanded: false

        Layout.fillWidth: true
        spacing: 4
        visible: engineLink.connected && engineLink.signalDecoderPluginStatus.length > 0

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RButton {
                flat: true
                ink: Theme.inkDim
                text: "signal decoders"
                iconName: signalDecoders.expanded ? "chevron-down" : "chevron-right"
                label: "signal decoders"
                onClicked: signalDecoders.expanded = !signalDecoders.expanded
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: engineLink.signalDecoderPluginCount > 0
                      ? engineLink.signalDecoderPluginCount + " loaded  \u00b7  "
                        + engineLink.signalDecoderPluginStatus
                      : engineLink.signalDecoderPluginStatus
                color: engineLink.signalDecoderPluginCount > 0 ? Theme.ink : Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        // The whole line, wrapped, once opened: it names the folder.
        Label {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: signalDecoders.expanded
            text: engineLink.signalDecoderPluginStatus
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
            wrapMode: Text.WrapAnywhere
        }

        Repeater {
            model: signalDecoders.expanded ? engineLink.signalDecoderPluginFiles : []

            ColumnLayout {
                id: signalDecoderFile

                required property var modelData

                Layout.fillWidth: true
                spacing: 2

                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: signalDecoderFile.modelData.file + "  \u00b7  "
                          + (signalDecoderFile.modelData.loaded
                             ? "loaded" : signalDecoderFile.modelData.refusal)
                    color: signalDecoderFile.modelData.loaded ? Theme.ink : Theme.inkWarn
                    font.pixelSize: Theme.sizeSmall
                    font.bold: true
                    elide: Text.ElideRight
                }

                // What the plugin called itself, and the modes it reads.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: signalDecoderFile.modelData.loaded
                    leftPadding: 12
                    text: signalDecoderFile.modelData.name
                          + (signalDecoderFile.modelData.version.length > 0
                             ? " " + signalDecoderFile.modelData.version : "")
                          + ", " + signalDecoderFile.modelData.serves
                    color: Theme.ink
                    font.family: Theme.monoFont
                    font.pixelSize: Theme.sizeSmall
                    elide: Text.ElideRight
                }

                // The loader's sentence, which says what to do about a refusal.
                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: !signalDecoderFile.modelData.loaded
                    leftPadding: 12
                    text: signalDecoderFile.modelData.detail
                    color: Theme.inkDim
                    font.pixelSize: Theme.sizeSmall
                    wrapMode: Text.WordWrap
                }
            }
        }
    }

    // What the last open or close said when it refused. Its own row rather
    // than beside the button, because a registry refusal names the backends
    // it does know and that sentence is longer than a status strip.
    StatusChip {
        visible: engineLink.sourceFault.length > 0
        label: "radio refused"
        detail: engineLink.sourceFault
        ink: Theme.inkBad
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: 6
        visible: engineLink.connected && sourceRow.open

        Repeater {
            model: engineLink.sources

            RowLayout {
                id: sourceEntry

                required property var modelData
                required property int index

                Layout.fillWidth: true
                spacing: 8

                Label {
                    text: sourceEntry.index === sourceRow.chosen ? "▸" : " "
                    color: Theme.inkTune
                    font.pixelSize: Theme.sizeBody
                }

                Label {
                    Layout.minimumWidth: 0
                    Layout.fillWidth: true
                    text: (sourceEntry.modelData.label.length > 0
                           ? sourceEntry.modelData.label + "  ·  " : "")
                          + sourceEntry.modelData.displayName
                          + (sourceEntry.modelData.serial.length > 0
                             ? "  ·  serial " + sourceEntry.modelData.serial : "")
                          + (sourceEntry.modelData.length.length > 0
                             ? "  ·  " + sourceEntry.modelData.length : "")
                    // AN UNAVAILABLE BACKEND IS SHOWN AND NOT HIDDEN. A
                    // missing DLL and an unplugged radio are different
                    // problems, and a list that omits both looks identical
                    // to a list with nothing attached.
                    color: sourceEntry.modelData.available ? Theme.ink : Theme.inkDim
                    font.pixelSize: Theme.sizeBody
                    elide: Text.ElideRight

                    MouseArea {
                        anchors.fill: parent
                        enabled: sourceEntry.modelData.available
                        cursorShape: Qt.PointingHandCursor
                        onClicked: sourceRow.chosen = sourceEntry.index
                    }
                }

                Label {
                    Layout.minimumWidth: 0
                    text: sourceEntry.modelData.available
                          ? sourceEntry.modelData.backend
                          : sourceEntry.modelData.unavailable
                    color: sourceEntry.modelData.available
                           ? Theme.inkDim : Theme.inkWarn
                    font.pixelSize: Theme.sizeBody
                    elide: Text.ElideRight
                }
            }
        }

        // The conditions that did not stop the source opening. Each one is
        // the answer to "why is this at the wrong frequency" an hour later:
        // a WAV whose auxi chunk carries no centre, a SigMF sidecar with an
        // empty captures array. A listing that showed only failures would
        // say nothing about any of them.
        Repeater {
            model: sourceRow.picked ? sourceRow.picked.notes : []

            Label {
                required property string modelData

                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: "note: " + modelData
                color: Theme.inkWarn
                font.pixelSize: Theme.sizeBody
                wrapMode: Text.WordWrap
            }
        }

        // THE PICKED DONGLE'S NAME AND SERIAL. A name is kept on this machine
        // by serial; a serial is written into the dongle's own EEPROM, which
        // is what lets two identical dongles be told apart anywhere. Writing
        // needs the source closed, because the engine holds the USB interface.
        RowLayout {
            id: identity

            readonly property var row: sourceRow.picked

            Layout.fillWidth: true
            spacing: 8
            visible: !!identity.row && identity.row.backend === "rtlsdr"

            Label {
                text: "name"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: labelField

                Layout.preferredWidth: 140
                font.pixelSize: Theme.sizeBody
                placeholderText: "e.g. HF dongle"
                text: identity.row ? identity.row.label : ""
                enabled: !!identity.row && identity.row.serial.length > 0
                selectByMouse: true
                onAccepted: engineLink.setRadioLabel(identity.row.serial, text)
            }

            RButton {
                text: "name it"
                iconName: "pencil"
                font.pixelSize: Theme.sizeBody
                enabled: labelField.enabled
                onClicked: engineLink.setRadioLabel(identity.row.serial, labelField.text)
            }

            Label {
                text: "serial"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: serialField

                Layout.preferredWidth: 110
                font.pixelSize: Theme.sizeBody
                placeholderText: identity.row ? identity.row.serial : ""
                selectByMouse: true
            }

            RButton {
                text: "write to dongle"
                iconName: "chip"
                label: "write to dongle"
                tip: engineLink.sourceOpen
                     ? "Close the source first: the engine holds the dongle."
                     : "Writes the serial into the dongle's EEPROM. Unplug and replug it "
                       + "afterwards. Stock dongles all ship as 00000001, which is why "
                       + "two of them cannot be told apart."
                font.pixelSize: Theme.sizeBody
                enabled: !engineLink.sourceOpen && !engineLink.serialWriteBusy
                         && serialField.text.length > 0
                         && engineLink.serialProblem(serialField.text) === ""
                onClicked: engineLink.writeRadioSerial(sourceRow.chosen, serialField.text)
            }

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: serialField.text.length > 0 && engineLink.serialProblem(serialField.text) !== ""
                      ? engineLink.serialProblem(serialField.text)
                      : engineLink.serialWriteText
                color: Theme.inkWarn
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideRight
            }
        }

        // The settings, and only the ones this device has. A control that
        // could never work is not offered, which is the case where a clean
        // refusal is not good enough because the operator has to discover
        // it by trying.
        RowLayout {
            id: sourceSettings

            // sourceRow.picked, not a second lookup. One place decides
            // what "a row is chosen" means, and its note says why that
            // cannot be a `!== null` test.
            readonly property var row: sourceRow.picked

            Layout.fillWidth: true
            spacing: 8
            visible: !!sourceSettings.row

            // A PICKED RADIO FILLS THE BOXES WITH WHAT IT WAS LEFT AT, the
            // owner's request of 2026-10-07: its rate, centre and gain are
            // kept per radio, so picking it again opens it where it was. A
            // radio with no memory, or a file, leaves the boxes as they are.
            // Typing over a box still wins, because the open composes from
            // the boxes.
            Connections {
                target: sourceRow
                function onChosenChanged() {
                    const kept = engineLink.rememberedRadio(sourceRow.chosen)
                    if (!kept.known)
                        return
                    if (kept.centre.length > 0)
                        sourceFreqField.text = kept.centre
                    if (kept.rate.length > 0)
                        sourceRateField.text = kept.rate
                    sourceGainAuto.checked = kept.gainAuto
                    if (kept.gain.length > 0)
                        sourceGainField.text = kept.gain
                }
            }

            Label {
                visible: !!sourceSettings.row && sourceSettings.row.tunable
                text: "centre"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: sourceFreqField

                visible: !!sourceSettings.row && sourceSettings.row.tunable
                Layout.preferredWidth: 120
                font.pixelSize: Theme.sizeBody
                placeholderText: "98.1M"
                selectByMouse: true
            }

            Label {
                text: "rate"
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            RTextField {
                id: sourceRateField

                Layout.preferredWidth: 110
                font.pixelSize: Theme.sizeBody

                // SAMPLES PER SECOND, and the placeholder says so with a
                // unit because the box next to it is a frequency and reads
                // a bare number the other way. engineLink.parseRateHz is
                // what parses this; see frequency_entry.h's BareNumber.
                placeholderText: "2400000 S/s"
                selectByMouse: true
            }

            Label {
                visible: !!sourceSettings.row && sourceSettings.row.hasGain
                text: sourceSettings.row && sourceSettings.row.hasGain
                      ? sourceSettings.row.gainName + " gain" : ""
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
            }

            // GAIN IS A NUMBER AND auto IS A CHECKBOX BESIDE IT, rather
            // than "auto" being the bottom of the slider. They are
            // different requests: a number asks the device for a gain, and
            // auto hands the decision to the tuner's own AGC, which
            // maximises the level at its output and is therefore set by the
            // loudest thing anywhere in the span. Measured on air on
            // 2026-09-20 that put three intermodulation products in the
            // detector's track list at confidence 1.00; README.md carries
            // the measurement and the 5.7 dB it cost the wanted station.
            RTextField {
                id: sourceGainField

                visible: !!sourceSettings.row
                         && sourceSettings.row.hasGain
                         && !sourceGainAuto.checked
                // Room for the figure at 150% display scaling as well.
                Layout.preferredWidth: Math.max(70, contentWidth + leftPadding + rightPadding + 4)
                font.pixelSize: Theme.sizeBody
                placeholderText: "20"
                selectByMouse: true
            }

            RCheckBox {
                id: sourceGainAuto

                visible: !!sourceSettings.row
                         && sourceSettings.row.hasGain
                         && sourceSettings.row.gainHasAuto
                text: "auto"
                font.pixelSize: Theme.sizeBody
            }

            Item { Layout.fillWidth: true }

            // WHAT WILL ACTUALLY BE SENT, before anything is sent.
            // Composed by the same call the button makes, so the line
            // cannot disagree with the request: a preview built separately
            // in QML would be a second copy of every settling rule.
            Label {
                // Filling from a preferred width of nothing, so it gives way. A layout
                // fixes an item that does not fill at its preferred width, which for
                // this text is all of it, and that pushed the whole panel past its
                // edge and over the waterfall.
                Layout.fillWidth: true
                Layout.preferredWidth: 0
                Layout.minimumWidth: 0
                Layout.maximumWidth: 420
                horizontalAlignment: Text.AlignRight
                visible: !!sourceSettings.row
                text: engineLink.composeSourceUri(
                          sourceRow.chosen,
                          sourceFreqField.text,
                          sourceRateField.text,
                          sourceGainField.text,
                          sourceGainAuto.checked)
                color: Theme.inkDim
                font.pixelSize: Theme.sizeSmall
                elide: Text.ElideMiddle
            }

            RButton {
                text: "open"
                font.pixelSize: Theme.sizeBody

                // A TUNABLE DEVICE NEEDS A CENTRE AND THE BUTTON SAYS SO BY
                // BEING DEAD, rather than letting the operator press it and
                // read a refusal.
                //
                // An RTL-SDR opened with no freq= is refused by its own
                // backend, because leaving the tuner where opening it left it
                // means asking it to lock DC, which fails and leaves it
                // unable to tune at all. That refusal is correct and it is
                // still the wrong thing for an operator to discover by
                // pressing a button that looked ready.
                //
                // Only for a device that HAS a tuner. A file and a synthetic
                // scene have no centre to give and no box to give it in.
                enabled: !!sourceSettings.row && sourceSettings.row.available
                         && (!sourceSettings.row.tunable
                             || engineLink.parseHz(sourceFreqField.text) > 0)
                onClicked: engineLink.openSource(
                               engineLink.composeSourceUri(
                                   sourceRow.chosen,
                                   sourceFreqField.text,
                                   sourceRateField.text,
                                   sourceGainField.text,
                                   sourceGainAuto.checked))
            }
        }

        // Why the open button is dead, which is one cause and worth a
        // sentence: a tuner with nowhere to point cannot be opened.
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            visible: !!sourceSettings.row && sourceSettings.row.available
                     && sourceSettings.row.tunable
                     && engineLink.parseHz(sourceFreqField.text) <= 0

            Label {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: "this device needs a centre frequency before it can be opened: "
                      + "opening a tuner with nowhere to point leaves it unable to tune "
                      + "at all afterwards."
                color: Theme.inkDim
                font.pixelSize: Theme.sizeBody
                wrapMode: Text.WordWrap
            }
        }

        // WHAT THE DEVICE ACTUALLY TOOK, which is the fifth of the five
        // conditions docs/rpc.md lists and the one that is deliberately not
        // a wire field.
        //
        // configure() in the RTL-SDR backend reads the achieved rate and
        // centre back from the device and substitutes them for what was
        // asked, which is correct; what nothing states is the DIFFERENCE.
        // It does not need a field, because the asker holds both halves:
        // this window composed the request and EngineInfo carries what the
        // device took. An engine re-deriving a request the client never
        // forgot would be the same number twice, and the one on the wire
        // would be the one that could go stale.
        //
        // Only when they differ, because on a device with a fine enough
        // step they agree and a line saying so is noise. The RTL-SDR's rate
        // comes from a 28.8 MHz clock over an integer and its PLL step is a
        // few hundred hertz, so this is where both show up.
        RowLayout {
            id: sourceTook

            Layout.fillWidth: true
            spacing: 8

            readonly property double askedRate:
                engineLink.parseRateHz(sourceRateField.text)
            readonly property double askedCentre:
                engineLink.parseHz(sourceFreqField.text)

            visible: engineLink.sourceOpen
                     && ((askedRate > 0 && askedRate !== engineLink.sourceRate)
                         || (askedCentre > 0
                             && askedCentre !== engineLink.sourceCenterHz))

            Label {
                Layout.minimumWidth: 0
                Layout.fillWidth: true
                text: {
                    var parts = []
                    if (sourceTook.askedRate > 0
                        && sourceTook.askedRate !== engineLink.sourceRate)
                        parts.push("asked " + sourceTook.askedRate
                                   + " S/s, took " + engineLink.sourceRate)
                    if (sourceTook.askedCentre > 0
                        && sourceTook.askedCentre !== engineLink.sourceCenterHz)
                        parts.push("asked "
                                   + (sourceTook.askedCentre / 1.0e6).toFixed(6)
                                   + " MHz, took "
                                   + (engineLink.sourceCenterHz / 1.0e6).toFixed(6)
                                   + " MHz")
                    return "the device " + parts.join("  ·  ")
                }
                color: Theme.inkWarn
                font.pixelSize: Theme.sizeBody
                elide: Text.ElideRight
            }
        }
    }

    // A recording, beside the radios and always drawn, since choosing one
    // does not need the device listing the radios need. RecordingSection.qml.
    RecordingSection {}
}
