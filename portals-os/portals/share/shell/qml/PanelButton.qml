// Portals shell: adapted from org.portals.quicksettings/contents/ui/PanelButton.qml (keep the two in step).
/*
    Panel button (compactRepresentation): network, volume and battery
    icons on one shared hover plate. Scrolling changes the volume.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/kirigami" as Kirigami

MouseArea {
    id: button

    required property var backend
    property bool expanded: false
    property bool vertical: false
    property bool showBattery: true

    readonly property int iconSize: Kirigami.Units.iconSizes.small + 2
    readonly property int padding: Kirigami.Units.smallSpacing * 2

    property int wheelDelta: 0

    signal toggleRequested()

    implicitWidth: icons.implicitWidth + (vertical ? 0 : padding * 2)
    implicitHeight: icons.implicitHeight + (vertical ? padding * 2 : 0)

    Layout.minimumWidth: vertical ? 0 : implicitWidth
    Layout.maximumWidth: vertical ? -1 : implicitWidth
    Layout.minimumHeight: vertical ? implicitHeight : 0
    Layout.maximumHeight: vertical ? implicitHeight : -1

    hoverEnabled: true
    acceptedButtons: Qt.LeftButton | Qt.MiddleButton

    Accessible.role: Accessible.Button
    Accessible.name: i18n("Quick Settings")
    Accessible.description: toolTipText
    Accessible.onPressAction: toggleRequested()

    property bool wasExpanded: false
    onPressed: mouse => { wasExpanded = expanded; }
    onClicked: mouse => {
        if (mouse.button === Qt.MiddleButton) {
            backend.toggleMute();
        } else {
            toggleRequested();
        }
    }
    onWheel: wheel => {
        const delta = (wheel.inverted ? -1 : 1) * (wheel.angleDelta.y ? wheel.angleDelta.y : -wheel.angleDelta.x);
        wheelDelta += delta;
        const step = backend.volumeConfig.volumeStep > 0 ? backend.volumeConfig.volumeStep : 5;
        // 120 == one wheel notch (same accumulation as plasma-pa)
        while (wheelDelta >= 120) {
            wheelDelta -= 120;
            backend.setVolumePercent(backend.volumePercent + step);
        }
        while (wheelDelta <= -120) {
            wheelDelta += 120;
            backend.setVolumePercent(backend.volumePercent - step);
        }
    }

    readonly property string toolTipText: {
        const lines = [];
        lines.push(backend.networkStatusText !== "" ? backend.networkStatusText : i18n("No network connection"));
        if (backend.hasSink) {
            lines.push(backend.muted ? i18n("Audio muted") : i18n("Volume at %1%", backend.volumePercent));
        }
        if (backend.hasBattery) {
            lines.push(backend.charging ? i18n("Battery at %1%, charging", backend.batteryPercent)
                                        : i18n("Battery at %1%", backend.batteryPercent));
        }
        return lines.join("\n");
    }

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: button.vertical ? 0 : Kirigami.Units.smallSpacing
        anchors.bottomMargin: button.vertical ? 0 : Kirigami.Units.smallSpacing
        anchors.leftMargin: button.vertical ? Kirigami.Units.smallSpacing : 0
        anchors.rightMargin: button.vertical ? Kirigami.Units.smallSpacing : 0
        radius: Kirigami.Units.cornerRadius + 1
        color: Kirigami.Theme.textColor
        opacity: button.expanded ? 0.14 : (button.containsMouse ? 0.08 : 0)
        Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
    }

    GridLayout {
        id: icons
        anchors.centerIn: parent
        flow: button.vertical ? GridLayout.TopToBottom : GridLayout.LeftToRight
        rowSpacing: Kirigami.Units.smallSpacing * 2
        columnSpacing: Kirigami.Units.smallSpacing * 2

        Kirigami.Icon {
            objectName: "networkIcon"
            Layout.preferredWidth: button.iconSize
            Layout.preferredHeight: button.iconSize
            source: button.backend.networkIcon
            active: button.containsMouse
        }
        Kirigami.Icon {
            objectName: "volumeIcon"
            Layout.preferredWidth: button.iconSize
            Layout.preferredHeight: button.iconSize
            visible: button.backend.hasSink
            source: button.backend.volumeIcon
            active: button.containsMouse
        }
        Kirigami.Icon {
            objectName: "batteryIcon"
            Layout.preferredWidth: button.iconSize
            Layout.preferredHeight: button.iconSize
            visible: button.showBattery && button.backend.hasBattery
            source: button.backend.batteryIcon
            active: button.containsMouse
        }
    }
}
