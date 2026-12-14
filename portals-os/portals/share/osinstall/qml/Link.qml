import QtQuick

// Text that acts as a link (keyboard focusable).
Text {
    id: l
    signal clicked()
    color: area.containsMouse ? "#FFC48F" : Theme.accentSoft
    font.family: Theme.font
    font.underline: activeFocus && Theme.focusVisible
    activeFocusOnTab: true
    Accessible.role: Accessible.Link
    Accessible.name: text
    Accessible.onPressAction: l.clicked()
    MouseArea {
        id: area
        anchors.fill: parent
        anchors.margins: -Theme.px(4)
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: l.clicked()
    }
    Keys.onPressed: (e) => {
        if (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter) {
            e.accepted = true
            l.clicked()
        }
    }
}
