/*
    Portals Taskbar — a Windows 11-style, icon-only task manager for Plasma 6.

    The TasksModel setup mirrors Plasma 6.3's own icon task manager
    (plasma-desktop/applets/taskmanager/package/contents/ui/main.qml with
    Plasmoid.pluginName === "org.kde.plasma.icontasks", i.e. iconsOnly,
    manual sorting, grouped by application, group popups), so the
    org.kde.taskmanager backend behaves the way it does there.

    The visible bar lives in TaskBar.qml so it can be rendered with mocks.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import org.kde.plasma.plasmoid
import org.kde.plasma.core as PlasmaCore
import org.kde.kirigami as Kirigami
import org.kde.taskmanager as TaskManager

PlasmoidItem {
    id: root

    readonly property bool vertical: Plasmoid.formFactor === PlasmaCore.Types.Vertical

    preferredRepresentation: fullRepresentation
    Plasmoid.constraintHints: Plasmoid.CanFillArea

    // Size to content so the panel spacers around us can center the bar.
    Layout.fillWidth: false
    Layout.fillHeight: false
    Layout.minimumWidth: vertical ? 0 : (tasksModel.count === 0 ? Kirigami.Units.gridUnit : taskBar.implicitWidth)
    Layout.minimumHeight: !vertical ? 0 : (tasksModel.count === 0 ? Kirigami.Units.gridUnit : taskBar.implicitHeight)
    Layout.preferredWidth: vertical ? Kirigami.Units.gridUnit * 2 : Layout.minimumWidth
    Layout.preferredHeight: !vertical ? Kirigami.Units.gridUnit * 2 : Layout.minimumHeight
    Layout.maximumWidth: vertical ? -1 : Layout.minimumWidth
    Layout.maximumHeight: !vertical ? -1 : Layout.minimumHeight

    readonly property TaskManager.TasksModel tasksModel: TaskManager.TasksModel {
        id: tasksModel

        virtualDesktop: virtualDesktopInfo.currentDesktop
        screenGeometry: Plasmoid.containment.screenGeometry
        activity: activityInfo.currentActivity

        filterByVirtualDesktop: Plasmoid.configuration.showOnlyCurrentDesktop
        filterByScreen: Plasmoid.configuration.showOnlyCurrentScreen
        filterByActivity: Plasmoid.configuration.showOnlyCurrentActivity

        // icontasks + "manually" sorting: a running pinned app takes its
        // launcher's place; unpinned windows follow the pinned ones.
        hideActivatedLaunchers: true
        sortMode: TaskManager.TasksModel.SortManual
        launchInPlace: true
        separateLaunchers: true

        groupMode: TaskManager.TasksModel.GroupApplications
        groupInline: false

        onLauncherListChanged: {
            Plasmoid.configuration.launchers = launcherList;
        }

        Component.onCompleted: {
            launcherList = Plasmoid.configuration.launchers;
            // Hook up the view only after the launcher churn (as upstream).
            taskBar.tasksModel = tasksModel;
        }
    }

    TaskManager.VirtualDesktopInfo {
        id: virtualDesktopInfo
    }

    TaskManager.ActivityInfo {
        id: activityInfo
    }

    Connections {
        target: Plasmoid.configuration

        function onLaunchersChanged(): void {
            tasksModel.launcherList = Plasmoid.configuration.launchers;
        }
    }

    Binding {
        target: Plasmoid
        property: "status"
        value: tasksModel.anyTaskDemandsAttention ? PlasmaCore.Types.NeedsAttentionStatus : PlasmaCore.Types.PassiveStatus
        restoreMode: Binding.RestoreBinding
    }

    TaskBar {
        id: taskBar
        anchors.fill: parent
        vertical: root.vertical
        location: Plasmoid.location
        editable: Plasmoid.immutability !== PlasmaCore.Types.SystemImmutable
    }

    // Plasmashell calls this for Meta+<number>.
    function activateTaskAtIndex(index: var): void {
        if (typeof index === "number") {
            taskBar.activateTaskAt(index);
        }
    }
}
