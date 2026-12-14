import QtQuick

// One drive: icon, name, kind and size, how full it is now.
FocusScope {
    id: c
    property var disk: ({})
    readonly property bool selected: !!disk.selected
    readonly property bool usable: !!disk.usable
    signal picked()

    height: Theme.px(196)
    activeFocusOnTab: usable
    Accessible.role: Accessible.RadioButton
    Accessible.name: disk.name + ", " + disk.kind + ", " + disk.size + (usable ? "" : ", " + disk.note)
    Accessible.checked: selected
    Accessible.onPressAction: if (usable) c.picked()

    Rectangle {   // outer glow ring of the chosen drive (0 0 0 6px)
        anchors.fill: parent
        anchors.margins: -Theme.px(6)
        radius: Theme.px(26)
        color: "transparent"
        border.width: Theme.px(6)
        border.color: Qt.rgba(232/255, 121/255, 43/255, 0.12)
        visible: c.selected
    }
    Image {       // its shadow: 0 18px 40px rgba(0,0,0,0.35)
        visible: c.selected
        x: -Theme.px(40); y: Theme.px(18) - Theme.px(40)
        width: parent.width + Theme.px(80); height: parent.height + Theme.px(80)
        z: -1
        source: visible ? "image://fx/shadow/00000059/" + Theme.px(26) + "/" + Theme.px(40) + "/" + Theme.px(18) + "/cut" : ""
        sourceSize: Qt.size(width, height)
    }
    Rectangle {
        anchors.fill: parent
        radius: Theme.px(20)
        opacity: c.usable ? 1 : 0.45
        color: c.selected ? Qt.rgba(232/255, 121/255, 43/255, 0.12)
             : (mouse.containsMouse && c.usable ? Theme.cardHover : Theme.card)
        border.width: Math.max(2, Theme.px(2))
        border.color: c.selected ? Theme.accent : Theme.line

        Image {
            x: Theme.px(22); y: Theme.px(22)
            width: Theme.px(34); height: width
            source: "icons/" + (c.disk.icon || "ssd") + ".svg"
            sourceSize: Qt.size(width, height)
        }
        Column {
            x: Theme.px(22); y: Theme.px(22 + 34 + 14)
            width: parent.width - Theme.px(44)
            spacing: Theme.px(4)
            Text {
                width: parent.width
                text: c.disk.name || ""
                elide: Text.ElideRight
                color: Theme.text
                font.family: Theme.font
                font.pixelSize: Theme.px(17)
                font.weight: Font.DemiBold
            }
            Text {
                width: parent.width
                text: (c.disk.kind || "") + " · " + (c.disk.size || "")
                elide: Text.ElideRight
                color: Theme.muted
                font.family: Theme.font
                font.pixelSize: Theme.px(14)
            }
        }
        Column {
            x: Theme.px(22)
            anchors.bottom: parent.bottom
            anchors.bottomMargin: Theme.px(22)
            width: parent.width - Theme.px(44)
            spacing: Theme.px(8)
            Rectangle {
                width: parent.width
                height: Math.max(3, Theme.px(6))
                radius: height / 2
                color: Qt.rgba(1, 0.925, 0.863, 0.10)
                Rectangle {
                    height: parent.height
                    radius: height / 2
                    width: Math.max(c.disk.used > 0 ? height : 0, parent.width * (c.disk.used || 0))
                    color: "#C9B4A2"
                }
            }
            Text {
                width: parent.width
                text: c.disk.note || ""
                elide: Text.ElideRight
                color: Theme.muted
                font.family: Theme.font
                font.pixelSize: Theme.px(13)
            }
        }
    }
    Rectangle {
        anchors.fill: parent
        anchors.margins: -Theme.px(10)
        radius: Theme.px(28)
        color: "transparent"
        border.width: Math.max(2, Theme.px(2))
        border.color: Theme.accentSoft
        visible: c.activeFocus && Theme.focusVisible
    }
    MouseArea {
        id: mouse
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: c.usable ? Qt.PointingHandCursor : Qt.ForbiddenCursor
        onClicked: if (c.usable) { c.forceActiveFocus(); c.picked() }
    }
    Keys.onPressed: (e) => {
        if (!e.isAutoRepeat && (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter)) {
            e.accepted = true
            if (c.usable) c.picked()
        }
    }
}
