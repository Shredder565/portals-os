/*
    Portals shell: the volume / brightness display (Windows 11: a pill above
    the taskbar, bottom centre). Overlay layer, bottom edge, no keyboard;
    shown by `portals shell --osd ...` (portals/shell/osd.py) for ~2 s.
*/
import QtQuick
import QtQuick.Window

Window {
    id: win
    objectName: "osdWindow"
    visible: false
    flags: Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus
    color: "transparent"
    title: "Portals volume"
    width: content.implicitWidth
    height: content.implicitHeight

    OsdContent {
        id: content
        anchors.fill: parent
    }
}
