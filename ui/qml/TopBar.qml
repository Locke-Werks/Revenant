// The one strip of chrome above the span: tuning on the left, and on the
// right the handful of things an operator reaches for less often, each of
// which opens a panel over the span rather than a row under the bar.
//
// WHY THE REST OF THE OLD COLUMN IS NOT HERE. The window used to stack
// twenty-odd rows above the spectrum, each drawn whenever its condition held,
// and the spectrum got whatever height was left. The owner's words for it on
// 2026-09-22 were cluttered and confusing, against a design brief of
// "intuitive but not simple, powerful but not overwhelming". So the rows are
// now one gesture away instead of always present: the radio and the frequency
// manager in panels, the diagnostics behind the status pill, and each fault
// once, either named by the pill or as a chip beside it. The gain and the
// detector's settings are in the control row under this bar, ControlRow.qml.
//
// WHAT THE END OF THAT SENTENCE USED TO SAY: "the radio, the detection
// thresholds and the frequency manager in panels, the diagnostics behind the
// status pill, and faults in a banner that exists only while they do." The
// banner showed each fault as a chip under the bar while the pill named the
// first of them beside the receivers button, so the owner saw "receiver let
// go" twice; on 2026-09-23 the banner's row became the control row and the
// chips came up here.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

Rectangle {
    id: bar

    // The radio's dial and the digit the tuning keys step, for Commands.qml.
    readonly property alias tuneDial: tuneBar.dial
    property int tuneDigit: -1

    // Whether the capture button is on the bar, for its key in Commands.qml.
    readonly property bool captureOffered: captureButton.visible

    // Opens one of the bar's panels by name, or closes it if it is open, the
    // way its button does. The keys reach the panels through this. "phones" is
    // the settings with that section brought to the top.
    function togglePanel(name) {
        if (name === "phones") {
            settingsPanel.toPhones = true
            settingsPanel.open()
            return
        }
        const panel = name === "radio" ? radioPanel
                    : name === "memories" ? memoriesPanel
                    : name === "settings" ? settingsPanel
                    : name === "capture" ? capturePanel
                    : null
        if (panel === null)
            return
        if (panel.opened)
            panel.close()
        else
            panel.open()
    }

    readonly property var status: UiRules.status({
        "connected": engineLink.connected,
        "engineStarting": engineLink.engineStarting,
        "engineRunning": engineLink.engineRunning,
        "replay": String(engineLink.openedSource.uri || "").startsWith("capture:"),
        "sourceOpen": engineLink.sourceOpen,
        "sourceBehind": engineLink.sourceBehind,
        "frontEndFault": engineLink.frontEndFault,
        "detectionFault": engineLink.detectionFault.length > 0,
        "tuneFault": engineLink.tuneFault.length > 0,
        "sourceFault": engineLink.sourceFault.length > 0,
        "receiverGone": engineLink.receiverGoneText.length > 0,
        "clamped": engineLink.clamped,
        "stranded": engineLink.strandedReceiverText.length > 0,
        "framesDroppedByEngine": engineLink.framesDroppedByEngine,
        "frameRate": engineLink.frameRate
    })

    // The sentence behind a notice, by the label models/status_summary.h
    // gives it: the engine's or this client's own words, verbatim, which the
    // pill carries on hover when it names the notice and a chip carries when
    // it does not. Empty for a headline with no sentence of its own.
    function noticeDetail(label) {
        switch (label) {
        case "no engine":
            // An engine this window started and lost says why in its own
            // words, which outrank the connection's: "waiting for an engine"
            // under an engine that exited with a reason is the wrong news.
            if (engineLink.engineStartText.length > 0)
                return engineLink.engineStartText
            return engineLink.errorText.length > 0
                   ? engineLink.errorText
                   : "waiting for an engine at " + engineLink.endpoint
        case "engine starting":
            return engineLink.engineStartText
        case "front end overloaded":
            return engineLink.frontEndText
        case "source behind":
            return engineLink.pacingText
        case "detector refused":
            return engineLink.detectionFault
        case "radio refused":
            return engineLink.sourceFault
        case "tune refused":
            return engineLink.tuneFault
        case "receiver let go":
            return engineLink.receiverGoneText
        }
        return ""
    }

    // A refusal of something the operator asked for is a warning; the rest
    // mean the picture is not the radio's. The same inks the strip used.
    function noticeInk(label) {
        return label === "tune refused" || label === "receiver let go"
               || label === "engine starting"
               ? Theme.inkWarn : Theme.inkBad
    }

    // An engine this window started has no source and nothing remembered to
    // open on it, or the radio remembered was refused: the radio panel opens
    // so the person picks one. SourcePicker.qml opens its device list on the
    // same signal. See EngineLink::consider_last_source.
    Connections {
        target: engineLink
        function onSourcePickerWanted() {
            if (!radioPanel.opened)
                radioPanel.open()
        }

        // And closed when the engine goes. Everything in the picker is hidden
        // without a connection, so a panel left open drew an empty frame over
        // the span, which was seen on the staged payload with the engine
        // killed under a panel this window had opened by itself.
        function onConnectionChanged() {
            if (!engineLink.connected && radioPanel.opened)
                radioPanel.close()
        }
    }

    implicitHeight: 52
    color: Theme.panelSolid

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Theme.border
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 12
        anchors.rightMargin: 12
        spacing: 12

        TuneBar {
            id: tuneBar
            Layout.minimumWidth: 0
            Layout.maximumWidth: room
            // The bar less its margins, the gap and the buttons on the right.
            room: Math.max(0, bar.width - 24 - 2 * 12 - rightGroup.implicitWidth)
            keyDigit: bar.tuneDigit
        }

        // While there is no engine the tuning controls are hidden, and the
        // bar says what it is waiting for in their place: an engine this
        // window is starting, the reason one it started has gone, or any
        // engine at the address. Elided, because the reason is the engine's
        // own sentence and has no length limit; the pill carries it whole on
        // hover.
        Label {
            visible: !engineLink.connected
            Layout.minimumWidth: 0
            Layout.fillWidth: true
            text: engineLink.engineStartText.length > 0
                  ? engineLink.engineStartText
                  : "waiting for an engine at " + engineLink.endpoint
            elide: Text.ElideRight
            color: engineLink.engineStartFailed ? Theme.inkBad : Theme.inkWarn
            font.pixelSize: Theme.sizeTitle
            font.bold: true
        }

        Item { Layout.fillWidth: true }

        // The bar's buttons and chips, held at their full width. A narrow
        // window takes the room out of the tuning row instead, which drops its
        // hint and its band shortcuts first; squeezing these drew them on top
        // of one another at 1280 wide.
        RowLayout {
            id: rightGroup
            spacing: 12
            // Less the room the status pill can give up, which it gives before
            // anything here overlaps.
            Layout.minimumWidth: implicitWidth
                                 - Math.max(0, pill.Layout.preferredWidth - pill.Layout.minimumWidth)

            // The frequency manager. Shown with no engine too: the memories are
            // a file on this machine, and importing, editing and exporting them
            // need no radio.
            RButton {
                id: memoriesButton
                flat: true
                text: "memories"
                iconName: "bookmark"
                ink: Theme.inkDim
                onClicked: memoriesPanel.opened ? memoriesPanel.close() : memoriesPanel.open()

                // Each of the bar's buttons names its key on hover, so the keys
                // are found where the mouse already is.
                tip: memoriesPanel.opened ? ""
                     : "the frequency manager  " + KeyMap.keysText("panel.memories")

                // Wider than the bar's other panels, so it is kept inside the
                // window's left edge as well as opening leftwards from the button:
                // the bar starts at the window's edge, so the button's x in the
                // row plus the row's margin is its distance from that edge.
                Popover {
                    id: memoriesPanel
                    parent: memoriesButton
                    x: Math.max(8 - memoriesButton.x - 12, memoriesButton.width - width)
                    onOpened: memoriesView.opened()

                    FrequencyManagerPanel {
                        id: memoriesView
                        Layout.preferredWidth: Math.min(900, bar.width - 40)
                        popover: memoriesPanel
                    }
                }
            }

            // The rolling capture's recent hits. Only while the engine keeps a
            // capture, or while one of its hits is replaying so the list stays
            // reachable after the radio closed; an engine with no capture has
            // nothing to browse and the bar says nothing about it.
            RButton {
                id: captureButton
                flat: true
                text: "capture"
                iconName: "record"
                ink: Theme.inkDim
                visible: engineLink.connected
                         && (engineLink.captureText !== ""
                             || String(engineLink.openedSource.uri || "").startsWith("capture:"))
                onClicked: capturePanel.opened ? capturePanel.close() : capturePanel.open()

                tip: capturePanel.opened ? ""
                     : "what the capture caught  " + KeyMap.keysText("panel.capture")

                Popover {
                    id: capturePanel
                    parent: captureButton
                    solid: true
                    onOpened: captureView.opened()

                    CapturePanel {
                        id: captureView
                        backToRadio: function() {
                            capturePanel.close()
                            radioPanel.open()
                        }
                    }
                }
            }

            // Burst timeline (feature #4): opens BurstWindow.qml, which
            // Main.qml holds as burstWindow.
            RButton {
                flat: true
                text: "bursts"
                ink: Theme.inkDim
                visible: engineLink.connected
                onClicked: burstWindow.toggle()

                Tip {
                    visible: parent.hovered
                    text: "every transmission, a lane per frequency  Ctrl+Shift+B"
                }
            }

            RButton {
                id: radioButton
                flat: true
                text: engineLink.sourceOpen ? "radio" : "radio: none open"
                iconName: "antenna"
                label: text
                ink: engineLink.sourceOpen ? Theme.inkDim : Theme.inkWarn
                visible: engineLink.connected
                onClicked: radioPanel.opened ? radioPanel.close() : radioPanel.open()
                tip: radioPanel.opened ? ""
                     : "choose a radio or open a recording  " + KeyMap.keysText("panel.radio")

                Popover {
                    id: radioPanel
                    parent: radioButton
                    // Rows of status text (calibration, vocoders, plugins, the
                    // device list), which read as written over the waterfall
                    // when the spectrum shows through them.
                    solid: true
                    SourcePicker {}
                }
            }

            // The application's settings. Shown with no engine too: the band plan
            // needs none, and the detector's values are kept on this machine.
            // Modal, unlike the bar's other panels, because it is a place to
            // change things and not something to glance at over the span.
            RButton {
                id: settingsButton
                flat: true
                text: "settings"
                iconName: "gear"
                ink: Theme.inkDim
                onClicked: settingsPanel.opened ? settingsPanel.close() : settingsPanel.open()
                tip: settingsPanel.opened ? ""
                     : "detection, band plan and speech settings  "
                       + KeyMap.keysText("panel.settings")

                Popover {
                    id: settingsPanel
                    parent: settingsButton
                    modal: true
                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside

                    property bool toPhones: false
                    onOpened: {
                        settingsView.sync()
                        settingsFlick.onPhones = toPhones
                        settingsFlick.keepPhones()
                        toPhones = false
                    }

                    // Scrolled, because the sections together are taller than
                    // an 800-pixel window and the last of them, the capture,
                    // would otherwise sit off the bottom where nothing reaches.
                    Flickable {
                        id: settingsFlick
                        SmoothWheel {
                            flick: settingsFlick
                            onScrolled: settingsFlick.onPhones = false
                        }

                        // The phones section held at the top until somebody
                        // scrolls. It is the last one and grows as the gateway
                        // answers and a code is shown, which otherwise happens
                        // below the edge.
                        property bool onPhones: false
                        readonly property bool codeShown: phones.pairing === "showing"
                        function keepPhones() {
                            if (onPhones)
                                contentY = Math.max(0, Math.min(settingsView.phonesTop,
                                                                contentHeight - height))
                        }
                        onCodeShownChanged: {
                            if (codeShown)
                                onPhones = true
                            keepPhones()
                        }
                        onContentHeightChanged: keepPhones()
                        onHeightChanged: keepPhones()
                        onMovementStarted: onPhones = false

                        Layout.preferredWidth: settingsView.implicitWidth + 14
                        Layout.preferredHeight: Math.min(
                            settingsView.implicitHeight,
                            Overlay.overlay ? Overlay.overlay.height - 90 : 700)
                        clip: true
                        contentWidth: width
                        contentHeight: settingsView.implicitHeight
                        boundsBehavior: Flickable.StopAtBounds
                        ScrollBar.vertical: RScrollBar {}

                        SettingsPanel {
                            id: settingsView
                            width: settingsFlick.width - 14
                        }
                    }
                }
            }

            // WHAT STOOD HERE: the receivers button, which hid or showed them.
            // Taken out on 2026-11-09 at the owner's word once every pane could
            // be collapsed to its strip; Ctrl+R still hides and shows them.

            // SPEECH TO TEXT: the engine's one switch, the owner's decision of
            // 2026-10-03, beside the receivers because it acts on every one of
            // them, and independent of the rack's auto DV, which only opens
            // receivers. The engine's switch is shared by every session, so this
            // is drawn from what the engine reports; models/transcription.h has
            // what the chip beside it says. Greyed with its reason on hover for an
            // engine that does not transcribe, rather than hidden, so the operator
            // can find out why.
            RButton {
                id: speechButton
                flat: true
                checkable: true
                visible: engineLink.connected
                checked: engineLink.transcriptionOn
                text: "speech"
                iconName: "captions"
                label: "speech"
                ink: engineLink.transcriptionOffered ? Theme.inkDim : Theme.inkOff
                onClicked: engineLink.toggleTranscription()
                tip: !engineLink.transcriptionOffered
                     ? engineLink.transcriptionDetail
                     : (engineLink.transcriptionOn ? "turn speech to text off  "
                                                    : "turn speech to text on  ")
                       + KeyMap.keysText("transcription.toggle")
                       + "\nWhile it is on the engine transcribes every receiver that makes "
                       + "speech: digital voice by call, analogue by squelch, wfm only where "
                       + "a receiver is chosen in. The text is drawn on the waterfall beside "
                       + "its receiver and goes into the decode log. The first time it goes "
                       + "on the engine downloads its speech model, about 1.6 GB."
            }

            // The model's download, its loading, a failure, or the queue, in a
            // word or two with the engine's sentence on hover. Nothing while
            // there is nothing to say.
            StatusChip {
                visible: engineLink.connected && engineLink.transcriptionOffered
                         && engineLink.transcriptionLabel.length > 0
                label: engineLink.transcriptionLabel
                detail: engineLink.transcriptionDetail
                ink: engineLink.transcriptionTone === "busy" ? Theme.accent
                     : engineLink.transcriptionTone === "bad" ? Theme.inkBad
                     : Theme.inkDim
            }

            // Every notice the pill does not name, each a chip with its sentence
            // verbatim on hover; see controls/StatusChip.qml. The pill names the
            // first and these are the rest, so no notice is on screen twice.
            Repeater {
                model: bar.status.chips

                StatusChip {
                    required property string modelData

                    label: modelData
                    detail: bar.noticeDetail(modelData)
                    ink: bar.noticeInk(modelData)
                }
            }

            // The one removal an add answers. A retune that moved a receiver to a
            // place in its channel needing a different filter was refused only
            // because the engine builds a new filter for a new receiver, so this
            // puts one back at the frequency it was on, in the same mode. Offered
            // for nothing else, because anything else would be refused again; see
            // receiver_can_come_back in models/receiver_gone.h. A chip that acts,
            // not a dialog: the sentence beside it is the question. Beside the
            // "receiver let go" notice, which is the pill or the chip before it.
            StatusChip {
                visible: engineLink.receiverGoneText.length > 0 && engineLink.receiverComebackHz > 0
                label: "add it back"
                detail: "Adds a receiver again on the frequency the retune let go, in the same mode. "
                        + "The engine builds the filter its new place in the channel needs."
                ink: Theme.inkWarn

                Accessible.role: Accessible.Button
                Accessible.name: "add the receiver back"

                TapHandler {
                    onTapped: engineLink.addGoneReceiverBack()
                }
            }

            // The status pill: a dot and a word or two, and everything behind it
            // in the drawer. models/status_summary.h decides what it says. When it
            // names a notice it is that notice's chip too: the sentence is on its
            // hover and no chip repeats it.
            RButton {
                id: pill

                readonly property color level: bar.status.level >= 3 ? Theme.inkBad
                                              : bar.status.level === 2 ? Theme.inkWarn
                                              : bar.status.level === 1 ? Theme.ink
                                              : Theme.accent

                flat: true
                leftPadding: 22
                alignment: Text.AlignLeft

                // As wide as the longest headline, so the buttons to its left do
                // not move each time the rate's digits change. Only preferred:
                // at 150% scaling that width is a slice the bar does not have,
                // and an elided headline still has its sentence on hover.
                Layout.preferredWidth: widest.advanceWidth + 36
                Layout.minimumWidth: 60
                text: bar.status.headline
                ink: bar.status.level >= 2 ? pill.level : Theme.inkDim
                onClicked: drawer.opened ? drawer.close() : drawer.open()

                Tip {
                    visible: pill.hovered && !drawer.opened
                    delay: 250
                    text: {
                        const sentence = bar.noticeDetail(bar.status.headline)
                        return sentence.length > 0 ? sentence : "the engine's status, and the drawer"
                    }
                }

                TextMetrics {
                    id: widest
                    font: pill.font
                    text: "front end overloaded"
                }

                Rectangle {
                    x: 9
                    anchors.verticalCenter: parent.verticalCenter
                    width: 7
                    height: 7
                    radius: 3.5
                    color: pill.level
                }

                Popover {
                    id: drawer
                    parent: pill
                    width: 820
                    StatusDrawer {
                        Layout.fillWidth: true
                    }
                }
            }
        }
    }
}
