import QtQuick

Page {
    id: s
    objectName: "failedScreen"
    firstFocus: detailsBtn

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: -Theme.px(36)
        width: Theme.px(640)

        Rectangle {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(96); height: width
            radius: width / 2
            color: Qt.rgba(232/255, 121/255, 43/255, 0.16)
            border.width: Math.max(2, Theme.px(2))
            border.color: Qt.rgba(232/255, 121/255, 43/255, 0.55)
            Image {
                anchors.centerIn: parent
                width: Theme.px(44); height: width
                source: "icons/alert.svg"
                sourceSize: Qt.size(width, height)
            }
        }
        Item { width: 1; height: Theme.px(32) }
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: "Portals wasn't installed"
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(44)
            font.weight: Font.Bold
            font.letterSpacing: -0.03 * Theme.px(44)
            Accessible.role: Accessible.Heading
        }
        Item { width: 1; height: Theme.px(14) }
        Text {
            objectName: "failTitle"
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            text: installer.failTitle + "."
            color: Theme.text2
            font.family: Theme.font
            font.pixelSize: Theme.px(17)
        }
        Item { width: 1; height: Theme.px(24) }
        Rectangle {
            width: parent.width
            height: msg.implicitHeight + Theme.px(32)
            radius: Theme.px(16)
            color: Qt.rgba(232/255, 121/255, 43/255, 0.10)
            border.width: Math.max(1, Theme.px(1))
            border.color: Qt.rgba(232/255, 121/255, 43/255, 0.30)
            Text {
                id: msg
                objectName: "failMessage"
                x: Theme.px(20)
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - Theme.px(40)
                wrapMode: Text.Wrap
                maximumLineCount: 6
                elide: Text.ElideRight
                text: installer.failMessage + "\n\nThe disk may be left half-written; nothing else on this PC was changed. The full log is in " + installer.logPath + "."
                color: "#F3D9C4"
                font.family: Theme.font
                font.pixelSize: Theme.px(15)
                lineHeight: 1.2
            }
        }
        Item { width: 1; height: Theme.px(32) }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: Theme.px(12)
            Btn {
                id: detailsBtn
                objectName: "failDetails"
                text: "Show details"
                kind: "outline"; h: 52; padX: 22; fontSize: 15; weight: Font.Medium
                onClicked: { installer.loadFullLog(); win.openLog() }
            }
            Btn {
                objectName: "tryAgain"
                text: "Try again"
                h: 52; padX: 28
                onClicked: installer.goNext()
            }
            Btn {
                objectName: "closeButton"
                text: "Close"
                kind: "text"; h: 52; padX: 22; fontSize: 15
                onClicked: installer.quit()
            }
        }
    }
}
