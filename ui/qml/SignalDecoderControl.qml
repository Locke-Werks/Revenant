// The signal decoder on the focused receiver: its switch, whether it has the
// signal, which program is playing, and what the station says.
//
// In the audio section because the decoder's audio plays in place of the
// receiver's own. Drawn only where a loaded plugin reads the receiver's mode;
// models/signal_decoder.h has the rule and every word here.
//
// NOTHING HERE WIDENS THE PANE. A pane keeps the widest its content has asked
// for, so every line of text asks for no width and takes what there is, and
// elides. Text off the air is drawn as plain text.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

ColumnLayout {
    id: decoder

    readonly property color tint: Theme.receiverColour(engineLink.focusedSlot)

    // A line of text that asks for no width and is not there when empty.
    component Line: Label {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.preferredWidth: 0
        visible: text.length > 0
        textFormat: Text.PlainText
        color: Theme.ink
        font.pixelSize: Theme.sizeBody
        elide: Text.ElideRight
    }

    spacing: 4

    RowLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        spacing: 8

        // The plugin's own name, cut at a width a long one cannot pass.
        RButton {
            Layout.minimumWidth: 40
            Layout.maximumWidth: 180
            flat: true
            checkable: true
            checked: engineLink.signalDecoderOn
            text: engineLink.signalDecoderName
            tint: decoder.tint
            ink: Theme.inkDim
            font.bold: true
            onClicked: engineLink.signalDecoderOn = !engineLink.signalDecoderOn
        }

        StatusChip {
            visible: engineLink.signalDecoderOn
            label: engineLink.signalDecoderLockText
            detail: engineLink.signalDecoderLockDetail
            widest: "starting"
            ink: engineLink.signalDecoderLocked ? decoder.tint : Theme.inkDim
        }

        Item { Layout.fillWidth: true }
    }

    RComboBox {
        id: programBox

        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.preferredWidth: 0
        Layout.maximumWidth: 320
        visible: engineLink.signalDecoderOn && engineLink.signalDecoderPrograms.length > 1
        model: engineLink.signalDecoderPrograms
        textRole: "name"
        Accessible.name: "program"
        onActivated: (index) => {
            const picked = engineLink.signalDecoderPrograms[index]
            if (picked !== undefined)
                engineLink.selectSignalProgram(picked.id)
        }

        // Written rather than bound, and again when the list is replaced, for
        // the reasons the output menu in AudioPane.qml gives.
        Binding {
            target: programBox
            property: "currentIndex"
            value: engineLink.signalDecoderProgramIndex
            restoreMode: Binding.RestoreNone
        }
        onModelChanged: currentIndex = engineLink.signalDecoderProgramIndex
        onCountChanged: currentIndex = engineLink.signalDecoderProgramIndex
    }

    Line {
        text: engineLink.signalDecoderStation
        font.bold: true
    }

    Line {
        text: engineLink.signalDecoderTrack
    }

    // A fault outranks a note. It stays after the decoder went off by itself,
    // since that is when it has something to explain. The whole sentence is on
    // hover.
    Line {
        id: said

        readonly property bool bad: engineLink.signalDecoderFault.length > 0

        text: bad ? engineLink.signalDecoderFault : engineLink.signalDecoderNote
        color: bad ? Theme.inkWarn : Theme.inkDim
        font.pixelSize: Theme.sizeSmall

        HoverHandler { id: saidHover }

        Tip {
            visible: saidHover.hovered && said.truncated
            text: said.text
        }
    }
}
