import QtQuick

Page {
    id: s
    objectName: "reviewScreen"
    firstFocus: installBtn

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        y: Theme.px(64)
        width: Theme.px(600)

        Title {
            text: "Ready when you are"
            sub: "Here's what will happen. Nothing changes until you press Install."
        }
        Rectangle {
            width: parent.width
            height: rows.height
            radius: Theme.px(20)
            color: Theme.card
            border.width: Math.max(1, Theme.px(1))
            border.color: Theme.line
            Column {
                id: rows
                width: parent.width
                Repeater {
                    model: installer.reviewRows
                    Item {
                        width: rows.width
                        height: Math.max(k.implicitHeight, v.implicitHeight) + Theme.px(36)
                        Text {
                            id: k
                            x: Theme.px(22)
                            anchors.verticalCenter: parent.verticalCenter
                            text: modelData.k
                            color: Theme.muted
                            font.family: Theme.font
                            font.pixelSize: Theme.px(16)
                        }
                        Text {
                            id: v
                            anchors.right: parent.right
                            anchors.rightMargin: Theme.px(22)
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(implicitWidth, parent.width - k.implicitWidth - Theme.px(64))
                            horizontalAlignment: Text.AlignRight
                            elide: Text.ElideMiddle
                            text: modelData.v
                            color: Theme.text
                            font.family: Theme.font
                            font.pixelSize: Theme.px(16)
                            font.weight: Font.Medium
                        }
                        Rectangle {
                            visible: index < installer.reviewRows.length - 1
                            anchors.bottom: parent.bottom
                            width: parent.width
                            height: Math.max(1, Theme.px(1))
                            color: Qt.rgba(1, 0.902, 0.824, 0.08)
                        }
                    }
                }
            }
        }
        Item { width: 1; height: Theme.px(34) }
        Item {
            width: parent.width
            height: installBtn.height
            Btn {
                anchors.verticalCenter: parent.verticalCenter
                text: "Back"; kind: "text"; padX: 22; fontSize: 15
                onClicked: installer.goBack()
            }
            Btn {
                id: installBtn
                objectName: "startInstall"
                anchors.right: parent.right
                text: "Install"
                h: 52; padX: 32; shadow: true
                onClicked: installer.goNext()
            }
        }
    }
}
