// Portals shell: what a tooltip shows (ToolTipWindow.qml; render tests).
import QtQuick
import "compat/kirigami" as Kirigami

Item {
    id: tip
    property string text: ""
    readonly property int maxWidth: Kirigami.Units.gridUnit * 22
    implicitWidth: Math.min(maxWidth, label.implicitWidth) + Kirigami.Units.smallSpacing * 5
    implicitHeight: label.implicitHeight + Kirigami.Units.smallSpacing * 3

    Rectangle {
        anchors.fill: parent
        radius: Kirigami.Units.cornerRadius + 1
        color: Kirigami.Theme.backgroundColor
        border.width: 1
        border.color: Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b, 0.16)
    }
    Text {
        id: label
        x: Kirigami.Units.smallSpacing * 2.5
        y: Kirigami.Units.smallSpacing * 1.5
        width: Math.min(tip.maxWidth, implicitWidth)
        text: tip.text
        textFormat: Text.PlainText
        color: Kirigami.Theme.textColor
        font: Kirigami.Theme.smallFont
        wrapMode: Text.Wrap
        maximumLineCount: 8
        elide: Text.ElideRight
    }
}
