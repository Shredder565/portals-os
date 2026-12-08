/*
    Pinned-grid tile: 32px icon with the label underneath.
    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami

Item {
    id: tile

    property string label: ""
    property var iconSource: ""
    property real scaleFactor: 1

    signal activated()
    signal contextMenuRequested(real x, real y)

    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: label

    Keys.onReturnPressed: tile.activated()
    Keys.onEnterPressed: tile.activated()
    Keys.onSpacePressed: tile.activated()
    Keys.onMenuPressed: tile.contextMenuRequested(width / 2, height / 2)

    Rectangle {
        anchors.fill: parent
        anchors.margins: Math.round(2 * tile.scaleFactor)
        radius: Math.round(6 * tile.scaleFactor)
        color: Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b,
                       mouse.pressed ? 0.05 : (mouse.containsMouse || tile.activeFocus ? 0.09 : 0))
        border.width: tile.activeFocus ? Math.max(1, Math.round(2 * tile.scaleFactor)) : 0
        border.color: Kirigami.Theme.highlightColor
        Behavior on color { ColorAnimation { duration: Kirigami.Units.shortDuration } }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.topMargin: Math.round(12 * tile.scaleFactor)
        anchors.leftMargin: Math.round(4 * tile.scaleFactor)
        anchors.rightMargin: Math.round(4 * tile.scaleFactor)
        anchors.bottomMargin: Math.round(4 * tile.scaleFactor)
        spacing: Math.round(6 * tile.scaleFactor)

        Kirigami.Icon {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Math.round(32 * tile.scaleFactor)
            Layout.preferredHeight: Math.round(32 * tile.scaleFactor)
            source: tile.iconSource
            active: mouse.containsMouse
            scale: mouse.pressed ? 0.9 : 1
            Behavior on scale { NumberAnimation { duration: Kirigami.Units.shortDuration } }
        }

        PlasmaComponents3.Label {
            Layout.fillWidth: true
            Layout.fillHeight: true
            text: tile.label
            color: Kirigami.Theme.textColor
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignTop
            elide: Text.ElideRight
            wrapMode: Text.Wrap
            maximumLineCount: 2
            font.pointSize: Kirigami.Theme.smallFont.pointSize
        }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onClicked: event => {
            if (event.button === Qt.RightButton) {
                tile.contextMenuRequested(event.x, event.y);
            } else {
                tile.activated();
            }
        }
    }
}
