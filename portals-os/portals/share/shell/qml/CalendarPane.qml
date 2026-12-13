// Portals shell: adapted from org.portals.clock/contents/ui/CalendarPane.qml (keep the two in step).
/*
    Month calendar card: header with the long date, month navigation and a
    7 x 6 day grid. Uses the same backend as Plasma's MonthView
    (org.kde.plasma.workspace.calendar Calendar + its daysModel; see
    plasma-workspace components/calendar/qml/MonthView.qml), so holiday /
    event plugins configured for the Digital Clock also mark days here.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls as QQC2
import "compat/components" as PlasmaComponents3
import "compat/calendar" as PlasmaCalendar
import "compat/kirigami" as Kirigami

ColumnLayout {
    id: pane

    property date today: new Date()
    property bool collapsed: false

    readonly property alias calendar: calendarBackend
    readonly property int cell: Math.round(Kirigami.Units.gridUnit * 2)

    spacing: Kirigami.Units.smallSpacing

    function tint(c: color, a: real): color {
        return Qt.rgba(c.r, c.g, c.b, a);
    }

    function isToday(day: int, month: int, year: int): bool {
        return day === today.getDate() && month === today.getMonth() + 1 && year === today.getFullYear();
    }

    function resetToToday(): void {
        calendarBackend.resetToToday();
    }

    PlasmaCalendar.Calendar {
        id: calendarBackend
        days: 7
        weeks: 6
        firstDayOfWeek: Qt.locale().firstDayOfWeek
        today: pane.today
    }

    // header: long date; the chevron collapses the month grid (as on Windows)
    RowLayout {
        Layout.fillWidth: true
        spacing: Kirigami.Units.smallSpacing

        PlasmaComponents3.Label {
            objectName: "longDate"
            Layout.fillWidth: true
            Layout.leftMargin: Kirigami.Units.smallSpacing
            text: Qt.formatDate(pane.today, Qt.locale().dateFormat(Locale.LongFormat))
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }
        PlasmaComponents3.ToolButton {
            objectName: "collapseCalendar"
            icon.name: pane.collapsed ? "go-up" : "go-down"
            display: QQC2.AbstractButton.IconOnly
            text: pane.collapsed ? i18n("Show calendar") : i18n("Hide calendar")
            onClicked: pane.collapsed = !pane.collapsed
        }
    }

    Rectangle {
        Layout.fillWidth: true
        visible: !pane.collapsed
        implicitHeight: 1
        color: pane.tint(Kirigami.Theme.textColor, 0.08)
    }

    // month navigation
    RowLayout {
        Layout.fillWidth: true
        visible: !pane.collapsed
        spacing: Kirigami.Units.smallSpacing

        PlasmaComponents3.ToolButton {
            objectName: "monthTitle"
            Layout.fillWidth: true
            contentItem: PlasmaComponents3.Label {
                text: i18nc("month and year in the calendar header", "%1 %2", calendarBackend.monthName, calendarBackend.year)
                font.weight: Font.DemiBold
                elide: Text.ElideRight
                horizontalAlignment: Text.AlignLeft
            }
            // back to the current month
            onClicked: calendarBackend.resetToToday()
        }
        PlasmaComponents3.ToolButton {
            objectName: "previousMonth"
            icon.name: "go-up"
            display: QQC2.AbstractButton.IconOnly
            text: i18n("Previous month")
            onClicked: calendarBackend.previousMonth()
        }
        PlasmaComponents3.ToolButton {
            objectName: "nextMonth"
            icon.name: "go-down"
            display: QQC2.AbstractButton.IconOnly
            text: i18n("Next month")
            onClicked: calendarBackend.nextMonth()
        }
    }

    GridLayout {
        objectName: "dayGrid"
        visible: !pane.collapsed
        Layout.alignment: Qt.AlignHCenter
        columns: calendarBackend.days
        columnSpacing: Kirigami.Units.smallSpacing
        rowSpacing: Kirigami.Units.smallSpacing / 2

        // weekday names, starting at the locale's first day of week
        Repeater {
            model: calendarBackend.days
            PlasmaComponents3.Label {
                required property int index
                Layout.preferredWidth: pane.cell
                horizontalAlignment: Text.AlignHCenter
                text: Qt.locale().dayName((calendarBackend.firstDayOfWeek + index) % 7, Locale.ShortFormat).slice(0, 2)
                font: Kirigami.Theme.smallFont
                opacity: 0.7
            }
        }

        Repeater {
            model: calendarBackend.daysModel

            delegate: Item {
                id: day
                required property int dayNumber
                required property int monthNumber
                required property int yearNumber
                required property bool isCurrent
                required property bool containsEventItems

                readonly property bool today: pane.isToday(dayNumber, monthNumber, yearNumber)

                objectName: today ? "todayCell" : ""
                Layout.preferredWidth: pane.cell
                Layout.preferredHeight: pane.cell

                Rectangle {
                    anchors.centerIn: parent
                    width: Math.round(parent.width * 0.86)
                    height: width
                    radius: width / 2
                    color: day.today ? Kirigami.Theme.highlightColor
                         : (dayHover.hovered ? pane.tint(Kirigami.Theme.textColor, 0.09) : "transparent")
                }
                PlasmaComponents3.Label {
                    anchors.centerIn: parent
                    text: day.dayNumber
                    color: day.today ? Kirigami.Theme.highlightedTextColor : Kirigami.Theme.textColor
                    opacity: day.isCurrent || day.today ? 1 : 0.4
                    font.weight: day.today ? Font.DemiBold : Font.Normal
                    font.features: { "tnum": 1 }
                }
                Rectangle {
                    // event / holiday dot
                    visible: day.containsEventItems
                    anchors.horizontalCenter: parent.horizontalCenter
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Math.round(parent.height * 0.12)
                    width: 4
                    height: 4
                    radius: 2
                    color: day.today ? Kirigami.Theme.highlightedTextColor : Kirigami.Theme.highlightColor
                }
                HoverHandler {
                    id: dayHover
                }
            }
        }
    }
}
