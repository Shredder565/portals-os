/*
    Portals Quick Settings — a Windows 11-style network / volume / battery
    button with a Quick Settings flyout, for Plasma 6.

    All system state comes from the upstream Plasma 6.3 QML models (see
    Backend.qml); this file only wires them to the panel button and the
    flyout. Plasma's own tray applets for network, volume, battery,
    brightness and Bluetooth can be hidden in the System Tray settings.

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

    readonly property Backend backend: Backend {
        expanded: root.expanded
        settingsCommand: Plasmoid.configuration.settingsCommand || "portals settings"
    }

    toolTipMainText: i18n("Quick Settings")
    toolTipSubText: compactRepresentationItem ? compactRepresentationItem.toolTipText : ""

    switchWidth: Kirigami.Units.gridUnit * 12
    switchHeight: Kirigami.Units.gridUnit * 12

    preferredRepresentation: compactRepresentation

    compactRepresentation: PanelButton {
        backend: root.backend
        expanded: root.expanded
        vertical: root.vertical
        showBattery: Plasmoid.configuration.showBatteryIcon
        onToggleRequested: root.expanded = !wasExpanded
    }

    // Representation + collapseMarginsHint: the flyout reaches the dialog
    // edges (footer bar), like Plasma's own Networks / Volume popups.
    fullRepresentation: PlasmaExtras.Representation {
        collapseMarginsHint: true

        Layout.minimumWidth: flyout.implicitWidth
        Layout.preferredWidth: flyout.implicitWidth
        Layout.maximumWidth: flyout.implicitWidth
        Layout.minimumHeight: flyout.implicitHeight
        Layout.preferredHeight: flyout.implicitHeight
        Layout.maximumHeight: flyout.implicitHeight

        contentItem: QuickSettingsView {
            id: flyout
            backend: root.backend
            focus: true
        }

        Connections {
            target: root
            function onExpandedChanged(): void {
                if (!root.expanded) {
                    flyout.reset();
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
