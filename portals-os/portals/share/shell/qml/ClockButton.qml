// Portals shell: adapted from org.portals.clock/contents/ui/ClockButton.qml (keep the two in step).
/*
    Panel button (compactRepresentation): time over date, plus a small
    unread-notifications badge or a "do not disturb" glyph on the right.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

MouseArea {
    id: button

    required property var backend
    property bool expanded: false
    property bool vertical: false
    property bool showDate: true
    property bool showSeconds: false
    property string timeFormat: ""

    property bool wasExpanded: false

    readonly property date now: backend.currentDateTime
    readonly property string timeText: {
        let fmt = timeFormat === "24" ? "HH:mm" : timeFormat === "12" ? "h:mm AP" : Qt.locale().timeFormat(Locale.ShortFormat);
        if (showSeconds && fmt.indexOf("ss") < 0) {
            fmt = fmt.replace("mm", "mm:ss");
        }
        return Qt.formatTime(now, fmt);
    }
    readonly property string dateText: Qt.formatDate(now, Qt.locale().dateFormat(Locale.ShortFormat))
    readonly property string longDateText: Qt.formatDate(now, Qt.locale().dateFormat(Locale.LongFormat))

    signal toggleRequested()

    readonly property int padding: Kirigami.Units.smallSpacing * 2
    implicitWidth: content.implicitWidth + padding * 2
    implicitHeight: content.implicitHeight + Kirigami.Units.smallSpacing * 2

    Layout.minimumWidth: vertical ? 0 : implicitWidth
    Layout.maximumWidth: vertical ? -1 : implicitWidth
    Layout.minimumHeight: vertical ? implicitHeight : 0
    Layout.maximumHeight: vertical ? implicitHeight : -1

    hoverEnabled: true
    Accessible.role: Accessible.Button
    Accessible.name: timeText + ", " + longDateText
    Accessible.onPressAction: toggleRequested()

    onPressed: wasExpanded = expanded
    onClicked: toggleRequested()

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: button.vertical ? 0 : Kirigami.Units.smallSpacing
        anchors.bottomMargin: button.vertical ? 0 : Kirigami.Units.smallSpacing
        radius: Kirigami.Units.cornerRadius + 1
        color: Kirigami.Theme.textColor
        opacity: button.expanded ? 0.14 : (button.containsMouse ? 0.08 : 0)
        Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
    }

    GridLayout {
        id: content
        anchors.centerIn: parent
        flow: button.vertical ? GridLayout.TopToBottom : GridLayout.LeftToRight
        columnSpacing: Kirigami.Units.largeSpacing
        rowSpacing: Kirigami.Units.smallSpacing

        ColumnLayout {
            spacing: 0
            PlasmaComponents3.Label {
                objectName: "timeLabel"
                Layout.alignment: Qt.AlignRight
                text: button.timeText
                font.features: { "tnum": 1 }
            }
            PlasmaComponents3.Label {
                objectName: "dateLabel"
                Layout.alignment: Qt.AlignRight
                visible: button.showDate
                text: button.dateText
                font.features: { "tnum": 1 }
            }
        }

        Item {
            objectName: "statusBadge"
            Layout.alignment: Qt.AlignVCenter | Qt.AlignHCenter
            visible: button.backend.dndOn || button.backend.unreadCount > 0
            implicitWidth: Kirigami.Units.iconSizes.small + 2
            implicitHeight: implicitWidth

            Kirigami.Icon {
                anchors.fill: parent
                visible: button.backend.dndOn
                source: "notifications-disabled"
                isMask: true
                color: Kirigami.Theme.textColor
            }
            Rectangle {
                anchors.centerIn: parent
                visible: !button.backend.dndOn
                width: Math.max(parent.width, countLabel.implicitWidth + 6)
                height: parent.height
                radius: height / 2
                color: Kirigami.Theme.highlightColor
                PlasmaComponents3.Label {
                    id: countLabel
                    anchors.centerIn: parent
                    text: button.backend.unreadCount
                    color: Kirigami.Theme.highlightedTextColor
                    font.pixelSize: Math.round(parent.height * 0.66)
                    font.weight: Font.DemiBold
                }
            }
        }
    }
}
