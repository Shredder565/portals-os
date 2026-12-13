// Portals shell: adapted from org.portals.start/contents/ui/AppRow.qml (keep the two in step).
/*
    Row delegate used by "All apps", "Recommended" and search results.
    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

Item {
    id: row

    property string label: ""
    property string subtitle: ""
    property var iconSource: ""
    property int iconSize: 24
    property bool current: false
    property real scaleFactor: 1

    signal activated()
    signal contextMenuRequested(real x, real y)

    implicitHeight: Math.round((subtitle !== "" ? 48 : 40) * scaleFactor)
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: label

    Keys.onReturnPressed: row.activated()
    Keys.onEnterPressed: row.activated()
    Keys.onMenuPressed: row.contextMenuRequested(width / 2, height / 2)

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: 1
        anchors.bottomMargin: 1
        radius: Math.round(6 * row.scaleFactor)
        color: row.current
            ? Qt.rgba(Kirigami.Theme.highlightColor.r, Kirigami.Theme.highlightColor.g, Kirigami.Theme.highlightColor.b,
                      mouse.containsMouse ? 0.32 : 0.22)
            : Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b,
                      mouse.pressed ? 0.05 : (mouse.containsMouse || row.activeFocus ? 0.09 : 0))
        border.width: row.activeFocus ? Math.max(1, Math.round(2 * row.scaleFactor)) : 0
        border.color: Kirigami.Theme.highlightColor
        Behavior on color { ColorAnimation { duration: Kirigami.Units.shortDuration } }

        // accent pill on the left of the current (Enter target) item
        Rectangle {
            visible: row.current
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(2, Math.round(3 * row.scaleFactor))
            height: parent.height * 0.45
            radius: width / 2
            color: Kirigami.Theme.highlightColor
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: Math.round(12 * row.scaleFactor)
        anchors.rightMargin: Math.round(12 * row.scaleFactor)
        spacing: Math.round(12 * row.scaleFactor)

        Kirigami.Icon {
            Layout.preferredWidth: Math.round(row.iconSize * row.scaleFactor)
            Layout.preferredHeight: Math.round(row.iconSize * row.scaleFactor)
            Layout.alignment: Qt.AlignVCenter
            source: row.iconSource
            active: mouse.containsMouse
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.alignment: Qt.AlignVCenter
            spacing: 0

            PlasmaComponents3.Label {
                Layout.fillWidth: true
                text: row.label
                color: Kirigami.Theme.textColor
                elide: Text.ElideRight
                maximumLineCount: 1
            }
            PlasmaComponents3.Label {
                Layout.fillWidth: true
                visible: row.subtitle !== ""
                text: row.subtitle
                color: Kirigami.Theme.textColor
                opacity: 0.65
                elide: Text.ElideRight
                maximumLineCount: 1
                font.pointSize: Kirigami.Theme.smallFont.pointSize
            }
        }
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.LeftButton | Qt.RightButton
        onClicked: event => {
            if (event.button === Qt.RightButton) {
                row.contextMenuRequested(event.x, event.y);
            } else {
                row.activated();
            }
        }
    }
}
