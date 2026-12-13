// Portals shell stand-in: PlasmaComponents3.Menu -> QtQuick.Controls.Basic.Menu with theme colors
import QtQuick
import QtQuick.Controls.Basic as C
import "../kirigami" as Kirigami

C.Menu {
    palette.windowText: Kirigami.Theme.textColor
    palette.text: Kirigami.Theme.textColor
    palette.buttonText: Kirigami.Theme.textColor
    palette.base: "#3A2A1F"
    palette.window: "#3A2A1F"
    palette.highlight: Kirigami.Theme.highlightColor
    palette.highlightedText: Kirigami.Theme.highlightedTextColor
    palette.light: "#3A2A1F"
    palette.mid: "#5A4535"
    palette.dark: "#5A4535"
}
