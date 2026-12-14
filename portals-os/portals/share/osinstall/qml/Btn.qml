import QtQuick

// A button in the installer's style.
//   kind: "primary" (pumpkin), "outline" (bordered), "text" (no frame, e.g. Back)
FocusScope {
    id: b
    property string text: ""
    property string kind: "primary"
    property real h: 50          // design pixels
    property real padX: 28
    property real fontSize: 16
    property int weight: kind === "primary" ? Font.DemiBold : (kind === "text" ? Font.Normal : Font.Medium)
    property bool shadow: false
    property color fill: kind === "outline" ? Qt.rgba(1, 0.925, 0.863, 0.04) : "transparent"
    property color border: Theme.line3
    property color textColor: kind === "primary" ? Theme.accentInk : (kind === "text" ? Theme.text2 : Theme.text)
    signal clicked()

    implicitWidth: label.implicitWidth + 2 * Theme.px(padX)
    implicitHeight: Theme.px(h)
    width: implicitWidth
    height: implicitHeight
    activeFocusOnTab: true
    opacity: enabled ? 1 : 0.45

    Accessible.role: Accessible.Button
    Accessible.name: text
    Accessible.onPressAction: if (b.enabled) b.clicked()

    Image {
        visible: b.shadow
        // box-shadow: 0 10px 30px rgba(232,121,43,0.35)
        x: -Theme.px(30); y: Theme.px(10) - Theme.px(30)
        width: parent.width + Theme.px(60); height: parent.height + Theme.px(60)
        source: b.shadow ? "image://fx/shadow/e8792b59/" + Theme.px(14) + "/" + Theme.px(30) + "/" + Theme.px(10) : ""
        sourceSize: Qt.size(width, height)
        cache: true
    }

    Rectangle {
        id: bg
        anchors.fill: parent
        radius: Theme.px(14)
        color: b.kind === "primary" ? (mouse.containsMouse ? Qt.lighter(Theme.accent, 1.07) : Theme.accent)
             : (mouse.containsMouse ? Qt.rgba(1, 0.925, 0.863, 0.08) : b.fill)
        border.width: b.kind === "outline" ? Math.max(1, Theme.px(1)) : 0
        border.color: b.border
        Behavior on color { ColorAnimation { duration: Theme.motion ? 120 : 0 } }
    }
    Text {
        id: label
        anchors.centerIn: parent
        text: b.text
        color: b.textColor
        font.family: Theme.font
        font.pixelSize: Theme.px(b.fontSize)
        font.weight: b.weight
    }
    Rectangle {   // keyboard focus ring
        anchors.fill: parent
        anchors.margins: -Theme.px(4)
        radius: Theme.px(17)
        color: "transparent"
        border.width: Math.max(2, Theme.px(2))
        border.color: Theme.accentSoft
        visible: b.activeFocus && Theme.focusVisible
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        enabled: b.enabled
        cursorShape: Qt.PointingHandCursor
        onClicked: { b.forceActiveFocus(); b.clicked() }
    }
    Keys.onPressed: (e) => {
        if (!e.isAutoRepeat && (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter)) {
            e.accepted = true
            b.clicked()
        }
    }
}
