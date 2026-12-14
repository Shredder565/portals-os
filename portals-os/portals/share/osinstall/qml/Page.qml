import QtQuick

// One screen of the installer. Slides and fades in when it becomes current
// (~250 ms; no animation with reduced motion).
FocusScope {
    id: screen
    property int index: 0
    property int current: 0
    property int direction: 1
    readonly property bool active: index === current
    property Item firstFocus: null

    anchors.fill: parent
    opacity: active ? 1 : 0
    visible: opacity > 0.001
    enabled: active
    focus: active

    transform: Translate {
        x: screen.active ? 0 : (screen.index > screen.current ? 1 : -1) * Theme.px(48)
        y: screen.active ? 0 : Theme.px(10)
        Behavior on x { NumberAnimation { duration: Theme.dur; easing.type: Easing.OutCubic } }
        Behavior on y { NumberAnimation { duration: Theme.dur; easing.type: Easing.OutCubic } }
    }
    Behavior on opacity { NumberAnimation { duration: Theme.dur; easing.type: Easing.OutCubic } }

    onActiveChanged: if (active && firstFocus) firstFocus.forceActiveFocus()
}
