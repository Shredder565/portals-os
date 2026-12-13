// Portals shell: adapted from org.portals.clock/contents/ui/NotificationCenter.qml (keep the two in step).
/*
    Notification center card: title, "Clear all", a Do-not-disturb switch
    and the history list (ClockBackend.historyModel).

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls as QQC2
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

ColumnLayout {
    id: center

    required property var backend
    property date now: new Date()
    property int maximumListHeight: Kirigami.Units.gridUnit * 20

    readonly property alias list: list

    spacing: Kirigami.Units.smallSpacing

    RowLayout {
        Layout.fillWidth: true
        spacing: Kirigami.Units.smallSpacing

        Kirigami.Heading {
            Layout.fillWidth: true
            Layout.leftMargin: Kirigami.Units.smallSpacing
            level: 4
            text: i18n("Notifications")
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }
        PlasmaComponents3.ToolButton {
            objectName: "clearAll"
            visible: center.backend.count > 0
            text: i18n("Clear all")
            onClicked: center.backend.clearAll()
        }
    }

    PlasmaComponents3.Switch {
        objectName: "dndSwitch"
        Layout.fillWidth: true
        Layout.leftMargin: Kirigami.Units.smallSpacing
        enabled: center.backend.serverValid
        text: i18n("Do not disturb")
        checked: center.backend.dndOn
        onToggled: center.backend.setDnd(checked)
    }

    ListView {
        id: list
        objectName: "notificationList"
        Layout.fillWidth: true
        Layout.preferredHeight: Math.min(contentHeight, center.maximumListHeight)
        visible: count > 0
        clip: true
        spacing: 0
        boundsBehavior: Flickable.StopAtBounds
        model: center.backend.historyModel
        QQC2.ScrollBar.vertical: PlasmaComponents3.ScrollBar {}

        delegate: NotificationCard {
            width: ListView.view.width - (ListView.view.contentHeight > ListView.view.height ? Kirigami.Units.smallSpacing * 3 : 0)
            now: center.now
            onCloseRequested: row => center.backend.closeNotification(row)
            onActivated: row => center.backend.activateNotification(row)
        }

        add: Transition {
            NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Kirigami.Units.longDuration }
        }
        remove: Transition {
            NumberAnimation { property: "opacity"; to: 0; duration: Kirigami.Units.shortDuration }
        }
        displaced: Transition {
            NumberAnimation { property: "y"; duration: Kirigami.Units.longDuration; easing.type: Easing.OutCubic }
        }
    }

    // empty state
    ColumnLayout {
        objectName: "emptyState"
        Layout.fillWidth: true
        Layout.topMargin: Kirigami.Units.largeSpacing
        Layout.bottomMargin: Kirigami.Units.largeSpacing
        visible: list.count === 0
        spacing: Kirigami.Units.smallSpacing

        Kirigami.Icon {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Kirigami.Units.iconSizes.medium
            Layout.preferredHeight: Layout.preferredWidth
            source: center.backend.dndOn ? "notifications-disabled" : "notifications"
            isMask: true
            color: Kirigami.Theme.textColor
            opacity: 0.45
        }
        PlasmaComponents3.Label {
            Layout.fillWidth: true
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            opacity: 0.7
            text: !center.backend.serverValid ? i18n("Notification service not available")
                : (center.backend.dndOn ? i18n("No new notifications\nDo not disturb is on")
                                        : i18n("No new notifications"))
        }
    }
}
