// MOCK: PlasmaComponents3.MenuItem
import QtQuick
import QtQuick.Controls.Basic as C
import org.kde.kirigami as Kirigami

C.MenuItem {
    icon.color: "transparent" // keep full-colour theme icons in the mock
    palette.windowText: Kirigami.Theme.textColor
    palette.text: Kirigami.Theme.textColor
    palette.buttonText: Kirigami.Theme.textColor
    palette.highlight: Kirigami.Theme.highlightColor
    palette.highlightedText: Kirigami.Theme.highlightedTextColor
    palette.light: "#3A2A1F"
    palette.mid: "#5A4535"
}
