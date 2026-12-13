// Portals shell: adapted from org.portals.clock/contents/ui/ClockFlyout.qml (keep the two in step).
/*
    The clock flyout (fullRepresentation content): the notification center
    card on top and the calendar card below, Windows 11 style.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/kirigami" as Kirigami

Item {
    id: flyout

    required property var backend
    // draw own rounded cards background (test harness / no dialog frame)
    property bool framed: false

    readonly property alias notificationCenter: notificationCenter
    readonly property alias calendarPane: calendarPane

    readonly property int pad: Kirigami.Units.gridUnit * 0.75

    implicitWidth: Kirigami.Units.gridUnit * 20
    implicitHeight: column.implicitHeight

    Layout.minimumWidth: implicitWidth
    Layout.preferredWidth: implicitWidth
    Layout.maximumWidth: implicitWidth
    Layout.minimumHeight: implicitHeight
    Layout.preferredHeight: implicitHeight
    Layout.maximumHeight: implicitHeight

    function reset(): void {
        calendarPane.resetToToday();
        notificationCenter.list.positionViewAtBeginning();
    }

    function tint(c: color, a: real): color {
        return Qt.rgba(c.r, c.g, c.b, a);
    }

    component Card: Rectangle {
        radius: Kirigami.Units.cornerRadius * 2 + 2
        color: flyout.framed ? Kirigami.Theme.backgroundColor : flyout.tint(Kirigami.Theme.textColor, 0.04)
        border.width: 1
        border.color: flyout.tint(Kirigami.Theme.textColor, flyout.framed ? 0.12 : 0.07)
    }

    ColumnLayout {
        id: column
        anchors.fill: parent
        spacing: Kirigami.Units.largeSpacing

        Card {
            objectName: "notificationCard"
            Layout.fillWidth: true
            implicitHeight: notificationCenter.implicitHeight + flyout.pad * 2

            NotificationCenter {
                id: notificationCenter
                anchors.fill: parent
                anchors.margins: flyout.pad
                backend: flyout.backend
                now: flyout.backend.currentDateTime
            }
        }

        Card {
            objectName: "calendarCard"
            Layout.fillWidth: true
            implicitHeight: calendarPane.implicitHeight + flyout.pad * 2

            CalendarPane {
                id: calendarPane
                anchors.fill: parent
                anchors.margins: flyout.pad
                today: flyout.backend.currentDateTime
            }
        }
    }
}
