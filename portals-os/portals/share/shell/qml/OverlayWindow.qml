/*
    Portals shell: the popup layer. One transparent layer surface over the
    work area (everything but the taskbar), shown only while a popup is
    open: Start, Quick Settings, the clock flyout (notification centre +
    calendar), a task's menu or a task group's window list. A click outside
    the popup closes it (Windows behaviour); so does Escape.

    Context: shell, tasksModel, quickSettings, clockBackend, startRoot,
    startRunner, startRecent, startSession, userName, avatarSource.
*/
import QtQuick
import QtQuick.Window
import "compat/kirigami" as Kirigami

Window {
    id: win
    objectName: "overlayWindow"
    visible: false
    flags: Qt.FramelessWindowHint
    color: "transparent"
    title: "Portals popups"

    property alias content: overlay

    OverlayContent {
        id: overlay
        anchors.fill: parent
    }
}
