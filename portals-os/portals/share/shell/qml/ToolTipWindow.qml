/*
    Portals shell: the tooltip of a taskbar button (window titles / app
    name, Windows 11 style) or tray icon. A small layer surface on the
    overlay layer, bottom edge, moved under the button by the shell
    (app.py _show_tooltip); no keyboard, never focused.
*/
import QtQuick
import QtQuick.Window
import "compat/kirigami" as Kirigami

Window {
    id: win
    objectName: "toolTipWindow"
    visible: false
    flags: Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus | Qt.ToolTip
    color: "transparent"
    title: "Portals tooltip"
    property string text: ""
    width: content.implicitWidth
    height: content.implicitHeight

    ToolTipContent {
        id: content
        anchors.fill: parent
        text: win.text
    }
}
