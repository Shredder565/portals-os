// Portals shell stand-in: PlasmaComponents3.ToolButton -> QtQuick.Controls.Basic.ToolButton,
// drawn flat like Plasma's (plate only on hover / press / checked) and with
// the icon resolved through Kirigami.Icon (icon.name).
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import "../kirigami" as Kirigami

C.ToolButton {
    id: control
    padding: 6
    icon.width: Kirigami.Units.iconSizes.small
    icon.height: Kirigami.Units.iconSizes.small
    palette.buttonText: Kirigami.Theme.textColor
    palette.windowText: Kirigami.Theme.textColor

    contentItem: RowLayout {
        spacing: 6
        Kirigami.Icon {
            Layout.alignment: Qt.AlignCenter
            Layout.preferredWidth: control.icon.width
            Layout.preferredHeight: control.icon.height
            visible: control.icon.name !== "" && control.display !== C.AbstractButton.TextOnly
            source: control.icon.name
        }
        Text {
            Layout.fillWidth: true
            visible: control.text !== "" && control.display !== C.AbstractButton.IconOnly
            text: control.text
            color: Kirigami.Theme.textColor
            font: control.font
            elide: Text.ElideRight
            verticalAlignment: Text.AlignVCenter
        }
    }
    background: Rectangle {
        implicitWidth: 28
        implicitHeight: 28
        radius: 5
        color: Kirigami.Theme.textColor
        opacity: control.down ? 0.18 : (control.checked ? 0.14 : (control.hovered ? 0.09 : 0))
    }
    opacity: enabled ? 1 : 0.5
}
