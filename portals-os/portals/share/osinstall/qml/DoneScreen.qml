import QtQuick

Page {
    id: s
    objectName: "doneScreen"
    firstFocus: restartBtn

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: -Theme.px(36)
        width: Theme.px(900)

        Item {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(96); height: width
            Image {   // box-shadow: 0 0 60px rgba(232,121,43,0.5)
                anchors.centerIn: parent
                width: Theme.px(96 + 120); height: width
                source: "image://fx/shadow/e8792b80/" + Theme.px(48) + "/" + Theme.px(60) + "/0/cut"
                sourceSize: Qt.size(width, height)
            }
            Rectangle {
                anchors.fill: parent
                radius: width / 2
                color: Theme.accent
                Image {
                    anchors.centerIn: parent
                    width: Theme.px(44); height: width
                    source: "icons/check.svg"
                    sourceSize: Qt.size(width, height)
                }
            }
        }
        Item { width: 1; height: Theme.px(32) }
        Text {
            objectName: "doneTitle"
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            text: "You're all set, " + installer.firstName
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(52)
            font.weight: Font.Bold
            font.letterSpacing: -0.035 * Theme.px(52)
            lineHeightMode: Text.FixedHeight
            lineHeight: Theme.px(52 * 1.05)
            Accessible.role: Accessible.Heading
        }
        Item { width: 1; height: Theme.px(16) }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(480)
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            lineHeightMode: Text.FixedHeight
            lineHeight: Theme.px(18 * 1.5)
            text: "Remove the USB stick, then restart to start using Portals."
            color: Theme.text2
            font.family: Theme.font
            font.pixelSize: Theme.px(18)
        }
        Item { width: 1; height: Theme.px(36) }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: Theme.px(12)
            Btn {
                id: restartBtn
                objectName: "restartButton"
                text: "Restart now"
                h: 52; padX: 32
                onClicked: installer.restart()
            }
            Btn {
                objectName: "keepTrying"
                text: "Keep trying Portals"
                kind: "outline"; fill: "transparent"
                h: 52; padX: 22; fontSize: 15; weight: Font.Normal
                onClicked: installer.quit()
            }
        }
    }
}
