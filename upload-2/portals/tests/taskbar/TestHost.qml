// Test host: a strip of "panel" at the bottom of a wallpaper-ish window with
// TaskBar (the applet's visible content) fed by the Python MockTasksModel
// (context property `mockTasksModel`). The launcherList -> config write-back
// is wired exactly like main.qml does it. Loaded by render.py.
import QtQuick
import org.kde.kirigami as Kirigami
import org.kde.plasma.core as PlasmaCore
import "../../share/plasma/plasmoids/org.portals.taskbar/contents/ui"

Rectangle {
    id: host
    width: 900
    height: 56
    gradient: Gradient {
        GradientStop { position: 0; color: "#6B3A1C" }
        GradientStop { position: 1; color: "#1E130C" }
    }

    property int panelThickness: 56
    // stands in for Plasmoid.configuration.launchers
    property var configLaunchers: []
    property QtObject bar: taskBar

    Connections {
        target: mockTasksModel
        function onLauncherListChanged() {
            host.configLaunchers = mockTasksModel.launcherList;
        }
    }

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

        TaskBar {
            id: taskBar
            anchors.centerIn: parent
            width: implicitWidth
            height: parent.height
            location: PlasmaCore.Types.BottomEdge
            Component.onCompleted: {
                host.configLaunchers = mockTasksModel.launcherList;
                tasksModel = mockTasksModel;
            }
        }
    }
}
