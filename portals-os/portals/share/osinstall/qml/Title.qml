import QtQuick

// Screen heading and the line under it.
Column {
    property alias text: h.text
    property alias sub: p.text
    property real size: 44
    property real subSize: 17
    property real gapBelow: 28
    width: parent ? parent.width : 600
    spacing: Theme.px(14)
    Text {
        id: h
        width: parent.width
        color: Theme.text
        font.family: Theme.font
        font.pixelSize: Theme.px(parent.size)
        font.weight: Font.Bold
        font.letterSpacing: -0.03 * Theme.px(parent.size)
        lineHeightMode: Text.FixedHeight
        lineHeight: Theme.px(parent.size * 1.1)
        wrapMode: Text.WordWrap
        Accessible.role: Accessible.Heading
    }
    Text {
        id: p
        width: parent.width
        color: Theme.text2
        font.family: Theme.font
        font.pixelSize: Theme.px(parent.subSize)
        lineHeightMode: Text.FixedHeight
        lineHeight: Theme.px(parent.subSize * 1.5)
        wrapMode: Text.WordWrap
        visible: text !== ""
    }
    Item { width: 1; height: Math.max(0, Theme.px(parent.gapBelow) - parent.spacing) }
}
