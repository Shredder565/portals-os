import QtQuick

Page {
    id: s
    objectName: "diskScreen"
    firstFocus: holdBtn.enabled ? holdBtn : backBtn

    readonly property var disks: installer.diskList
    readonly property int cols: 3
    readonly property real gap: Theme.px(14)

    onActiveChanged: if (active) holdBtn.reset()

    Column {
        id: col
        anchors.horizontalCenter: parent.horizontalCenter
        y: Theme.px(56)
        width: Theme.px(760)

        Item {
            width: parent.width
            height: title.height
            Title {
                id: title
                text: "Where should Portals live?"
                sub: "Pick a drive. Portals uses all of it."
            }
            Link {
                objectName: "refreshDisks"
                anchors.right: parent.right
                y: Theme.px(44 * 1.1 + 14)
                text: "Refresh"
                font.pixelSize: Theme.px(15)
                onClicked: installer.refreshDisks()
            }
        }

        Flickable {
            id: list
            width: parent.width
            readonly property int rows: Math.ceil(s.disks.length / s.cols)
            height: s.disks.length === 0 ? empty.height
                    : Math.min(rows, 2) * Theme.px(196) + (Math.min(rows, 2) - 1) * s.gap
            contentHeight: grid.height
            clip: rows > 2
            interactive: rows > 2
            boundsBehavior: Flickable.StopAtBounds
            Grid {
                id: grid
                columns: s.cols
                spacing: s.gap
                Repeater {
                    model: s.disks
                    DiskCard {
                        objectName: "disk_" + modelData.path
                        width: (list.width - (s.cols - 1) * s.gap) / s.cols
                        disk: modelData
                        onPicked: installer.selectDisk(modelData.path)
                    }
                }
            }
            Rectangle {
                id: empty
                visible: s.disks.length === 0
                width: parent.width
                height: Theme.px(150)
                radius: Theme.px(20)
                color: Theme.card
                border.width: Math.max(1, Theme.px(1))
                border.color: Theme.line
                Column {
                    anchors.centerIn: parent
                    width: parent.width - Theme.px(80)
                    spacing: Theme.px(8)
                    Text {
                        objectName: "noDisks"
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        text: installer.diskError !== "" ? "Couldn't list the drives: " + installer.diskError
                                                          : "No drive was found that Portals can be installed on."
                        color: Theme.text
                        font.family: Theme.font
                        font.pixelSize: Theme.px(17)
                        font.weight: Font.Medium
                    }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        text: "The USB stick or DVD Portals is running from isn't shown. Connect a drive and press Refresh."
                        color: Theme.muted
                        font.family: Theme.font
                        font.pixelSize: Theme.px(14)
                    }
                }
            }
        }

        Item { width: 1; height: Theme.px(22) }
        Rectangle {
            width: parent.width
            height: notice.implicitHeight + Theme.px(32)
            radius: Theme.px(16)
            color: Qt.rgba(232/255, 121/255, 43/255, 0.10)
            border.width: Math.max(1, Theme.px(1))
            border.color: Qt.rgba(232/255, 121/255, 43/255, 0.30)
            Text {
                id: notice
                objectName: "eraseNotice"
                x: Theme.px(20)
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - Theme.px(40)
                wrapMode: Text.WordWrap
                textFormat: Text.StyledText
                text: installer.diskTitle !== ""
                      ? "Everything on <b><font color=\"#FFFFFF\">" + installer.diskTitle.replace(/&/g, "&amp;").replace(/</g, "&lt;")
                        + "</font></b> will be erased, including files and any other system on it."
                      : "Pick a drive above. Everything on it will be erased, including files and any other system on it."
                color: "#F3D9C4"
                font.family: Theme.font
                font.pixelSize: Theme.px(15)
                lineHeight: 1.2
            }
        }
        Item { width: 1; height: Theme.px(28) }
        Item {
            width: parent.width
            height: holdBtn.height
            Btn {
                id: backBtn
                anchors.verticalCenter: parent.verticalCenter
                text: "Back"; kind: "text"; padX: 22; fontSize: 15
                onClicked: installer.goBack()
            }
            HoldButton {
                id: holdBtn
                objectName: "holdButton"
                anchors.right: parent.right
                holdMs: installer.holdMs
                enabled: installer.diskTitle !== ""
                onCompleted: {
                    if (installer.confirmErase()) advance.start()
                    else reset()
                }
            }
        }
    }
    Timer {
        id: advance
        interval: Theme.motion ? 180 : 0
        onTriggered: { installer.goNext(); holdBtn.reset() }
    }
    Connections {
        target: installer
        function onDisksChanged() { holdBtn.reset() }
    }
}
