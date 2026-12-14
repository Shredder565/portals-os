import QtQuick

// Choose a language, keyboard layout or time zone (searchable list).
Overlay {
    id: p
    property string kind: "language"
    property var rows: []
    firstFocus: search
    cardWidth: 560
    cardHeight: 620
    title: kind === "language" ? "Choose a language"
         : kind === "keyboard" ? "Choose a keyboard layout" : "Choose a time zone"

    function open(k) {
        kind = k
        search.text = ""
        refresh()
        shown = true
        previousFocus = Window.activeFocusItem
        search.forceActiveFocus()
        for (var i = 0; i < rows.length; i++) if (rows[i].selected) { list.currentIndex = i; break }
        list.positionViewAtIndex(list.currentIndex, ListView.Center)
    }
    function refresh() {
        rows = installer.choices(kind, search.text)
        list.currentIndex = rows.length ? 0 : -1
    }
    function pick(i) {
        if (i < 0 || i >= rows.length) return
        installer.choose(kind, rows[i].code)
        close()
    }

    Rectangle {
        id: box
        width: parent.width
        height: Theme.px(48)
        radius: Theme.px(14)
        color: Theme.card
        border.width: search.activeFocus ? Math.max(2, Theme.px(2)) : Math.max(1, Theme.px(1))
        border.color: search.activeFocus ? Theme.accent : Theme.line2
        Image {
            id: glass
            x: Theme.px(14)
            anchors.verticalCenter: parent.verticalCenter
            width: Theme.px(18); height: width
            source: "icons/search.svg"
            sourceSize: Qt.size(width, height)
        }
        TextInput {
            id: search
            objectName: "pickerSearch"
            anchors.left: glass.right
            anchors.leftMargin: Theme.px(10)
            anchors.right: parent.right
            anchors.rightMargin: Theme.px(14)
            anchors.verticalCenter: parent.verticalCenter
            color: Theme.text
            selectionColor: Theme.accent
            selectedTextColor: Theme.accentInk
            font.family: Theme.font
            font.pixelSize: Theme.px(16)
            clip: true
            Accessible.role: Accessible.EditableText
            Accessible.name: "Search"
            onTextChanged: p.refresh()
            Keys.onDownPressed: list.incrementCurrentIndex()
            Keys.onUpPressed: list.decrementCurrentIndex()
            Keys.onReturnPressed: p.pick(list.currentIndex)
            Keys.onEnterPressed: p.pick(list.currentIndex)
            Text {
                anchors.fill: parent
                verticalAlignment: Text.AlignVCenter
                text: "Search"
                color: Theme.placeholder
                font: search.font
                visible: search.text === ""
            }
        }
    }
    ListView {
        id: list
        objectName: "pickerList"
        y: box.height + Theme.px(12)
        width: parent.width
        height: parent.height - y
        clip: true
        model: p.rows
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        keyNavigationEnabled: true
        delegate: Rectangle {
            width: list.width
            height: Theme.px(50)
            radius: Theme.px(12)
            color: ListView.isCurrentItem ? Qt.rgba(1, 0.925, 0.863, 0.08)
                 : (rowMouse.containsMouse ? Qt.rgba(1, 0.925, 0.863, 0.05) : "transparent")
            Accessible.role: Accessible.ListItem
            Accessible.name: modelData.title
            Text {
                id: t
                x: Theme.px(14)
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - d.width - Theme.px(64)
                elide: Text.ElideRight
                text: modelData.title
                color: modelData.selected ? Theme.accentSoft : Theme.text
                font.family: Theme.font
                font.pixelSize: Theme.px(16)
                font.weight: modelData.selected ? Font.DemiBold : Font.Normal
            }
            Text {
                id: d
                anchors.right: parent.right
                anchors.rightMargin: Theme.px(14)
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, list.width * 0.45)
                elide: Text.ElideLeft
                horizontalAlignment: Text.AlignRight
                text: modelData.detail
                color: Theme.muted
                font.family: Theme.font
                font.pixelSize: Theme.px(13)
            }
            MouseArea {
                id: rowMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: p.pick(index)
            }
        }
        Text {
            anchors.centerIn: parent
            visible: p.rows.length === 0
            text: "Nothing matches “" + search.text + "”"
            color: Theme.muted
            font.family: Theme.font
            font.pixelSize: Theme.px(15)
        }
        Rectangle {   // scroll position
            visible: list.contentHeight > list.height
            anchors.right: parent.right
            width: Math.max(2, Theme.px(4)); radius: width / 2
            y: list.visibleArea.yPosition * list.height
            height: Math.max(Theme.px(24), list.visibleArea.heightRatio * list.height)
            color: Qt.rgba(1, 0.925, 0.863, 0.18)
        }
    }
}
