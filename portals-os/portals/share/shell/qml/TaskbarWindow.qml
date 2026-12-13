/*
    Portals shell: the taskbar surface (wlr-layer-shell, bottom edge,
    exclusive zone = its height; set up by portals/shell/app.py).

    Start button and the task buttons in the middle (Windows 11), the
    Quick Settings button (network / volume / battery) and the clock on the
    right. The Start button and the tasks come from the org.portals.start
    and org.portals.taskbar widgets, the tray buttons from
    org.portals.quicksettings (PanelButton.qml) and org.portals.clock
    (ClockButton.qml).

    Context: shell, tasksModel, quickSettings, clockBackend (ClockBackend.qml
    is created here), startIcon.
*/
import QtQuick
import QtQuick.Window
import "compat/kirigami" as Kirigami
import "compat/core" as PlasmaCore

Window {
    id: win
    objectName: "taskbarWindow"
    visible: false
    flags: Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus
    color: "transparent"
    title: "Portals taskbar"
    height: shell ? shell.barHeight : 48
    width: Screen.width > 0 ? Screen.width : 1280

    property alias content: bar

    TaskbarContent {
        id: bar
        anchors.fill: parent
    }
}
