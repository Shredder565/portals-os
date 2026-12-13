// Portals shell stand-in: PlasmaComponents3.AbstractButton -> QtQuick.Controls.Basic.AbstractButton
import QtQuick
import QtQuick.Controls.Basic as C
import "../kirigami" as Kirigami

C.AbstractButton {
    palette.windowText: Kirigami.Theme.textColor
    palette.buttonText: Kirigami.Theme.textColor
    palette.text: Kirigami.Theme.textColor
    palette.button: Qt.rgba(1, 1, 1, 0.08)
    palette.base: Kirigami.Theme.backgroundColor
    palette.window: Kirigami.Theme.backgroundColor
    palette.highlight: Kirigami.Theme.highlightColor
    palette.highlightedText: Kirigami.Theme.highlightedTextColor
    palette.mid: Qt.rgba(1, 1, 1, 0.25)
    palette.dark: Qt.rgba(1, 1, 1, 0.45)
    palette.light: Qt.rgba(1, 1, 1, 0.15)
    palette.toolTipBase: Kirigami.Theme.backgroundColor
    palette.toolTipText: Kirigami.Theme.textColor
}
