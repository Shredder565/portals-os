// Portals shell stand-in: PlasmaComponents3.Button -> QtQuick.Controls.Basic.Button with a
// rounded plate; `highlighted` uses the accent colour like Breeze.
import QtQuick
import QtQuick.Controls.Basic as C
import "../kirigami" as Kirigami

C.Button {
    id: control
    padding: 8
    leftPadding: 14
    rightPadding: 14
    contentItem: Text {
        text: control.text
        font: control.font
        color: control.highlighted ? Kirigami.Theme.highlightedTextColor : Kirigami.Theme.textColor
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }
    background: Rectangle {
        implicitWidth: 72
        implicitHeight: 30
        radius: 5
        color: control.highlighted ? Kirigami.Theme.highlightColor : Qt.rgba(1, 1, 1, control.hovered ? 0.14 : 0.09)
        border.width: 1
        border.color: Qt.rgba(1, 1, 1, 0.10)
    }
    opacity: enabled ? 1 : 0.5
}
