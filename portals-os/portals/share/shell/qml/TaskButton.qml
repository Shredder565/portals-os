// Portals shell: adapted from org.portals.taskbar/contents/ui/TaskButton.qml (keep the two in step).
/*
    One taskbar slot: app icon, hover plate and the running indicator pill.
    Root is a PlasmaCore.ToolTipArea like Plasma's own Task.qml.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import "compat/core" as PlasmaCore
import "compat/kirigami" as Kirigami

PlasmaCore.ToolTipArea {
    id: task

    required property var model
    required property int index

    property Item taskBar   // TaskBar (typed as Item: Qt 6.9 rejects the TaskBar <-> TaskButton type cycle)
    property var tasksModel

    readonly property bool isLauncher: model.IsLauncher === true
    readonly property bool isGroup: model.IsGroupParent === true
    readonly property bool isActive: model.IsActive === true
    readonly property bool isMinimized: model.IsMinimized === true
    readonly property bool demandsAttention: model.IsDemandingAttention === true
    readonly property bool running: !isLauncher && model.IsStartup !== true
    readonly property bool pinned: isLauncher || model.HasLauncher === true
    readonly property bool hovered: hoverHandler.hovered
    readonly property bool pressed: leftTap.pressed
    readonly property bool dragging: taskBar !== null && taskBar.dragSource === task
    readonly property bool popupOpen: taskBar !== null && taskBar.groupParent === task

    readonly property int edge: taskBar ? taskBar.location : PlasmaCore.Types.BottomEdge
    readonly property bool vertical: taskBar ? taskBar.vertical : false

    width: vertical ? (taskBar ? taskBar.thickness : 48) : (taskBar ? taskBar.buttonLength : 48)
    height: vertical ? (taskBar ? taskBar.buttonLength : 48) : (taskBar ? taskBar.thickness : 48)

    function modelIndex(): var {
        return tasksModel.makeModelIndex(index);
    }

    // Titles of this task's window(s), one per line.
    function windowTitles(): string {
        if (!tasksModel || !running) {
            return "";
        }
        if (!isGroup) {
            return model.display || "";
        }
        const parentIndex = tasksModel.makeModelIndex(index);
        const titles = [];
        for (let i = 0; i < tasksModel.rowCount(parentIndex); ++i) {
            titles.push(tasksModel.data(tasksModel.makeModelIndex(index, i), Qt.DisplayRole));
        }
        return titles.join("\n");
    }

    mainText: model.AppName || model.display || ""
    // depend on ChildCount/display so the list refreshes while hovered
    subText: (hovered && model.ChildCount >= 0 && model.display !== undefined) ? windowTitles() : ""
    textFormat: Text.PlainText
    icon: model.decoration
    location: edge
    active: !dragging && !popupOpen && !(taskBar && taskBar.contextMenu)

    onIsGroupChanged: {
        if (!isGroup && popupOpen) {
            taskBar.closeGroupPopup();
        }
    }

    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: mainText
    Accessible.description: subText
    Keys.onReturnPressed: taskBar.leftClick(task)
    Keys.onEnterPressed: taskBar.leftClick(task)
    Keys.onSpacePressed: taskBar.leftClick(task)
    Keys.onMenuPressed: taskBar.openContextMenu(task)

    HoverHandler {
        id: hoverHandler
    }

    TapHandler {
        id: leftTap
        acceptedButtons: Qt.LeftButton
        onTapped: task.taskBar.leftClick(task)
    }

    TapHandler {
        acceptedButtons: Qt.MiddleButton
        onTapped: task.taskBar.middleClick(task)
    }

    TapHandler {
        acceptedButtons: Qt.RightButton
        onTapped: task.taskBar.openContextMenu(task)
    }

    DragHandler {
        id: dragHandler
        target: null
        enabled: task.taskBar !== null && task.taskBar.editable
        acceptedButtons: Qt.LeftButton
        xAxis.enabled: !task.vertical
        yAxis.enabled: task.vertical

        onActiveChanged: {
            if (active) {
                task.hideImmediately();
                task.taskBar.closeGroupPopup();
                task.taskBar.dragSource = task;
            } else if (task.taskBar.dragSource === task) {
                task.taskBar.dragSource = null;
                task.taskBar.dragFinished();
            }
        }
        onCentroidChanged: {
            if (active) {
                task.taskBar.dragMoved(task, centroid.scenePosition);
            }
        }
    }

    // Hover / active / pressed plate
    Rectangle {
        id: plate
        anchors.fill: parent
        anchors.margins: Math.max(2, Math.round(Math.min(task.width, task.height) * 0.07))
        radius: Kirigami.Units.cornerRadius !== undefined ? Kirigami.Units.cornerRadius : 5
        color: Kirigami.Theme.textColor
        opacity: task.pressed ? 0.06
            : (task.dragging ? 0.16
            : (task.hovered || task.activeFocus || task.popupOpen ? (task.isActive ? 0.16 : 0.10)
            : (task.isActive ? 0.10 : 0)))
        Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
    }

    // Attention: a soft pulsing tint over the plate
    Rectangle {
        anchors.fill: plate
        radius: plate.radius
        color: task.attentionColor
        visible: task.demandsAttention
        opacity: 0
        SequentialAnimation on opacity {
            running: task.demandsAttention
            loops: Animation.Infinite
            NumberAnimation { to: 0.28; duration: Kirigami.Units.veryLongDuration * 2; easing.type: Easing.InOutSine }
            NumberAnimation { to: 0.08; duration: Kirigami.Units.veryLongDuration * 2; easing.type: Easing.InOutSine }
        }
    }

    readonly property color attentionColor: Kirigami.Theme.neutralTextColor !== undefined
        ? Kirigami.Theme.neutralTextColor : "#F2A33A"

    Kirigami.Icon {
        id: appIcon
        anchors.centerIn: parent
        // keep clear of the indicator pill
        anchors.verticalCenterOffset: task.vertical ? 0 : (task.edge === PlasmaCore.Types.TopEdge ? 1 : -1)
        width: task.taskBar ? task.taskBar.iconSize : Kirigami.Units.iconSizes.medium
        height: width
        source: task.model.decoration
        fallback: "application-x-executable"
        roundToIconSize: false
        active: task.hovered
        scale: task.pressed ? 0.86 : 1
        Behavior on scale { NumberAnimation { duration: Kirigami.Units.shortDuration; easing.type: Easing.OutCubic } }
    }

    // Running indicator: short = running, long + accent = active,
    // amber + pulsing = demanding attention.
    Rectangle {
        id: pill

        readonly property int thick: Math.max(3, Math.round(Math.min(task.width, task.height) * 0.06))
        readonly property int longSide: task.isActive || task.demandsAttention
            ? Math.round(Math.min(task.width, task.height) * 0.30)
            : Math.round(Math.min(task.width, task.height) * 0.12)
        readonly property int gap: Math.max(1, Math.round(Math.min(task.width, task.height) * 0.04))

        visible: task.running
        width: task.vertical ? thick : Math.max(thick * 2, longSide)
        height: task.vertical ? Math.max(thick * 2, longSide) : thick
        radius: thick / 2
        color: task.demandsAttention ? task.attentionColor
            : (task.isActive ? Kirigami.Theme.highlightColor : Kirigami.Theme.textColor)
        opacity: task.isActive || task.demandsAttention ? 1 : (task.isMinimized ? 0.45 : 0.65)

        x: task.vertical
            ? (task.edge === PlasmaCore.Types.RightEdge ? task.width - width - gap : gap)
            : Math.round((task.width - width) / 2)
        y: task.vertical
            ? Math.round((task.height - height) / 2)
            : (task.edge === PlasmaCore.Types.TopEdge ? gap : task.height - height - gap)

        Behavior on width { NumberAnimation { duration: Kirigami.Units.longDuration; easing.type: Easing.OutCubic } }
        Behavior on height { NumberAnimation { duration: Kirigami.Units.longDuration; easing.type: Easing.OutCubic } }
        Behavior on color { ColorAnimation { duration: Kirigami.Units.longDuration } }

        SequentialAnimation on scale {
            running: task.demandsAttention
            loops: Animation.Infinite
            alwaysRunToEnd: true
            NumberAnimation { to: 1.25; duration: Kirigami.Units.veryLongDuration; easing.type: Easing.InOutSine }
            NumberAnimation { to: 1; duration: Kirigami.Units.veryLongDuration; easing.type: Easing.InOutSine }
        }
    }
}
