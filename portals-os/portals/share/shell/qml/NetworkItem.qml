// Portals shell: adapted from org.portals.quicksettings/contents/ui/NetworkItem.qml (keep the two in step).
/*
    One row of the Wi-Fi list (a PlasmaNM.AppletProxyModel row, roles as in
    plasma-nm libs/models/networkmodel.cpp). Clicking selects it and shows
    Connect / Disconnect (and a password field for new secured networks).

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

Item {
    id: item

    // copies of the model roles of the same (upper case) names
    property string name
    property string connectionIcon
    property int connectionState
    property int type
    property string uuid
    property int securityType
    property string connectionPath
    property string devicePath
    property string specificPath

    required property var backend
    property bool selected: false
    property bool askPassword: false

    signal selectRequested()

    readonly property var row: ({
        Uuid: uuid, Type: type, SecurityType: securityType, ConnectionState: connectionState,
        ConnectionPath: connectionPath, DevicePath: devicePath, SpecificPath: specificPath
    })
    readonly property bool connected: backend.isConnected(row)
    // states from plasma-nm's Enums::ConnectionStatus: 1 Activating, 2 Activated, 3 Deactivating
    readonly property string statusText: {
        const secured = securityType > 0;
        switch (connectionState) {
        case 1: return i18n("Connecting…");
        case 2: return secured ? i18n("Connected, secured") : i18n("Connected");
        case 3: return i18n("Disconnecting…");
        }
        return secured ? i18n("Secured") : i18n("Open");
    }

    implicitWidth: Kirigami.Units.gridUnit * 18
    implicitHeight: content.implicitHeight + Kirigami.Units.smallSpacing * 3

    onSelectedChanged: if (!selected) { askPassword = false; passwordField.text = ""; }

    function tint(c: color, a: real): color {
        return Qt.rgba(c.r, c.g, c.b, a);
    }

    function activate(): void {
        if (connected) {
            backend.disconnectNetwork(row);
        } else if (backend.needsPassword(row) && !askPassword) {
            askPassword = true;
            passwordField.forceActiveFocus();
        } else if (askPassword) {
            if (passwordField.text.length > 0) {
                backend.connectNetwork(row, passwordField.text);
                askPassword = false;
            }
        } else {
            backend.connectNetwork(row, "");
        }
    }

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: 1
        anchors.bottomMargin: 1
        radius: Kirigami.Units.cornerRadius + 2
        color: item.selected ? item.tint(Kirigami.Theme.textColor, 0.09)
             : (hover.hovered ? item.tint(Kirigami.Theme.textColor, 0.06) : "transparent")
    }

    HoverHandler {
        id: hover
    }

    TapHandler {
        onTapped: item.selectRequested()
    }

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        anchors.leftMargin: Kirigami.Units.largeSpacing
        anchors.rightMargin: Kirigami.Units.largeSpacing
        spacing: Kirigami.Units.smallSpacing

        RowLayout {
            Layout.fillWidth: true
            spacing: Kirigami.Units.largeSpacing

            Kirigami.Icon {
                Layout.preferredWidth: Kirigami.Units.iconSizes.smallMedium
                Layout.preferredHeight: Layout.preferredWidth
                source: item.connectionIcon
                isMask: true
                color: item.connected ? Kirigami.Theme.highlightColor : Kirigami.Theme.textColor
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                PlasmaComponents3.Label {
                    Layout.fillWidth: true
                    text: item.name
                    elide: Text.ElideRight
                    font.weight: item.connected ? Font.DemiBold : Font.Normal
                }
                PlasmaComponents3.Label {
                    Layout.fillWidth: true
                    text: item.statusText
                    elide: Text.ElideRight
                    font: Kirigami.Theme.smallFont
                    opacity: 0.7
                }
            }
        }

        PlasmaComponents3.TextField {
            id: passwordField
            Layout.fillWidth: true
            Layout.leftMargin: Kirigami.Units.iconSizes.smallMedium + Kirigami.Units.largeSpacing
            visible: item.selected && item.askPassword
            echoMode: TextInput.Password
            placeholderText: i18n("Enter the network security key")
            onAccepted: item.activate()
        }

        RowLayout {
            Layout.fillWidth: true
            visible: item.selected
            Item { Layout.fillWidth: true }
            PlasmaComponents3.Button {
                id: actionButton
                text: item.connected ? i18n("Disconnect") : (item.askPassword ? i18n("Next") : i18n("Connect"))
                highlighted: !item.connected
                enabled: !item.askPassword || passwordField.text.length >= 8 || item.securityType === 1 /* StaticWep */
                onClicked: item.activate()
            }
        }
    }
}
