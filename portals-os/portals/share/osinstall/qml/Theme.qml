pragma Singleton
import QtQuick

// Colours, type and scale of the installer (the approved "Install Portals"
// design, drawn at 1280x800 and scaled with the window).
QtObject {
    // design pixels -> real pixels
    property real s: 1.0
    function px(n) { return Math.round(n * s) }

    property string font: "sans-serif"
    property bool motion: true
    property bool focusVisible: false   // show focus rings (keyboard in use)
    readonly property int dur: motion ? 250 : 0

    readonly property color bg: "#17100B"
    readonly property color accent: "#E8792B"
    readonly property color accentInk: "#1A0F08"
    readonly property color accentSoft: "#F2A766"
    readonly property color text: "#F6EDE4"
    readonly property color text2: "#CDBDAF"
    readonly property color muted: "#A89585"
    readonly property color chip: "#B8A797"
    readonly property color placeholder: "#8E7E70"
    readonly property color error: "#FF9C85"
    readonly property color card: Qt.rgba(255/255, 236/255, 220/255, 0.05)
    readonly property color cardHover: Qt.rgba(255/255, 236/255, 220/255, 0.075)
    readonly property color line: Qt.rgba(255/255, 230/255, 210/255, 0.10)
    readonly property color line2: Qt.rgba(255/255, 230/255, 210/255, 0.16)
    readonly property color line3: Qt.rgba(255/255, 230/255, 210/255, 0.18)
    readonly property color panel: "#211710"
}
