import QtQuick

// A dialog over the screens: dims the window, shows a card, Esc closes.
FocusScope {
    id: o
    property bool shown: false
    property string title: ""
    property real cardWidth: 560
    property real cardHeight: 600
    property Item firstFocus: null
    property Item previousFocus: null
    default property alias content: body.data
    signal closed()

    anchors.fill: parent
    visible: opacity > 0.001
    opacity: shown ? 1 : 0
    enabled: shown
    z: 10
    Behavior on opacity { NumberAnimation { duration: Theme.motion ? 180 : 0 } }

    function open() {
        previousFocus = Window.activeFocusItem
        shown = true
        forceActiveFocus()
        if (firstFocus) firstFocus.forceActiveFocus()
    }
    function close() {
        if (!shown) return
        shown = false
        closed()
        if (previousFocus) previousFocus.forceActiveFocus()
    }

    Rectangle {
        anchors.fill: parent
        color: Qt.rgba(0.04, 0.025, 0.015, 0.62)
        MouseArea { anchors.fill: parent; onClicked: o.close() }
    }
    Rectangle {
        id: card
        anchors.centerIn: parent
        width: Math.min(Theme.px(o.cardWidth), parent.width - Theme.px(64))
        height: Math.min(Theme.px(o.cardHeight), parent.height - Theme.px(96))
        radius: Theme.px(20)
        color: Theme.panel
        border.width: Math.max(1, Theme.px(1))
        border.color: Theme.line2
        scale: o.shown ? 1 : 0.97
        Behavior on scale { NumberAnimation { duration: Theme.motion ? 180 : 0; easing.type: Easing.OutCubic } }
        MouseArea { anchors.fill: parent }   // clicks inside do not close
        Accessible.role: Accessible.Dialog
        Accessible.name: o.title

        Text {
            id: head
            x: Theme.px(24); y: Theme.px(22)
            width: parent.width - Theme.px(96)
            text: o.title
            elide: Text.ElideRight
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.02 * Theme.px(22)
        }
        Rectangle {
            id: closeBtn
            objectName: "overlayClose"
            anchors.right: parent.right
            anchors.rightMargin: Theme.px(16)
            y: Theme.px(16)
            width: Theme.px(40); height: width; radius: Theme.px(12)
            color: closeMouse.containsMouse ? Qt.rgba(1, 0.925, 0.863, 0.08) : "transparent"
            border.width: activeFocus && Theme.focusVisible ? Math.max(2, Theme.px(2)) : 0
            border.color: Theme.accentSoft
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: "Close"
            Image {
                anchors.centerIn: parent
                width: Theme.px(20); height: width
                source: "icons/close.svg"
                sourceSize: Qt.size(width, height)
            }
            MouseArea { id: closeMouse; anchors.fill: parent; hoverEnabled: true; onClicked: o.close() }
            Keys.onSpacePressed: o.close()
            Keys.onReturnPressed: o.close()
        }
        Item {
            id: body
            x: Theme.px(24)
            y: Theme.px(72)
            width: parent.width - Theme.px(48)
            height: parent.height - y - Theme.px(24)
        }
    }
    Keys.onEscapePressed: o.close()
}
