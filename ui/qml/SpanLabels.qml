// The band-plan strip: the plan's channels as tokens in a row of their own
// directly under the frequency ruler, each with a tick up to the ruler at its
// exact frequency.
//
// Under the ruler and not over the spectrum, since 2026-12-23: over the trace
// they were stacked on the thing the operator was looking at. In the column
// between the ruler and the waterfall they cover neither display nor its
// controls. As tall as the rows in use, and no height at all when labels are
// off or the span crosses no channel.
//
// models/live_labels.h says which tokens exist and render/label_layout.h where
// they go; this only draws them. A click tunes a receiver there in the
// token's mode.

import QtQuick
import QtQuick.Controls
import Revenant

Item {
    id: root

    property bool shown: SpanLabelSettings.showLabels

    // Tokens with no room at this span, for the toggle beside the zoom.
    readonly property int hiddenCount: labels.hiddenCount

    readonly property int rowHeight: 16
    readonly property int tickHeight: 5
    readonly property int stripHeight: labels.rowsUsed > 0
                                       ? tickHeight + labels.rowsUsed * rowHeight : 0

    clip: true

    SpanLabelModel {
        id: labels
        link: engineLink
        viewWidth: root.width
        enabled: root.shown
        categories: SpanLabelSettings.categories
        region: BandPlanSettings.region
        font.family: Theme.monoFont
        font.pixelSize: Theme.sizeSmall
        padding: 4
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.panelSolid
    }

    // The ticks of the tokens that found no room, so a crowded stretch still
    // shows that something is there to zoom in on.
    Repeater {
        model: labels.hiddenAnchors
        delegate: Rectangle {
            required property double modelData
            x: Math.round(modelData)
            width: 1
            height: root.tickHeight - 1
            color: Theme.inkOff
        }
    }

    // Every tick before any plate, so a long tick to a lower row passes
    // behind the plates it crosses rather than through their text.
    Repeater {
        model: labels
        delegate: Rectangle {
            required property int row
            required property double anchorX
            x: Math.round(anchorX)
            width: 1
            height: root.tickHeight + row * root.rowHeight
            color: Theme.inkDim
        }
    }

    Repeater {
        model: labels

        delegate: Rectangle {
            id: plate
            required property int index
            required property string text
            required property double x0
            required property double plateWidth
            required property int row
            required property double hz
            required property string mode
            required property string source

            x: plate.x0
            y: root.tickHeight + plate.row * root.rowHeight
            width: plate.plateWidth
            height: root.rowHeight - 2
            radius: 2
            color: Theme.panelSolid
            border.color: hit.containsMouse ? Theme.accent : Theme.border
            border.width: 1

            Text {
                anchors.centerIn: parent
                text: plate.text
                color: hit.containsMouse ? Theme.ink : Theme.inkDim
                font.family: Theme.monoFont
                font.pixelSize: Theme.sizeSmall
            }

            MouseArea {
                id: hit
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: labels.activate(plate.index)
            }

            ToolTip {
                visible: hit.containsMouse
                delay: 400
                text: plate.text + "  " + (plate.hz / 1e6).toFixed(4) + " MHz"
                      + (plate.mode !== "" ? "  " + plate.mode : "")
                      + "\n" + plate.source
            }
        }
    }
}
