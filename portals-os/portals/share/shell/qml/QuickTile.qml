// Portals shell: adapted from org.portals.quicksettings/contents/ui/QuickTile.qml (keep the two in step).
/*
    One toggle tile of the Quick Settings grid: a rounded button with an
    icon (pumpkin when on) and a label below. With `hasDetails` the tile is
    split: the left part toggles, the chevron on the right opens a page.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

Item {
    id: tile

    property string iconName
    property string text
    property string subText
    property bool checked: false
    property bool hasDetails: false

    signal toggled()
    signal detailsRequested()

    readonly property int buttonHeight: Math.round(Kirigami.Units.gridUnit * 2.7)

    implicitWidth: Kirigami.Units.gridUnit * 6
    implicitHeight: buttonHeight + Kirigami.Units.smallSpacing + label.implicitHeight * 2

    Accessible.role: Accessible.CheckBox
    Accessible.name: text
    Accessible.checkable: true
    Accessible.checked: checked
    Accessible.onToggleAction: if (enabled) tile.toggled()
    Accessible.onPressAction: if (enabled) tile.toggled()

    function tint(c: color, a: real): color {
        return Qt.rgba(c.r, c.g, c.b, a);
    }

    Rectangle {
        id: plate
        width: parent.width
        height: tile.buttonHeight
        radius: Kirigami.Units.cornerRadius + 3
        opacity: tile.enabled ? 1 : 0.45
        color: tile.checked
            ? (toggleArea.containsMouse || detailsArea.containsMouse ? Qt.lighter(Kirigami.Theme.highlightColor, 1.1) : Kirigami.Theme.highlightColor)
            : tile.tint(Kirigami.Theme.textColor, toggleArea.containsMouse || detailsArea.containsMouse ? 0.13 : 0.07)
        border.width: tile.checked ? 0 : 1
        border.color: tile.tint(Kirigami.Theme.textColor, 0.10)
        scale: toggleArea.pressed ? 0.97 : 1
        Behavior on color { ColorAnimation { duration: Kirigami.Units.shortDuration } }
        Behavior on scale { NumberAnimation { duration: Kirigami.Units.shortDuration } }

        readonly property color fg: tile.checked ? Kirigami.Theme.highlightedTextColor : Kirigami.Theme.textColor

        MouseArea {
            id: toggleArea
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: tile.hasDetails ? Math.round(parent.width * 0.62) : parent.width
            hoverEnabled: true
            enabled: tile.enabled
            onClicked: tile.toggled()

            Kirigami.Icon {
                anchors.centerIn: parent
                anchors.horizontalCenterOffset: tile.hasDetails ? Math.round(parent.width * 0.1) : 0
                width: Kirigami.Units.iconSizes.smallMedium
                height: width
                source: tile.iconName
                isMask: true
                color: plate.fg
            }
        }

        // separator + chevron for the split tile
        Rectangle {
            visible: tile.hasDetails
            x: toggleArea.width
            anchors.verticalCenter: parent.verticalCenter
            width: 1
            height: Math.round(parent.height * 0.5)
            color: tile.tint(plate.fg, 0.3)
        }

        MouseArea {
            id: detailsArea
            visible: tile.hasDetails
            anchors.left: toggleArea.right
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            hoverEnabled: true
            onClicked: tile.detailsRequested()

            Accessible.role: Accessible.Button
            Accessible.name: i18nc("@action:button open details page of a quick setting", "%1 settings", tile.text)

            Kirigami.Icon {
                anchors.centerIn: parent
                width: Kirigami.Units.iconSizes.small
                height: width
                source: "go-next-symbolic"
                isMask: true
                color: plate.fg
            }
        }
    }

    ColumnLayout {
        anchors.top: plate.bottom
        anchors.topMargin: Kirigami.Units.smallSpacing
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 0

        PlasmaComponents3.Label {
            id: label
            Layout.fillWidth: true
            text: tile.text
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            font: Kirigami.Theme.smallFont
            opacity: tile.enabled ? 1 : 0.6
        }
        PlasmaComponents3.Label {
            Layout.fillWidth: true
            visible: tile.subText !== ""
            text: tile.subText
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            font: Kirigami.Theme.smallFont
            opacity: 0.65
        }
    }
}
