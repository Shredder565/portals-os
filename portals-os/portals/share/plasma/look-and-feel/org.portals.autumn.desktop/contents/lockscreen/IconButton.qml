import QtQuick
import QtQuick.Controls.Basic

// Small flat button with an SVG icon and/or a text label, hover/press feedback
// and a tooltip. Adapted from the Portals SDDM theme (IconButton.qml); here it
// can show icon + label together (used for "Switch user", "Sleep", ...).
AbstractButton {
    id: control
    property url iconSource: ""
    property string label: ""
    property string tip: ""
    property string fontFamily: ""
    property real size: 40
    property color accent: "#E8731A"

    readonly property bool hasIcon: String(iconSource) !== ""
    readonly property bool hasLabel: label !== ""

    implicitWidth: hasLabel ? contentRow.implicitWidth + size * 0.5 : size
    implicitHeight: size
    hoverEnabled: true
    focusPolicy: Qt.TabFocus

    Accessible.name: hasLabel ? label : tip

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
        Row {
            id: contentRow
            anchors.centerIn: parent
            spacing: Math.round(control.size * 0.2)
            Image {
                anchors.verticalCenter: parent.verticalCenter
                visible: control.hasIcon
                source: control.iconSource
                width: Math.round(control.size * 0.5)
                height: width
                sourceSize.width: width * 2
                sourceSize.height: height * 2
                opacity: control.enabled ? 1 : 0.4
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                visible: control.hasLabel
                text: control.label
                color: "#F3E6D6"
                font.family: control.fontFamily
                font.pixelSize: Math.round(control.size * 0.34)
                font.weight: Font.DemiBold
            }
        }
    }
}
