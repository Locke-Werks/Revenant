// Phones and tablets: pairing one with this computer, the ones already paired,
// and what stands in the way of either. A section of the settings window, and
// the whole of the window `revenant-ui --pair` opens.
//
// Everything here is models/phones_link.h's, the context property `phones`,
// which talks to revenant-gateway and never to the engine, so nothing in this
// file may read engineLink: the pairing window has none.
//
// On screen is what connects it. Closing the settings, or the window, hides
// this item, and that closes the pipe and cancels a code still showing.
//
// Device names are drawn as plain text. Another program chose them, and a
// label left to guess would read markup in one.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Revenant

ColumnLayout {
    id: panel

    // The rows being renamed and asked about, by device, so that neither
    // moves to another device when the list changes under it.
    property string renaming: ""
    property string revoking: ""

    spacing: 10

    Binding {
        target: phones
        property: "watching"
        value: panel.visible
    }

    onVisibleChanged: {
        panel.renaming = ""
        panel.revoking = ""
    }

    component Words: Label {
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        color: Theme.inkDim
        font.pixelSize: Theme.sizeSmall
    }

    // Something in the way, and the one thing that clears it.
    component Notice: Rectangle {
        id: notice

        property string heading
        property string body
        property string problem
        property string action
        property bool busy: false
        property color tone: Theme.inkWarn
        signal acted()

        Layout.fillWidth: true
        implicitHeight: noticeColumn.implicitHeight + 20
        implicitWidth: 300
        radius: Theme.radius
        color: Theme.control
        border.width: 1
        border.color: Theme.border

        Rectangle {
            width: 3
            radius: 1.5
            anchors { left: parent.left; top: parent.top; bottom: parent.bottom; margins: 4 }
            color: notice.tone
        }

        ColumnLayout {
            id: noticeColumn
            anchors { left: parent.left; right: parent.right; top: parent.top
                      leftMargin: 16; rightMargin: 10; topMargin: 10 }
            spacing: 6

            Words {
                text: notice.heading
                color: Theme.ink
                font.pixelSize: Theme.sizeBody
                font.bold: true
            }
            Words {
                visible: text.length > 0
                text: notice.body
            }
            Words {
                visible: text.length > 0
                text: notice.problem
                color: Theme.inkBad
            }
            RButton {
                visible: notice.action.length > 0
                Layout.topMargin: 2
                enabled: !notice.busy
                text: notice.action
                onClicked: notice.acted()
            }
        }
    }

    // ------------------------------------------------------------------
    // What stands in the way
    // ------------------------------------------------------------------

    Words {
        visible: phones.notice === "connecting"
        text: "Looking for the gateway."
    }

    Notice {
        visible: phones.notice === "missing"
        heading: "The gateway is not installed"
        body: "Phones and tablets reach the radio through revenant-gateway.exe, which belongs "
              + "beside this program and is not there. Installing Revenant again puts it back."
    }

    Notice {
        visible: phones.notice === "notRunning" || phones.notice === "starting"
        heading: phones.notice === "starting" ? "Starting the gateway"
                                              : "The gateway is not running"
        body: "Phones and tablets reach the radio through it. It runs in the background, whether "
              + "or not this window is open."
        problem: phones.startProblem
        action: phones.notice === "starting" ? "starting" : "start it"
        busy: phones.notice === "starting"
        onActed: phones.startGateway()
    }

    Notice {
        visible: phones.notice === "refused"
        tone: Theme.inkBad
        heading: "The gateway did not prove to be yours"
        body: "Something answers in its place, and it is not a program this Windows account "
              + "started the ordinary way. It may be another account's, or running as "
              + "administrator. Nothing it says is shown here."
    }

    Notice {
        visible: phones.notice === "noAddress"
        heading: "The gateway has no address to listen on"
        body: "Most often Windows has this network set to Public, and the gateway stays off "
              + "networks marked that way. If this is your own network, set it to Private: "
              + "Windows Settings, Network and internet, then the network's properties. With no "
              + "network connected there is nothing to listen on either."
    }

    Notice {
        visible: phones.notice === "firewallMissing"
        heading: "Windows Firewall is in the way"
        body: phones.firewallText + " Adding the rule asks for an administrator."
        problem: phones.firewallProblem
        action: phones.firewallBusy ? "waiting for Windows" : "add the rule"
        busy: phones.firewallBusy
        onActed: phones.addFirewallRule()
    }

    Notice {
        visible: phones.notice === "firewallUnread"
        heading: "The firewall rules could not be read"
        body: phones.firewallText
    }

    // ------------------------------------------------------------------
    // Pairing
    // ------------------------------------------------------------------

    RButton {
        visible: phones.connected && phones.pairing === "none"
        enabled: phones.canPair
        iconName: "plus"
        label: "pair a device"
        text: "pair a device"
        onClicked: phones.pair()
    }

    Words {
        visible: phones.pairing === "starting"
        text: "Asking the gateway for a code."
    }

    GridLayout {
        id: card

        // Beside the code where there is room for the words, under it where
        // there is not.
        readonly property bool wide: panel.width >= qrPlate.implicitWidth + 200

        visible: phones.pairing === "showing"
        Layout.fillWidth: true
        columns: wide ? 2 : 1
        columnSpacing: 16
        rowSpacing: 12

        QrItem {
            id: qrPlate

            // Four pixels a module for a version 15 code at 100%, and five
            // for a version 10.
            implicitWidth: 344
            implicitHeight: 344
            Layout.alignment: card.wide ? Qt.AlignLeft | Qt.AlignTop : Qt.AlignHCenter
            text: phones.pairingUrl

            Accessible.role: Accessible.Graphic
            Accessible.name: "Pairing QR code"
            Accessible.description: "Scan it with the phone or tablet, or use copy link."
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignTop
            spacing: 8

            Words {
                text: "Scan this with the phone or tablet"
                color: Theme.ink
                font.pixelSize: Theme.sizeTitle
                font.bold: true
            }
            Words {
                text: qrPlate.drawn
                      ? "Or copy the link and paste it there. Whoever has either one can pair, "
                        + "once, so show it to nobody else."
                      : "The link is too long to draw as a code. Copy it and paste it on the "
                        + "phone or tablet."
            }
            RowLayout {
                spacing: 8

                Label {
                    text: phones.countdown
                    color: Theme.ink
                    font.family: Theme.monoFont
                    font.pixelSize: Theme.sizeDial
                    // As in FrequencyDial.qml: the default renderer leaves a
                    // stray dot on this face's 1.
                    renderType: Text.NativeRendering
                }
                Label {
                    text: "left"
                    color: Theme.inkDim
                    font.pixelSize: Theme.sizeBody
                }
            }
            RowLayout {
                spacing: 8

                RButton {
                    id: copyButton
                    property bool copied: false

                    iconName: copied ? "check" : "copy"
                    label: copied ? "copied" : "copy link"
                    text: label
                    onClicked: {
                        phones.copyLink()
                        copied = true
                        copiedFor.restart()
                    }

                    Timer {
                        id: copiedFor
                        interval: 2000
                        onTriggered: copyButton.copied = false
                    }
                }
                RButton {
                    flat: true
                    text: "cancel"
                    ink: Theme.inkDim
                    onClicked: phones.endPairing()
                }
            }
        }
    }

    // How the last one ended, and a way to try again.
    ColumnLayout {
        visible: phones.pairing === "over"
        Layout.fillWidth: true
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            Icon {
                visible: phones.paired
                Layout.alignment: Qt.AlignTop
                name: "check"
                color: Theme.accent
            }
            Words {
                text: phones.pairingText
                color: phones.paired ? Theme.ink : Theme.inkWarn
                font.pixelSize: Theme.sizeBody
            }
        }
        RowLayout {
            spacing: 8

            RButton {
                text: phones.paired ? "pair another" : "show a new code"
                enabled: phones.canPair
                onClicked: phones.pair()
            }
            RButton {
                flat: true
                text: phones.paired ? "done" : "close"
                ink: Theme.inkDim
                onClicked: phones.endPairing()
            }
        }
    }

    // ------------------------------------------------------------------
    // The devices
    // ------------------------------------------------------------------

    Words {
        visible: phones.connected && phones.devices.count === 0
        text: "Nothing is paired yet. Choose pair a device, then scan the code with the phone or "
              + "tablet."
    }

    Words {
        visible: phones.connected && phones.devices.count > 0
        Layout.topMargin: 4
        text: phones.devices.count === 1 ? "1 paired device"
                                         : phones.devices.count + " paired devices"
    }

    ColumnLayout {
        visible: phones.connected && phones.devices.count > 0
        Layout.fillWidth: true
        spacing: 6

        Repeater {
            model: phones.devices

            delegate: Rectangle {
                id: row

                required property string deviceId
                required property string name
                required property string use
                required property string address
                required property bool connected
                required property bool controlling

                readonly property bool renamed: panel.renaming === row.deviceId
                readonly property bool asked: panel.revoking === row.deviceId

                function saveName() {
                    if (nameField.text.trim().length === 0)
                        return
                    phones.rename(row.deviceId, nameField.text)
                    panel.renaming = ""
                }

                Layout.fillWidth: true
                implicitHeight: rowColumn.implicitHeight + 16
                radius: Theme.radius
                color: Theme.control
                border.width: 1
                border.color: Theme.border

                ColumnLayout {
                    id: rowColumn
                    anchors { left: parent.left; right: parent.right; top: parent.top
                              leftMargin: 10; rightMargin: 6; topMargin: 8 }
                    spacing: 6

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8

                        Rectangle {
                            Layout.preferredWidth: 7
                            Layout.preferredHeight: 7
                            radius: 3.5
                            color: row.connected ? Theme.accent : "transparent"
                            border.width: 1
                            border.color: row.connected ? Theme.accent : Theme.inkDim
                        }

                        ColumnLayout {
                            visible: !row.renamed
                            Layout.fillWidth: true
                            spacing: 1

                            RowLayout {
                                Layout.fillWidth: true
                                spacing: 8

                                Label {
                                    // As wide as the name and no wider, so
                                    // what follows it follows it. The spare
                                    // pixel keeps rounding at a fractional
                                    // scale from eliding a name that fits.
                                    Layout.fillWidth: true
                                    Layout.maximumWidth: Math.ceil(implicitWidth) + 1
                                    text: row.name
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.ink
                                    font.pixelSize: Theme.sizeBody
                                    font.bold: true
                                }
                                Label {
                                    visible: row.controlling
                                    text: "controlling the radio"
                                    color: Theme.accent
                                    font.pixelSize: Theme.sizeSmall
                                }
                                Item { Layout.fillWidth: true }
                            }
                            Label {
                                Layout.fillWidth: true
                                text: row.use + (row.address.length > 0 ? "  ·  " + row.address : "")
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.inkDim
                                font.pixelSize: Theme.sizeSmall
                            }
                        }

                        RButton {
                            visible: !row.renamed && !row.asked
                            flat: true
                            iconName: "pencil"
                            text: "rename"
                            ink: Theme.inkDim
                            Accessible.name: "rename " + row.name
                            onClicked: {
                                panel.revoking = ""
                                panel.renaming = row.deviceId
                                nameField.text = row.name
                                nameField.forceActiveFocus()
                                nameField.selectAll()
                            }
                        }
                        RButton {
                            visible: !row.renamed && !row.asked
                            flat: true
                            text: "revoke"
                            ink: Theme.inkDim
                            Accessible.name: "revoke " + row.name
                            onClicked: {
                                panel.renaming = ""
                                panel.revoking = row.deviceId
                            }
                        }

                        RTextField {
                            id: nameField
                            visible: row.renamed
                            Layout.fillWidth: true
                            maximumLength: 64
                            placeholderText: "a name for this device"
                            Accessible.name: "the device's name"
                            onAccepted: row.saveName()

                            // Escape leaves the name alone rather than closing
                            // the settings round it.
                            Keys.onShortcutOverride: (event) => {
                                event.accepted = event.key === Qt.Key_Escape
                            }
                            Keys.onEscapePressed: panel.renaming = ""
                        }
                        RButton {
                            visible: row.renamed
                            text: "save"
                            enabled: nameField.text.trim().length > 0
                            onClicked: row.saveName()
                        }
                        RButton {
                            visible: row.renamed
                            flat: true
                            text: "cancel"
                            ink: Theme.inkDim
                            onClicked: panel.renaming = ""
                        }
                    }

                    // The question, in the row it is about.
                    RowLayout {
                        visible: row.asked
                        Layout.fillWidth: true
                        Layout.leftMargin: 15
                        spacing: 8

                        Words {
                            text: "Revoke it? It is cut off at once and has to be paired again."
                            color: Theme.inkWarn
                        }
                        RButton {
                            text: "revoke"
                            ink: Theme.inkBad
                            Accessible.name: "yes, revoke " + row.name
                            onClicked: {
                                phones.revoke(row.deviceId)
                                panel.revoking = ""
                            }
                        }
                        RButton {
                            flat: true
                            text: "keep"
                            ink: Theme.inkDim
                            onClicked: panel.revoking = ""
                        }
                    }
                }
            }
        }
    }

    Words {
        visible: text.length > 0
        text: phones.deviceProblem
        color: Theme.inkBad
    }

    // ------------------------------------------------------------------
    // Other networks
    // ------------------------------------------------------------------

    ColumnLayout {
        visible: phones.connected
        Layout.fillWidth: true
        Layout.topMargin: 4
        spacing: 6

        Words {
            text: "Other networks that may connect"
            color: Theme.ink
            font.pixelSize: Theme.sizeBody
            font.bold: true
        }
        Words {
            text: "A paired device on this computer's own networks can always connect. Add a "
                  + "network here when devices reach this computer from another private network "
                  + "through a router, for example when ZeroTier runs on the router."
        }

        Repeater {
            model: phones.networks

            delegate: RowLayout {
                id: networkRow

                required property string modelData

                Layout.fillWidth: true
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    text: networkRow.modelData
                    textFormat: Text.PlainText
                    color: Theme.ink
                    font.family: Theme.monoFont
                    font.pixelSize: Theme.sizeBody
                }
                RButton {
                    flat: true
                    text: "remove"
                    ink: Theme.inkDim
                    Accessible.name: "remove " + networkRow.modelData
                    onClicked: phones.forgetNetwork(networkRow.modelData)
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8

            RTextField {
                id: networkField
                Layout.fillWidth: true
                maximumLength: 40
                placeholderText: "a network, like 10.20.0.0/16"
                Accessible.name: "a network to allow"
                onAccepted: phones.allowNetwork(text)
            }
            RButton {
                text: "allow"
                enabled: networkField.text.trim().length > 0
                Accessible.name: "allow this network"
                onClicked: phones.allowNetwork(networkField.text)
            }
        }
        Words {
            visible: text.length > 0
            text: phones.networkProblem
            color: Theme.inkBad
        }

        Connections {
            target: phones
            function onNetworksChanged() { networkField.clear() }
        }
    }

    // ------------------------------------------------------------------
    // The gateway itself
    // ------------------------------------------------------------------

    RCheckBox {
        visible: phones.canStartAtSignIn
        text: "start the gateway when I sign in"
        checked: phones.startAtSignIn
        onToggled: {
            phones.setStartAtSignIn(checked)
            checked = Qt.binding(() => phones.startAtSignIn)
        }
    }
    Words {
        visible: phones.signInTurnedOff
        text: "Windows has it turned off all the same. Turn it on in Windows Settings, Apps, "
              + "Startup."
        color: Theme.inkWarn
    }
    Words {
        visible: text.length > 0
        text: phones.signInProblem
        color: Theme.inkBad
    }
    Words {
        visible: text.length > 0
        text: phones.listeningText
    }
}
