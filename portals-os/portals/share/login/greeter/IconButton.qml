import QtQuick
import QtQuick.Controls.Basic

// Small flat button with an SVG icon (or a text label), hover/press feedback
// and a tooltip. Used for the bottom-right power and keyboard controls.
AbstractButton {
    id: control
    property url iconSource: ""
    property string label: ""
    property string tip: ""
    property string fontFamily: ""
    property real size: 40
    property color accent: "#E8731A"

    implicitWidth: label !== "" ? Math.max(size, labelText.implicitWidth + size * 0.5) : size
    implicitHeight: size
    hoverEnabled: true
    focusPolicy: Qt.TabFocus

    Accessible.name: tip !== "" ? tip : label

    ToolTip.visible: tip !== "" && hovered
    ToolTip.delay: 500
    ToolTip.text: tip

    background: Rectangle {
        radius: 6
        color: control.down ? Qt.rgba(0.95, 0.9, 0.84, 0.10)
             : control.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.16) : "transparent"
        border.width: control.visualFocus ? 2 : 0
        border.color: control.accent
        Behavior on color { ColorAnimation { duration: 120 } }
    }

    contentItem: Item {
        Image {
            anchors.centerIn: parent
            visible: control.label === ""
            source: control.iconSource
            width: Math.round(control.size * 0.5)
            height: width
            sourceSize.width: width * 2
            sourceSize.height: height * 2
            opacity: control.enabled ? 1 : 0.4
        }
        Text {
            id: labelText
            anchors.centerIn: parent
            visible: control.label !== ""
            text: control.label
            color: "#F3E6D6"
            font.family: control.fontFamily
            font.pixelSize: Math.round(control.size * 0.34)
            font.weight: Font.DemiBold
        }
    }
}
