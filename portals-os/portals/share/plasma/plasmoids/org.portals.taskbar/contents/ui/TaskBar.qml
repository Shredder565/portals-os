/*
    The visible bar: one icon button per TasksModel row, plus the group
    popup and the per-task context menu. Kept free of Plasmoid.* so it can
    be loaded with mocks (tests/taskbar/render.py).

    Click behaviour follows Plasma 6.3's code/tools.js activateTask(),
    with "group popup" as the grouped-task visualization.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import org.kde.plasma.core as PlasmaCore
import org.kde.kirigami as Kirigami
import org.kde.taskmanager as TaskManager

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
    property TaskButton groupParent: null
    property TaskContextMenu contextMenu: null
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

    function toggleGroupPopup(task: TaskButton): void {
        if (groupDialog.visible && groupParent === task) {
            closeGroupPopup();
            return;
        }
        task.hideToolTip();
        groupParent = task;
        groupDialog.visible = true;
    }

    function closeGroupPopup(): void {
        groupDialog.visible = false;
        groupParent = null;
    }

    function openContextMenu(task: TaskButton): void {
        if (!tasksModel) {
            return;
        }
        closeGroupPopup();
        task.hideToolTip();
        if (contextMenu) {
            contextMenu.close();
        }
        const url = task.model.LauncherUrlWithoutIcon ? task.model.LauncherUrlWithoutIcon.toString() : "";
        contextMenu = contextMenuComponent.createObject(bar, {
            visualParent: task,
            tasksModel: tasksModel,
            modelIndex: task.modelIndex(),
            location: bar.location,
            appName: task.model.AppName || task.model.display || "",
            launcherUrl: task.model.LauncherUrl ? task.model.LauncherUrl.toString() : url,
            launcherUrlWithoutIcon: url,
            pinned: url !== "" && tasksModel.launcherPosition(url) !== -1,
            isLauncher: !!task.model.IsLauncher,
            isGroup: !!task.model.IsGroupParent,
            canClose: task.model.IsClosable !== false,
            editable: bar.editable,
        });
        contextMenu.openRelative();
    }

    // Live reordering while dragging, like MouseHandler.qml: move the dragged
    // task onto the slot under the pointer, then syncLaunchers() on drop so
    // the new launcher order lands in launcherList (and thus the config).
    function dragMoved(task: TaskButton, scenePos: point): void {
        if (!tasksModel || tasksModel.sortMode !== TaskManager.TasksModel.SortManual) {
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

    PlasmaCore.Dialog {
        id: groupDialog

        visible: false
        type: PlasmaCore.Dialog.PopupMenu
        flags: Qt.WindowStaysOnTopHint
        hideOnWindowDeactivate: true
        location: bar.location
        visualParent: bar.groupParent

        onVisibleChanged: {
            if (!visible) {
                bar.groupParent = null;
            }
        }

        mainItem: GroupPopup {
            tasksModel: bar.tasksModel
            parentRow: bar.groupParent ? bar.groupParent.index : -1
            iconSize: Kirigami.Units.iconSizes.smallMedium
            onDone: bar.closeGroupPopup()
        }
    }

    Component {
        id: contextMenuComponent
        TaskContextMenu {
            onMenuClosed: {
                if (bar.contextMenu === this) {
                    bar.contextMenu = null;
                }
            }
        }
    }
}
