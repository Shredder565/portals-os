// MOCK of Kirigami.Theme (read-only values; the real one is an attached type).
// Portals "pumpkin" palette used by the test harness.
pragma Singleton
import QtQuick

QtObject {
    property color highlightColor: "#E8731A"
    property color highlightedTextColor: "#FFFFFF"
    property color backgroundColor: "#2B1D14"
    property color alternateBackgroundColor: "#33231A"
    property color textColor: "#F3E6D6"
    property color disabledTextColor: "#9C8B7C"
    property color hoverColor: "#F8A662"
    property color focusColor: "#E8731A"
    property color linkColor: "#F59B50"
    property color negativeTextColor: "#E85C52"
    property color neutralTextColor: "#F2B33D"
    property color positiveTextColor: "#96BE5A"
    property font defaultFont: Qt.font({ family: "Inter", pointSize: 10 })
    property font smallFont: Qt.font({ family: "Inter", pointSize: 9 })
}
