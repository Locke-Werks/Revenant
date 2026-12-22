// The receiver rack: one compact strip per receiver, like the channel strips
// of a mixing console. Each strip carries its receiver's colour, which is the
// colour of its marker on the span and of its band on the ruler.
//
// Up to eight, one per colour. The focused one is the receiver the rest of
// this window is about; a click on another strip focuses that one. The rules
// are models/receiver_rack.h and the wire half is ui/models/rack_link.cpp.
//
// WHAT THIS USED TO SAY: "ONE STRIP TODAY", with solo "drawn and not offered"
// because the client held one receiver per window. It holds a rack now, and
// solo and mute both act.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

ColumnLayout {
    id: rack

    // In the receiver window rather than docked under the span, which decides
    // what the pop button says. See ReceiverPanel.qml.
    property bool poppedOut: false
    signal popToggled()

    // An entry with every field a strip reads, for a strip with no receiver.
    readonly property var blank: ({
        "key": 0, "slot": 0, "colour": "#000000", "label": "", "mode": "",
        "frequencyHz": 0, "lowHz": 0, "highHz": 0, "levelDbfs": -200,
        "focused": false, "pending": true, "refused": false, "refusal": "",
        "muted": false, "solo": false,
        "heard": false, "gain": 0, "gainText": "",
        "adopted": false, "owner": ""
    })

    spacing: 8

    // Words beside the header's icons only where the rack is wide enough
    // for them, which is the one-column arrangement. Beside the receiver
    // the rack is 260 to 320 wide, and at 150% the labels pushed the row
    // past the rack's edge; their names are in the hovers either way.
    readonly property bool roomy: width >= 380

    // Each receiver as a pill, its number, mode and frequency, wrapped across
    // the rack, rather than a strip with its meter and gain: for a rack kept
    // small beside the span. Remembered across runs.
    readonly property bool pills: receiverPlacement.rackPills

    RowLayout {
        Layout.fillWidth: true
        spacing: 6

        Label {
            text: "receivers"
            color: Theme.inkDim
            font.pixelSize: Theme.sizeSmall
            font.bold: true
        }

        Label {
            visible: engineLink.rackCount > 0
            text: String(engineLink.rackCount)
            color: Theme.inkOff
            font.pixelSize: Theme.sizeSmall
        }

        Item { Layout.fillWidth: true }

        // Automatic digital voice receivers: one on every P25, DMR, D-STAR,
        // TETRA or M17 signal the detector verifies, kept for the session.
        // models/dv_spawn.h has the rule.
        RButton {
            flat: true
            checkable: true
            checked: engineLink.autoDv
            text: "auto DV"
            iconName: "wave"
            label: rack.roomy ? "auto DV" : ""
            ink: Theme.inkDim
            enabled: engineLink.sourceOpen
            onClicked: engineLink.autoDv = !engineLink.autoDv
            tip: "auto DV: " + (engineLink.autoDv
                 ? "opening a receiver on every digital voice signal found; a receiver you remove stays removed"
                 : "open a receiver on every P25, DMR, D-STAR, TETRA and M17 signal the detector finds, and keep it")
        }

        // The same for analog voice: one on every AM, NFM, USB or LSB signal
        // the engine both names and hears somebody talking on.
        // models/voice_spawn.h has the rule. Either switch, or both.
        RButton {
            flat: true
            checkable: true
            checked: engineLink.autoVoice
            text: "auto voice"
            iconName: "voice"
            label: rack.roomy ? "auto voice" : ""
            ink: Theme.inkDim
            enabled: engineLink.sourceOpen
            onClicked: engineLink.autoVoice = !engineLink.autoVoice
            tip: "auto voice: " + (engineLink.autoVoice
                 ? "opening a receiver on every analog signal with speech on it; a receiver you remove stays removed"
                 : "open a receiver on every AM, NFM, USB and LSB signal the engine hears speech on, and keep it")
        }

        // The key table's "put a new receiver on the span centre", for a
        // mouse. The span's double click is the other way to add one.
        RButton {
            flat: true
            text: "add a receiver"
            iconName: "plus"
            ink: Theme.inkDim
            enabled: engineLink.sourceOpen && !engineLink.rackFull
            onClicked: engineLink.addReceiver((engineLink.viewLowHz + engineLink.viewHighHz) / 2, "")
            tip: (engineLink.rackFull ? "the rack holds 64"
                                      : "a new receiver on the span centre")
                 + "  " + KeyMap.keysText("receiver.add")
        }

        // Every receiver at once. Turns auto DV and auto voice off as well, or
        // they would open theirs again at the next pass.
        RButton {
            flat: true
            text: "clear all"
            iconName: "trash"
            label: rack.roomy ? "clear all" : ""
            ink: Theme.inkDim
            enabled: engineLink.rackClearable || engineLink.autoDv || engineLink.autoVoice
            onClicked: engineLink.clearReceivers()
            tip: "clear all: " + (engineLink.autoDv
                 ? "remove every receiver and turn auto DV" + (engineLink.autoVoice ? " and auto voice" : "")
                   + " off; the trunk tracker stays held until auto DV is turned on and off again"
                 : engineLink.autoVoice ? "remove every receiver and turn auto voice off"
                 : "remove every receiver the rack can remove")
        }

        // Out into a window of their own, for a second screen, or back into
        // the main window. The window's close button docks them as well.
        RButton {
            flat: true
            checkable: true
            checked: rack.pills
            text: rack.pills ? "show strips" : "show pills"
            iconName: "list"
            ink: Theme.inkDim
            onClicked: receiverPlacement.rackPills = !receiverPlacement.rackPills
            tip: rack.pills ? "show each receiver as a strip with its meter and gain"
                            : "show each receiver as a pill, so the rack fits in a small pane"
        }

        RButton {
            flat: true
            text: rack.poppedOut ? "dock" : "pop out"
            iconName: rack.poppedOut ? "dock" : "popout"
            ink: Theme.inkDim
            onClicked: rack.popToggled()
            tip: (rack.poppedOut ? "put the receivers back in the main window"
                                 : "move the receivers into a window of their own")
                 + "  " + KeyMap.keysText("window.pop")
        }
    }

    // No receiver. Said where the strips would be, with the way to make one,
    // and that none are kept across a restart.
    Label {
        Layout.fillWidth: true
        visible: engineLink.rackCount === 0
        text: UiRules.rackEmptyText()
        color: Theme.inkDim
        font.pixelSize: Theme.sizeBody
        wrapMode: Text.WordWrap
    }

    // What the rack has to say that no strip carries: a receiver the engine
    // let go, an add the engine refused, a double click on a full rack.
    Label {
        Layout.fillWidth: true
        visible: text.length > 0
        text: engineLink.receiverGoneText.length > 0 ? engineLink.receiverGoneText
                                                    : engineLink.rackNote
        color: Theme.inkWarn
        font.pixelSize: Theme.sizeSmall
        wrapMode: Text.WordWrap
    }

    // The strips, scrolled when eight do not fit the window's height.
    Flickable {
        id: wheelView1
        SmoothWheel { flick: wheelView1 }
        Layout.fillWidth: true
        Layout.fillHeight: true
        visible: !rack.pills
        contentHeight: strips.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: RScrollBar {}

        ColumnLayout {
            id: strips
            width: parent.width
            spacing: 6

            // A fixed 64, the rack's limit, with the strips past rackCount
            // hidden. Not the list, so a strip is not rebuilt each time a level
            // arrives, which is several times a second and would drop a gain
            // slider out from under the pointer mid-drag. Not rackCount either:
            // a Repeater whose integer model changes destroys and recreates
            // every delegate, and auto DV opening or handing back one receiver
            // then rebuilt all of them on the GUI thread, 40 to 120 ms with
            // thirty in the rack, which stalled the span displays.
            // None while the rack shows pills, which otherwise kept all 64
            // strips binding every update behind them.
            Repeater {
                model: rack.pills ? 0 : 64

                ReceiverStrip {
                    required property int index
                    Layout.fillWidth: true
                    visible: index < engineLink.rackCount

                    // The blank covers the one turn of the event loop between
                    // a strip going and the Repeater dropping its delegate.
                    entry: engineLink.rackEntries[index] || rack.blank
                }
            }
        }
    }

    // Which click does what, where the operator reads about receivers. The
    // short form; the full sentence is the ruler's tooltip.
    // The pills. A click focuses the receiver, as a click on its strip does.
    Flickable {
        id: wheelView2
        SmoothWheel { flick: wheelView2 }
        Layout.fillWidth: true
        Layout.fillHeight: true
        visible: rack.pills
        contentHeight: pillFlow.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: RScrollBar {}

        Flow {
            id: pillFlow
            width: parent.width
            spacing: 6

            Repeater {
                model: rack.pills ? engineLink.rackCount : 0

                Rectangle {
                    id: pill

                    required property int index
                    readonly property var entry: engineLink.rackEntries[index] || rack.blank
                    readonly property color tint: entry.colour

                    width: pillRow.implicitWidth + 16
                    height: 26
                    radius: 13
                    color: entry.focused ? Qt.rgba(tint.r, tint.g, tint.b, 0.22) : Theme.panelSolid
                    border.width: entry.focused ? 2 : 1
                    border.color: Qt.rgba(tint.r, tint.g, tint.b, entry.muted ? 0.35 : 0.8)
                    opacity: entry.muted ? 0.6 : 1

                    Row {
                        id: pillRow
                        anchors.centerIn: parent
                        spacing: 6

                        Label {
                            anchors.verticalCenter: parent.verticalCenter
                            text: pill.entry.label
                            color: pill.tint
                            font.pixelSize: Theme.sizeSmall
                            font.bold: true
                        }
                        Label {
                            anchors.verticalCenter: parent.verticalCenter
                            text: UiRules.modeLabel(pill.entry.mode).toUpperCase()
                            color: Theme.inkDim
                            font.pixelSize: Theme.sizeSmall
                        }
                        Readout {
                            anchors.verticalCenter: parent.verticalCenter
                            widest: "0000.000000"
                            text: (pill.entry.frequencyHz / 1.0e6).toFixed(6)
                            color: pill.entry.pending || pill.entry.refused ? Theme.inkDim : Theme.ink
                        }
                    }

                    // The level, as a line along the pill's foot.
                    Rectangle {
                        anchors.left: parent.left
                        anchors.bottom: parent.bottom
                        anchors.leftMargin: 10
                        anchors.bottomMargin: 3
                        height: 2
                        width: (parent.width - 20) * UiRules.meterFraction(pill.entry.levelDbfs)
                        color: pill.entry.heard ? pill.tint : Theme.inkOff
                    }

                    MouseArea {
                        anchors.fill: parent
                        onClicked: engineLink.focusReceiver(pill.entry.key)
                    }
                }
            }
        }
    }

    Label {
        Layout.fillWidth: true
        visible: engineLink.rackCount > 0
        text: UiRules.spanClickHintShort()
        color: Theme.inkOff
        font.pixelSize: Theme.sizeSmall
        wrapMode: Text.WordWrap
    }
}
