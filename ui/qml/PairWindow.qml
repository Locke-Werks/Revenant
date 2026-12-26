// The window `revenant-ui --pair` opens: the settings window's Phones and
// tablets page and nothing else, with no engine and no radio behind it.
//
// Its only context property is `phones`. The Theme and the controls read
// their own singletons, so they work here as they do in the main window.

import QtQuick
import QtQuick.Controls
import Revenant

ApplicationWindow {
    id: window

    width: Math.min(440, Screen.desktopAvailableWidth - 40)
    height: Math.min(740, Screen.desktopAvailableHeight - 60)
    minimumWidth: Math.min(388, Screen.desktopAvailableWidth - 16)
    minimumHeight: Math.min(320, Screen.desktopAvailableHeight - 48)
    visible: true
    color: Theme.background
    title: "Revenant  ·  phones and tablets"

    Flickable {
        id: flick
        SmoothWheel { flick: flick }

        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: page.implicitHeight + 32
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: RScrollBar {}

        PhonesPanel {
            id: page
            x: 16
            y: 16
            width: flick.width - 32
        }
    }
}
