// Portals shell: adapted from org.portals.taskbar/contents/ui/TaskBar.qml (keep the two in step).
/*
    The visible bar: one icon button per TasksModel row (portals/shell/tasks.py,
    same API as TaskManager.TasksModel). The group popup and the per-task
    menu are shown by the shell's popup layer (OverlayContent.qml) through the
    `shell` object, because the bar's own surface is only as tall as the bar.

    Click behaviour follows Plasma 6.3's code/tools.js activateTask(),
    with "group popup" as the grouped-task visualization.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import "compat/core" as PlasmaCore
import "compat/kirigami" as Kirigami

Item {
    id: bar

    // TaskManager.TasksModel (set by main.qml once the launcher list is loaded)
    property var tasksModel: null
    property bool vertical: false
    property int location: PlasmaCore.Types.BottomEdge
    // false when the applet is SystemImmutable: no pinning / reordering
    property bool editable: true

    readonly property int thickness: vertical ? width : height
    // Icon size follows the panel thickness (Windows 11: 24px icons in a 48px bar)
    readonly property int iconSize: Math.max(Kirigami.Units.iconSizes.small, Math.round(thickness * 0.56))
    readonly property int buttonLength: Math.max(Kirigami.Units.iconSizes.small + 8, Math.round(thickness * 1.04))

    property Item dragSource: null
    // the shell's popup layer (portals/shell/app.py Shell); null in tests
    property var shell: null
    readonly property int groupRow: shell ? shell.groupRow : -1
    readonly property TaskButton groupParent: groupRow >= 0 ? taskRepeater.itemAt(groupRow) as TaskButton : null
    readonly property var contextMenu: shell && shell.popup === "taskmenu" ? shell : null
    readonly property bool groupPopupOpen: groupParent !== null
    readonly property bool contextMenuOpen: contextMenu !== null

    implicitWidth: taskGrid.implicitWidth
    implicitHeight: taskGrid.implicitHeight

    function activateTaskAt(i: int): void {
        const task = taskRepeater.itemAt(i) as TaskButton;
        if (task) {
            leftClick(task);
        }
    }

    function leftClick(task: TaskButton): void {
        if (!tasksModel) {
            return;
        }
        const index = task.modelIndex();
        if (task.model.IsGroupParent) {
            toggleGroupPopup(task);
        } else if (task.model.IsMinimized) {
            tasksModel.requestToggleMinimized(index);
            tasksModel.requestActivate(index);
        } else if (task.model.IsActive) {
            tasksModel.requestToggleMinimized(index);
        } else {
            // For launchers this starts the app.
            tasksModel.requestActivate(index);
        }
    }

    function middleClick(task: TaskButton): void {
        if (tasksModel) {
            tasksModel.requestNewInstance(task.modelIndex());
        }
    }

    // x of a task's centre in the bar window (the popup layer has the same x axis)
    function taskCenterX(task: TaskButton): real {
        return task.mapToItem(null, task.width / 2, 0).x;
    }

    function toggleGroupPopup(task: TaskButton): void {
        if (shell) {
            shell.toggleGroupPopup(task.index, taskCenterX(task));
        }
    }

    function closeGroupPopup(): void {
        if (shell && shell.popup === "group") {
            shell.closePopup();
        }
    }

    function openContextMenu(task: TaskButton): void {
        if (!tasksModel || !shell) {
            return;
        }
        const url = task.model.LauncherUrlWithoutIcon ? task.model.LauncherUrlWithoutIcon.toString() : "";
        shell.openTaskMenu({
            row: task.index,
            x: taskCenterX(task),
            appName: task.model.AppName || task.model.display || "",
            launcherUrl: url,
            pinned: url !== "" && tasksModel.launcherPosition(url) !== -1,
            isLauncher: !!task.model.IsLauncher,
            isGroup: !!task.model.IsGroupParent,
            canClose: task.model.IsClosable !== false,
            canNewInstance: task.model.CanLaunchNewInstance !== false,
            editable: bar.editable,
        });
    }

    // Live reordering while dragging, like MouseHandler.qml: move the dragged
    // task onto the slot under the pointer, then syncLaunchers() on drop so
    // the new launcher order lands in launcherList (and thus the config).
    function dragMoved(task: TaskButton, scenePos: point): void {
        if (!tasksModel || tasksModel.sortMode !== 1 /* SortManual */) {
            return;
        }
        const p = taskGrid.mapFromItem(null, scenePos.x, scenePos.y);
        const above = taskGrid.childAt(p.x, p.y) as TaskButton;
        if (!above || above === task || above.index === task.index) {
            return;
        }
        // Pinned apps reorder among pinned apps, running ones among running ones.
        if (above.pinned !== task.pinned) {
            return;
        }
        tasksModel.move(task.index, above.index);
    }

    function dragFinished(): void {
        if (tasksModel) {
            tasksModel.syncLaunchers();
        }
    }

    Grid {
        id: taskGrid

        anchors.centerIn: parent
        columns: bar.vertical ? 1 : Math.max(1, taskRepeater.count)
        rows: bar.vertical ? Math.max(1, taskRepeater.count) : 1
        spacing: Math.round(Kirigami.Units.smallSpacing / 2)

        move: Transition {
            NumberAnimation {
                properties: "x,y"
                duration: Kirigami.Units.shortDuration
                easing.type: Easing.OutCubic
            }
        }

        Repeater {
            id: taskRepeater
            model: bar.tasksModel

            delegate: TaskButton {
                taskBar: bar
                tasksModel: bar.tasksModel
            }
        }
    }

    Connections {
        target: bar.tasksModel
        // Row indices of the group may be stale after a reset.
        function onModelReset(): void {
            bar.closeGroupPopup();
        }
    }
}
