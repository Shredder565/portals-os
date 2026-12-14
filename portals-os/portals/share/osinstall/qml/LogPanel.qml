import QtQuick

// The install log (what each step runs and prints).
Overlay {
    id: p
    title: "Install details"
    cardWidth: 960
    cardHeight: 640
    firstFocus: view

    Text {
        id: path
        width: parent.width
        text: "Also saved in " + installer.logPath
        color: Theme.muted
        font.family: Theme.font
        font.pixelSize: Theme.px(13)
        y: -Theme.px(22)
    }
    Rectangle {
        anchors.fill: parent
        radius: Theme.px(14)
        color: Qt.rgba(0, 0, 0, 0.25)
        border.width: Math.max(1, Theme.px(1))
        border.color: Theme.line
        ListView {
            id: view
            objectName: "logView"
            anchors.fill: parent
            anchors.margins: Theme.px(14)
            clip: true
            model: installer.logModel
            boundsBehavior: Flickable.StopAtBounds
            activeFocusOnTab: true
            property bool follow: true
            onMovementEnded: follow = atYEnd
            onCountChanged: if (follow) positionViewAtEnd()
            Keys.onUpPressed: { follow = false; contentY = Math.max(0, contentY - Theme.px(40)) }
            Keys.onDownPressed: { contentY = Math.min(Math.max(0, contentHeight - height), contentY + Theme.px(40)); follow = atYEnd }
            delegate: Text {
                width: view.width
                text: model.display
                wrapMode: Text.WrapAnywhere
                color: text.indexOf("!!!") === 0 ? Theme.error
                     : (text.indexOf("===") === 0 ? Theme.accentSoft : Theme.text2)
                font.family: "monospace"
                font.pixelSize: Theme.px(13)
            }
            Rectangle {
                visible: view.contentHeight > view.height
                anchors.right: parent.right
                width: Math.max(2, Theme.px(4)); radius: width / 2
                y: view.visibleArea.yPosition * view.height
                height: Math.max(Theme.px(24), view.visibleArea.heightRatio * view.height)
                color: Qt.rgba(1, 0.925, 0.863, 0.18)
            }
        }
        Text {
            anchors.centerIn: parent
            visible: view.count === 0
            text: "Nothing logged yet."
            color: Theme.muted
            font.family: Theme.font
            font.pixelSize: Theme.px(15)
        }
    }
    onShownChanged: if (shown) { view.follow = true; view.positionViewAtEnd() }
}
