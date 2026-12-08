/*
    Portals Start — a Windows 11-style launcher for Plasma 6.

    Model setup deliberately mirrors Plasma 6.3 Kickoff
    (plasma-desktop/applets/kickoff/package/contents/ui/main.qml) so the
    private org.kde.plasma.private.kicker backend is used the same way.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import org.kde.plasma.plasmoid
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.components as PlasmaComponents3
import org.kde.kirigami as Kirigami
import org.kde.plasma.private.kicker as Kicker
import org.kde.plasma.private.sessions as Sessions
import org.kde.coreaddons as KCoreAddons

PlasmoidItem {
    id: root

    readonly property bool vertical: Plasmoid.formFactor === PlasmaCore.Types.Vertical

    //BEGIN Models (same backend and properties as Kickoff 6.3)
    readonly property Kicker.RootModel rootModel: Kicker.RootModel {
        autoPopulate: false

        appletInterface: root

        appNameFormat: 0 // name only, like Windows
        flat: true
        sorted: true
        showSeparators: false
        showTopLevelItems: true

        showAllApps: true
        showAllAppsCategorized: false
        showRecentApps: false
        showRecentDocs: false
        showPowerSession: false
        showFavoritesPlaceholder: true

        Component.onCompleted: {
            favoritesModel.initForClient("org.portals.start.favorites.instance-" + Plasmoid.id)

            if (!Plasmoid.configuration.favoritesPortedToKAstats) {
                if (favoritesModel.count < 1) {
                    favoritesModel.portOldFavorites(Plasmoid.configuration.favorites);
                }
                Plasmoid.configuration.favoritesPortedToKAstats = true;
            }
        }
    }

    readonly property Kicker.RunnerModel runnerModel: Kicker.RunnerModel {
        // query is pushed from MenuView's search field
        onRequestUpdateQuery: query => {
            if (root.fullRepresentationItem) {
                root.fullRepresentationItem.setSearchText(query);
            }
        }
        appletInterface: root
        mergeResults: true
        favoritesModel: root.rootModel.favoritesModel
    }

    readonly property Kicker.RecentUsageModel recentUsageModel: Kicker.RecentUsageModel {
        favoritesModel: root.rootModel.favoritesModel
    }

    readonly property Sessions.SessionManagement sessionManagement: Sessions.SessionManagement {}

    readonly property KCoreAddons.KUser kuser: KCoreAddons.KUser {}
    //END

    function iconUrl(icon) {
        if (!icon) {
            return "start-here-kde-symbolic";
        }
        return icon.startsWith("/") ? "file://" + icon : icon;
    }

    Plasmoid.icon: Plasmoid.configuration.icon

    switchWidth: fullRepresentationItem ? fullRepresentationItem.Layout.minimumWidth : -1
    switchHeight: fullRepresentationItem ? fullRepresentationItem.Layout.minimumHeight : -1

    preferredRepresentation: compactRepresentation

    compactRepresentation: MouseArea {
        id: startButton

        readonly property bool inPanel: [
            PlasmaCore.Types.TopEdge,
            PlasmaCore.Types.RightEdge,
            PlasmaCore.Types.BottomEdge,
            PlasmaCore.Types.LeftEdge,
        ].includes(Plasmoid.location)

        property bool wasExpanded: false

        implicitWidth: Kirigami.Units.iconSizes.large
        implicitHeight: Kirigami.Units.iconSizes.large
        Layout.minimumWidth: root.vertical ? -1 : (inPanel ? height : Kirigami.Units.iconSizes.small)
        Layout.minimumHeight: root.vertical ? width : -1
        Layout.maximumWidth: root.vertical ? -1 : Layout.minimumWidth

        hoverEnabled: true
        Accessible.name: Plasmoid.title
        Accessible.role: Accessible.Button

        onPressed: wasExpanded = root.expanded
        onClicked: root.expanded = !wasExpanded

        // Subtle Windows-like hover / pressed plate behind the icon
        Rectangle {
            anchors.fill: parent
            anchors.margins: Math.round(Kirigami.Units.smallSpacing / 2)
            radius: Kirigami.Units.smallSpacing
            color: Kirigami.Theme.textColor
            opacity: root.expanded ? 0.14 : (startButton.containsMouse ? 0.08 : 0)
            Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
        }

        Kirigami.Icon {
            id: buttonIcon
            anchors.centerIn: parent
            width: Math.min(parent.width, parent.height) * 0.7
            height: width
            source: root.iconUrl(Plasmoid.configuration.icon)
            fallback: "start-here-kde-symbolic"
            active: startButton.containsMouse
            scale: startButton.pressed ? 0.88 : 1
            Behavior on scale { NumberAnimation { duration: Kirigami.Units.shortDuration } }
        }
    }

    fullRepresentation: MenuView {
        id: menuView
        focus: true

        rootModel: root.rootModel
        runnerModel: root.runnerModel
        recentModel: root.recentUsageModel
        session: root.sessionManagement
        userName: root.kuser.fullName !== "" ? root.kuser.fullName : root.kuser.loginName
        avatarSource: root.kuser.faceIconUrl ? root.kuser.faceIconUrl.toString() : ""

        onCloseRequested: root.expanded = false

        Connections {
            target: root
            function onExpandedChanged() {
                if (root.expanded) {
                    menuView.reset();
                }
            }
        }

        Component.onCompleted: root.rootModel.refresh()
    }

    Kicker.ProcessRunner {
        id: processRunner
    }

    Plasmoid.contextualActions: [
        PlasmaCore.Action {
            text: i18n("Edit Applications…")
            icon.name: "kmenuedit"
            visible: Plasmoid.immutability !== PlasmaCore.Types.SystemImmutable
            onTriggered: processRunner.runMenuEditor()
        }
    ]

    Component.onCompleted: {
        if (Plasmoid.hasOwnProperty("activationTogglesExpanded")) {
            Plasmoid.activationTogglesExpanded = true;
        }
    }
}
