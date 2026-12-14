import QtQuick

// A switch with a label (and an optional line under it).
FocusScope {
    id: t
    property bool checked: false
    property string text: ""
    property string note: ""
    signal toggled(bool on)

    width: parent ? parent.width : Theme.px(400)
    height: Math.max(sw.height, texts.height)
    activeFocusOnTab: true
    Accessible.role: Accessible.CheckBox
    Accessible.name: text
    Accessible.checked: checked
    Accessible.onToggleAction: t.toggled(!t.checked)

    Rectangle {
        id: sw
        width: Theme.px(42); height: Theme.px(24)
        radius: height / 2
        color: t.checked ? Theme.accent : Qt.rgba(1, 0.925, 0.863, 0.14)
        border.width: t.activeFocus && Theme.focusVisible ? Math.max(2, Theme.px(2)) : 0
        border.color: Theme.accentSoft
        Rectangle {
            width: Theme.px(18); height: width; radius: width / 2
            y: Theme.px(3)
            x: t.checked ? parent.width - width - Theme.px(3) : Theme.px(3)
            color: t.checked ? Theme.accentInk : Theme.text2
            Behavior on x { NumberAnimation { duration: Theme.motion ? 140 : 0 } }
        }
    }
    Column {
        id: texts
        anchors.left: sw.right
        anchors.leftMargin: Theme.px(14)
        anchors.right: parent.right
        spacing: Theme.px(3)
        Text {
            width: parent.width
            text: t.text
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(15)
            wrapMode: Text.WordWrap
        }
        Text {
            width: parent.width
            text: t.note
            visible: text !== ""
            color: Theme.muted
            font.family: Theme.font
            font.pixelSize: Theme.px(13)
            wrapMode: Text.WordWrap
        }
    }
    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: { t.forceActiveFocus(); t.toggled(!t.checked) }
    }
    Keys.onPressed: (e) => {
        if (!e.isAutoRepeat && (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter)) {
            e.accepted = true
            t.toggled(!t.checked)
        }
    }
}
