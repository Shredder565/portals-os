import QtQuick

// Press and hold to confirm (erasing a disk). Fills over `holdMs`; letting go
// early resets it. Holding Space or Enter works the same as the mouse.
FocusScope {
    id: hold
    property string text: "Hold to erase and continue"
    property string holdingText: "Keep holding…"
    property int holdMs: 1000
    property real progress: 0          // 0..1
    property bool holding: false
    property double startedAt: 0
    property bool done: false
    signal completed()

    width: Theme.px(300)
    height: Theme.px(52)
    activeFocusOnTab: true
    opacity: enabled ? 1 : 0.45

    Accessible.role: Accessible.Button
    Accessible.name: "Press and hold to erase the drive and continue"
    Accessible.description: "Hold the mouse button, Space or Enter for one second"

    function begin() {
        if (!enabled || holding || done) return
        holding = true
        startedAt = Date.now()
        progress = 0
        ticker.start()
    }
    function stop() {
        if (!holding) return
        holding = false
        ticker.stop()
        if (progress < 1) progress = 0
    }
    function reset() { ticker.stop(); holding = false; done = false; progress = 0 }
    onEnabledChanged: if (!enabled) reset()

    Timer {
        id: ticker
        interval: 16
        repeat: true
        onTriggered: {
            hold.progress = Math.min(1, (Date.now() - hold.startedAt) / hold.holdMs)
            if (hold.progress >= 1) {
                stop()
                hold.holding = false
                hold.done = true
                hold.completed()
            }
        }
    }

    Rectangle {
        id: frame
        anchors.fill: parent
        radius: Theme.px(14)
        color: Qt.rgba(232/255, 121/255, 43/255, area.containsMouse && !hold.holding ? 0.28 : 0.22)
        clip: true
        Rectangle {
            id: fillBar
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            width: parent.width * hold.progress
            radius: Theme.px(14)
            color: Theme.accent
            Rectangle {   // square right edge while filling (the left keeps the round corners)
                visible: hold.progress < 0.97
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                width: Math.min(parent.width / 2, Theme.px(14))
                color: Theme.accent
            }
            Behavior on width {
                enabled: !hold.holding && Theme.motion
                NumberAnimation { duration: 180; easing.type: Easing.OutCubic }
            }
        }
        Text {
            anchors.centerIn: parent
            text: hold.holding || hold.done ? hold.holdingText : hold.text
            color: hold.progress > 0.55 ? Theme.accentInk : "#FFF3E8"
            font.family: Theme.font
            font.pixelSize: Theme.px(16)
            font.weight: Font.DemiBold
        }
    }
    Rectangle {
        anchors.fill: parent
        anchors.margins: -Theme.px(4)
        radius: Theme.px(17)
        color: "transparent"
        border.width: Math.max(2, Theme.px(2))
        border.color: Theme.accentSoft
        visible: hold.activeFocus && Theme.focusVisible
    }
    MouseArea {
        id: area
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onPressed: { hold.forceActiveFocus(); hold.begin() }
        onReleased: hold.stop()
        onCanceled: hold.stop()
        onExited: if (pressed) hold.stop()
    }
    Keys.onPressed: (e) => {
        if (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter) {
            e.accepted = true
            if (!e.isAutoRepeat) hold.begin()
        }
    }
    Keys.onReleased: (e) => {
        if (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter) {
            e.accepted = true
            if (!e.isAutoRepeat) hold.stop()
        }
    }
}
