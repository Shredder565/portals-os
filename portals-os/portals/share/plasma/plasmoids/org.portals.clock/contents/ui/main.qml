/*
    Portals Clock — a Windows 11-style clock for Plasma 6: time over date in
    the panel; the flyout holds the notification center (history, "Clear
    all", Do not disturb) above a month calendar.

    Notification popups stay with Plasma's own notifications applet (keep it
    in the System Tray, hidden); this applet only shows and clears the same
    history through org.kde.notificationmanager. See ClockBackend.qml.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import org.kde.plasma.plasmoid
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.extras as PlasmaExtras
import org.kde.kirigami as Kirigami

PlasmoidItem {
    id: root

    readonly property bool vertical: Plasmoid.formFactor === PlasmaCore.Types.Vertical

    readonly property ClockBackend backend: ClockBackend {
        showSeconds: Plasmoid.configuration.showSeconds
        expanded: root.expanded
    }

    toolTipMainText: Qt.formatDate(backend.currentDateTime, Qt.locale().dateFormat(Locale.LongFormat))
    toolTipSubText: backend.unreadCount > 0
        ? i18np("%1 unread notification", "%1 unread notifications", backend.unreadCount)
        : (backend.dndOn ? i18n("Do not disturb is on") : "")

    switchWidth: Kirigami.Units.gridUnit * 12
    switchHeight: Kirigami.Units.gridUnit * 12

    preferredRepresentation: compactRepresentation

    compactRepresentation: ClockButton {
        backend: root.backend
        expanded: root.expanded
        vertical: root.vertical
        showDate: Plasmoid.configuration.showDate
        showSeconds: Plasmoid.configuration.showSeconds
        timeFormat: Plasmoid.configuration.timeFormat
        onToggleRequested: root.expanded = !wasExpanded
    }

    fullRepresentation: PlasmaExtras.Representation {
        collapseMarginsHint: false

        Layout.minimumWidth: flyout.implicitWidth
        Layout.preferredWidth: flyout.implicitWidth
        Layout.maximumWidth: flyout.implicitWidth
        Layout.minimumHeight: flyout.implicitHeight
        Layout.preferredHeight: flyout.implicitHeight
        Layout.maximumHeight: flyout.implicitHeight

        contentItem: ClockFlyout {
            id: flyout
            backend: root.backend
            focus: true
        }

        Connections {
            target: root
            function onExpandedChanged(): void {
                if (root.expanded) {
                    flyout.reset();
                } else {
                    // as the notifications applet: everything shown is now read
                    root.backend.markAllRead();
                }
            }
        }
    }

    Component.onCompleted: {
        if (Plasmoid.hasOwnProperty("activationTogglesExpanded")) {
            Plasmoid.activationTogglesExpanded = true;
        }
    }
}
