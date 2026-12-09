// Test host: a wallpaper-ish window with a bottom "panel"; the applet's real
// main.qml is loaded at the right end of the panel (the PlasmoidItem mock
// shows the clock there and opens the flyout above it). Loaded by render.py.
import QtQuick
import org.kde.kirigami as Kirigami

Rectangle {
    id: host
    width: 900
    height: 940
    gradient: Gradient {
        GradientStop { position: 0; color: "#6B3A1C" }
        GradientStop { position: 1; color: "#1E130C" }
    }

    property int panelThickness: 48
    property QtObject applet: loader.item
    // QtObject-typed handle for render.py (PySide cannot convert QML types)
    property QtObject backend: loader.item ? loader.item.backend : null

    Rectangle {
        id: panel
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: host.panelThickness
        color: Qt.rgba(0.17, 0.11, 0.08, 0.92)
        Rectangle {
            anchors.top: parent.top
            width: parent.width
            height: 1
            color: Qt.rgba(1, 1, 1, 0.08)
        }

        Loader {
            id: loader
            anchors.right: parent.right
            anchors.rightMargin: 8
            anchors.verticalCenter: parent.verticalCenter
            height: parent.height
            width: item ? item.implicitWidth : 0
            source: "../../share/plasma/plasmoids/org.portals.clock/contents/ui/main.qml"
        }
    }
}
