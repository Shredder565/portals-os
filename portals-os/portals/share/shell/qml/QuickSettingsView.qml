// Portals shell: adapted from org.portals.quicksettings/contents/ui/QuickSettingsView.qml (keep the two in step).
/*
    The Quick Settings flyout (fullRepresentation content): toggle tiles,
    brightness / volume sliders, power mode, battery and a settings button;
    plus the Wi-Fi list and sound output pages.

    Takes everything from a Backend (Backend.qml); no Plasmoid.* here so
    tests/quicksettings/render.py can render it.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls as QQC2
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

Item {
    id: view

    required property var backend
    // draw an own rounded frame (test harness); in Plasma the dialog does it
    property bool framed: false

    // "main" | "wifi" | "output"
    property string page: "main"

    readonly property int pad: Kirigami.Units.gridUnit
    readonly property Item currentPage: page === "wifi" ? wifiPage : (page === "output" ? outputPage : mainPage)

    implicitWidth: Kirigami.Units.gridUnit * 20
    implicitHeight: currentPage.implicitHeight

    Layout.minimumWidth: implicitWidth
    Layout.preferredWidth: implicitWidth
    Layout.maximumWidth: implicitWidth
    Layout.minimumHeight: implicitHeight
    Layout.preferredHeight: implicitHeight
    Layout.maximumHeight: implicitHeight

    function reset(): void {
        page = "main";
        networkList.currentIndex = -1;
    }

    function tint(c: color, a: real): color {
        return Qt.rgba(c.r, c.g, c.b, a);
    }

    Keys.onEscapePressed: event => {
        if (page !== "main") {
            page = "main";
            event.accepted = true;
        } else {
            event.accepted = false;
        }
    }

    onPageChanged: backend.scanning = (page === "wifi")

    Rectangle {
        id: frame
        anchors.fill: parent
        visible: view.framed
        radius: Kirigami.Units.cornerRadius * 2 + 2
        color: Kirigami.Theme.backgroundColor
        border.width: 1
        border.color: view.tint(Kirigami.Theme.textColor, 0.12)
    }

    //BEGIN main page
    ColumnLayout {
        id: mainPage
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        visible: view.page === "main"
        spacing: 0

        GridLayout {
            id: tiles
            Layout.fillWidth: true
            Layout.margins: view.pad
            Layout.bottomMargin: Kirigami.Units.largeSpacing
            columns: 3
            columnSpacing: Kirigami.Units.largeSpacing + Kirigami.Units.smallSpacing
            // (shell) a tile never grows past a third, also when few are visible
            readonly property real tileWidth: (view.implicitWidth - view.pad * 2 - columnSpacing * 2) / 3
            rowSpacing: Kirigami.Units.largeSpacing

            QuickTile {
                id: wifiTile
                objectName: "wifiTile"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                Layout.maximumWidth: tiles.tileWidth
                visible: view.backend.wifiAvailable
                enabled: view.backend.wifiSwitchable
                iconName: view.backend.wifiEnabled ? "network-wireless-on" : "network-wireless-off"
                text: view.backend.activeWifiName !== "" ? view.backend.activeWifiName : i18n("Wi-Fi")
                checked: view.backend.wifiEnabled
                hasDetails: true
                onToggled: view.backend.setWifiEnabled(!view.backend.wifiEnabled)
                onDetailsRequested: view.page = "wifi"
            }

            QuickTile {
                objectName: "bluetoothTile"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                Layout.maximumWidth: tiles.tileWidth
                visible: view.backend.bluetoothAvailable
                iconName: view.backend.bluetoothOn ? "network-bluetooth-activated" : "network-bluetooth-inactive"
                text: view.backend.bluetoothStatusText !== "" ? view.backend.bluetoothStatusText : i18n("Bluetooth")
                checked: view.backend.bluetoothOn
                onToggled: view.backend.setBluetoothEnabled(!view.backend.bluetoothOn)
            }

            QuickTile {
                objectName: "airplaneTile"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                Layout.maximumWidth: tiles.tileWidth
                visible: view.backend.airplaneModeAvailable
                iconName: view.backend.airplaneMode ? "network-flightmode-on" : "network-flightmode-off"
                text: i18n("Airplane mode")
                checked: view.backend.airplaneMode
                onToggled: view.backend.setAirplaneMode(!view.backend.airplaneMode)
            }

            QuickTile {
                objectName: "dndTile"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                Layout.maximumWidth: tiles.tileWidth
                enabled: view.backend.dndAvailable
                iconName: view.backend.dndOn ? "notifications-disabled" : "notifications"
                text: i18n("Do not disturb")
                checked: view.backend.dndOn
                onToggled: view.backend.setDnd(!view.backend.dndOn)
            }

            QuickTile {
                objectName: "nightLightTile"
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                Layout.maximumWidth: tiles.tileWidth
                visible: view.backend.nightLightAvailable
                iconName: view.backend.nightLightOn ? "redshift-status-on" : "redshift-status-off"
                text: i18n("Night light")
                checked: view.backend.nightLightOn
                onToggled: view.backend.toggleNightLight()
            }
        }

        // one slider per display (usually just the built-in panel)
        Repeater {
            model: view.backend.brightnessAvailable ? view.backend.brightnessDisplays : null

            SliderRow {
                id: brightnessRow
                required property string displayName
                required property string label
                required property int brightness
                required property int maxBrightness

                objectName: "brightnessRow"
                Layout.fillWidth: true
                Layout.leftMargin: view.pad - Kirigami.Units.smallSpacing
                Layout.rightMargin: view.pad
                iconName: "video-display-brightness"
                iconToolTip: label
                accessibleName: i18n("Brightness of %1", label)
                from: 0
                to: Math.max(1, maxBrightness)
                stepSize: Math.max(1, maxBrightness / 100)
                value: brightness
                onMoved: value => view.backend.setBrightness(displayName, Math.round(value))
            }
        }

        SliderRow {
            id: volumeRow
            objectName: "volumeRow"
            Layout.fillWidth: true
            Layout.leftMargin: view.pad - Kirigami.Units.smallSpacing
            Layout.rightMargin: view.backend.sinkFilterModel.count > 1 ? view.pad - Kirigami.Units.smallSpacing : view.pad
            enabled: view.backend.hasSink
            iconName: view.backend.volumeIcon
            iconClickable: true
            iconToolTip: view.backend.muted ? i18n("Unmute") : i18n("Mute")
            accessibleName: i18n("Volume")
            from: 0
            to: 100
            value: view.backend.volumePercent
            valueText: view.backend.muted ? i18nc("volume is muted", "Muted") : view.backend.volumePercent + "%"
            hasDetails: view.backend.sinkFilterModel.count > 1
            detailsToolTip: i18n("Choose a sound output")
            onMoved: value => view.backend.setVolumePercent(value)
            onReleased: view.backend.playVolumeFeedback()
            onIconClicked: view.backend.toggleMute()
            onDetailsRequested: view.page = "output"
        }

        // Power mode (power-profiles-daemon)
        ColumnLayout {
            objectName: "powerModeRow"
            Layout.fillWidth: true
            Layout.leftMargin: view.pad
            Layout.rightMargin: view.pad
            Layout.topMargin: Kirigami.Units.smallSpacing
            visible: view.backend.powerProfilesAvailable
            spacing: Kirigami.Units.smallSpacing

            PlasmaComponents3.Label {
                text: i18n("Power mode")
                font: Kirigami.Theme.smallFont
                opacity: 0.75
            }

            Rectangle {
                Layout.fillWidth: true
                implicitHeight: Kirigami.Units.gridUnit * 1.8
                radius: Kirigami.Units.cornerRadius + 2
                color: view.tint(Kirigami.Theme.textColor, 0.07)
                border.width: 1
                border.color: view.tint(Kirigami.Theme.textColor, 0.10)

                RowLayout {
                    anchors.fill: parent
                    anchors.margins: 2
                    spacing: 2

                    Repeater {
                        model: [
                            { profile: "power-saver", label: i18nc("Power profile", "Power Save"), icon: "battery-profile-powersave" },
                            { profile: "balanced", label: i18nc("Power profile", "Balanced"), icon: "speedometer" },
                            { profile: "performance", label: i18nc("Power profile", "Performance"), icon: "battery-profile-performance" },
                        ].filter(p => view.backend.powerProfiles.indexOf(p.profile) >= 0)

                        delegate: Rectangle {
                            id: segment
                            required property var modelData
                            readonly property bool active: view.backend.activePowerProfile === modelData.profile
                            objectName: "profile-" + modelData.profile
                            Layout.fillWidth: true
                            Layout.fillHeight: true
                            radius: Kirigami.Units.cornerRadius + 1
                            color: active ? Kirigami.Theme.highlightColor
                                 : (segmentMouse.containsMouse ? view.tint(Kirigami.Theme.textColor, 0.08) : "transparent")

                            Accessible.role: Accessible.RadioButton
                            Accessible.name: modelData.label
                            Accessible.checked: active
                            Accessible.onPressAction: view.backend.setPowerProfile(modelData.profile)

                            PlasmaComponents3.Label {
                                anchors.centerIn: parent
                                width: parent.width - Kirigami.Units.smallSpacing * 2
                                horizontalAlignment: Text.AlignHCenter
                                elide: Text.ElideRight
                                text: segment.modelData.label
                                font: Kirigami.Theme.smallFont
                                color: segment.active ? Kirigami.Theme.highlightedTextColor : Kirigami.Theme.textColor
                            }
                            MouseArea {
                                id: segmentMouse
                                anchors.fill: parent
                                hoverEnabled: true
                                onClicked: view.backend.setPowerProfile(segment.modelData.profile)
                            }
                        }
                    }
                }
            }
        }

        // footer: battery left, settings right
        Item {
            Layout.fillWidth: true
            Layout.topMargin: view.pad
            implicitHeight: Kirigami.Units.gridUnit * 2.6

            Rectangle {
                // rounded only at the bottom, like the flyout
                anchors.fill: parent
                anchors.margins: view.framed ? 1 : 0
                anchors.topMargin: 0
                radius: view.framed ? frame.radius - 1 : 0
                color: view.tint(Kirigami.Theme.textColor, 0.045)
                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    height: parent.radius
                    color: parent.color
                }
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: view.tint(Kirigami.Theme.textColor, 0.08)
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: view.pad
                anchors.rightMargin: view.pad - Kirigami.Units.smallSpacing
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    objectName: "batteryInfo"
                    visible: view.backend.hasBattery
                    spacing: Kirigami.Units.smallSpacing
                    Kirigami.Icon {
                        Layout.preferredWidth: Kirigami.Units.iconSizes.smallMedium
                        Layout.preferredHeight: Layout.preferredWidth
                        source: view.backend.batteryIcon
                        isMask: true
                        color: Kirigami.Theme.textColor
                    }
                    PlasmaComponents3.Label {
                        objectName: "batteryLabel"
                        text: {
                            if (view.backend.fullyCharged) {
                                return i18n("%1% · Fully charged", view.backend.batteryPercent);
                            }
                            if (view.backend.charging) {
                                return i18n("%1% · Charging", view.backend.batteryPercent);
                            }
                            return i18n("%1%", view.backend.batteryPercent);
                        }
                    }
                }

                Item { Layout.fillWidth: true }

                PlasmaComponents3.ToolButton {
                    objectName: "settingsButton"
                    icon.name: "configure"
                    display: QQC2.AbstractButton.IconOnly
                    text: i18n("Open Portals Settings")
                    onClicked: view.backend.openSettings()
                    PlasmaComponents3.ToolTip.text: text
                    PlasmaComponents3.ToolTip.visible: hovered
                    PlasmaComponents3.ToolTip.delay: Kirigami.Units.toolTipDelay
                }
            }
        }
    }
    //END

    //BEGIN sub-page header
    component PageHeader: RowLayout {
        id: header
        property string title
        default property alias extra: extraItems.data
        Layout.fillWidth: true
        Layout.margins: view.pad - Kirigami.Units.smallSpacing
        Layout.bottomMargin: Kirigami.Units.smallSpacing
        spacing: Kirigami.Units.smallSpacing

        PlasmaComponents3.ToolButton {
            objectName: "backButton"
            icon.name: "go-previous"
            display: QQC2.AbstractButton.IconOnly
            text: i18n("Back")
            onClicked: view.page = "main"
        }
        Kirigami.Heading {
            Layout.fillWidth: true
            level: 3
            text: header.title
            elide: Text.ElideRight
        }
        RowLayout {
            id: extraItems
        }
    }
    //END

    //BEGIN Wi-Fi page
    ColumnLayout {
        id: wifiPage
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        visible: view.page === "wifi"
        spacing: 0

        PageHeader {
            title: i18n("Wi-Fi")
            PlasmaComponents3.Switch {
                objectName: "wifiSwitch"
                checked: view.backend.wifiEnabled
                enabled: view.backend.wifiSwitchable
                Accessible.name: i18n("Wi-Fi")
                onToggled: view.backend.setWifiEnabled(checked)
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: view.tint(Kirigami.Theme.textColor, 0.08)
        }

        Item {
            Layout.fillWidth: true
            implicitHeight: Kirigami.Units.gridUnit * 15

            ListView {
                id: networkList
                objectName: "networkList"
                anchors.fill: parent
                anchors.margins: Kirigami.Units.smallSpacing * 2
                clip: true
                visible: view.backend.wifiEnabled && !view.backend.airplaneMode
                currentIndex: -1
                spacing: 0
                boundsBehavior: Flickable.StopAtBounds
                model: view.backend.networkModel
                QQC2.ScrollBar.vertical: PlasmaComponents3.ScrollBar {}

                delegate: Loader {
                    id: rowLoader
                    required property var model
                    required property int index
                    width: ListView.view.width
                    // Wi-Fi only; wired/VPN connections live in the full KCM
                    active: view.backend.isWireless(model.Type)
                    visible: active
                    height: active && item ? item.implicitHeight : 0
                    sourceComponent: NetworkItem {
                        backend: view.backend
                        name: rowLoader.model.ItemUniqueName
                        connectionIcon: rowLoader.model.ConnectionIcon
                        connectionState: rowLoader.model.ConnectionState
                        type: rowLoader.model.Type
                        uuid: rowLoader.model.Uuid
                        securityType: rowLoader.model.SecurityType
                        connectionPath: rowLoader.model.ConnectionPath
                        devicePath: rowLoader.model.DevicePath
                        specificPath: rowLoader.model.SpecificPath
                        selected: networkList.currentIndex === rowLoader.index
                        onSelectRequested: networkList.currentIndex = (selected ? -1 : rowLoader.index)
                    }
                }
            }

            ColumnLayout {
                anchors.centerIn: parent
                width: parent.width - view.pad * 2
                visible: !networkList.visible
                spacing: Kirigami.Units.largeSpacing
                Kirigami.Icon {
                    Layout.alignment: Qt.AlignHCenter
                    Layout.preferredWidth: Kirigami.Units.iconSizes.large
                    Layout.preferredHeight: Layout.preferredWidth
                    source: view.backend.airplaneMode ? "network-flightmode-on" : "network-wireless-off"
                    isMask: true
                    color: Kirigami.Theme.textColor
                    opacity: 0.5
                }
                PlasmaComponents3.Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    opacity: 0.75
                    text: view.backend.airplaneMode ? i18n("Airplane mode is on") : i18n("Wi-Fi is turned off")
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: view.tint(Kirigami.Theme.textColor, 0.08)
        }

        PlasmaComponents3.ToolButton {
            Layout.alignment: Qt.AlignLeft
            Layout.margins: Kirigami.Units.smallSpacing * 2
            text: i18n("More Wi-Fi settings")
            onClicked: view.backend.run("portals settings network")
        }
    }
    //END

    //BEGIN sound output page
    ColumnLayout {
        id: outputPage
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        visible: view.page === "output"
        spacing: 0

        PageHeader {
            title: i18n("Sound output")
        }

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: 1
            color: view.tint(Kirigami.Theme.textColor, 0.08)
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.margins: Kirigami.Units.smallSpacing * 2
            Layout.bottomMargin: view.pad
            spacing: 0

            Repeater {
                model: view.backend.sinkFilterModel

                delegate: Item {
                    id: sinkRow
                    required property var model
                    readonly property bool isDefault: model.PulseObject ? model.PulseObject.default : false
                    objectName: "sink-" + model.Index
                    Layout.fillWidth: true
                    implicitHeight: Kirigami.Units.gridUnit * 2.4

                    Rectangle {
                        anchors.fill: parent
                        anchors.topMargin: 1
                        anchors.bottomMargin: 1
                        radius: Kirigami.Units.cornerRadius + 2
                        color: sinkMouse.containsMouse ? view.tint(Kirigami.Theme.textColor, 0.06) : "transparent"
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Kirigami.Units.largeSpacing
                        anchors.rightMargin: Kirigami.Units.largeSpacing
                        spacing: Kirigami.Units.largeSpacing
                        Rectangle {
                            // radio indicator
                            implicitWidth: Kirigami.Units.iconSizes.small
                            implicitHeight: implicitWidth
                            radius: width / 2
                            color: "transparent"
                            border.width: 2
                            border.color: sinkRow.isDefault ? Kirigami.Theme.highlightColor : view.tint(Kirigami.Theme.textColor, 0.5)
                            Rectangle {
                                anchors.centerIn: parent
                                width: parent.width / 2
                                height: width
                                radius: width / 2
                                visible: sinkRow.isDefault
                                color: Kirigami.Theme.highlightColor
                            }
                        }
                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            text: sinkRow.model.Description || sinkRow.model.Name
                            elide: Text.ElideRight
                        }
                    }
                    MouseArea {
                        id: sinkMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        onClicked: view.backend.setDefaultSink(sinkRow.model.PulseObject)
                    }
                }
            }
        }
    }
    //END
}
