import QtQuick

Page {
    id: s
    objectName: "regionScreen"
    firstFocus: okBtn

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        y: Theme.px(72)
        width: Theme.px(600)

        Title {
            text: "Does this look right?"
            sub: "We picked these from your PC. Change anything that's off."
            gapBelow: 32
        }
        Column {
            width: parent.width
            spacing: Theme.px(10)
            Repeater {
                model: [
                    { kind: "language", label: "Language", value: installer.languageName, icon: "lang" },
                    { kind: "keyboard", label: "Keyboard", value: installer.keyboardName, icon: "kb" },
                    { kind: "timezone", label: "Time zone", value: installer.timezoneName, icon: "tz" }
                ]
                Rectangle {
                    width: parent.width
                    height: Theme.px(82)
                    radius: Theme.px(18)
                    color: rowMouse.containsMouse ? Theme.cardHover : Theme.card
                    border.width: Math.max(1, Theme.px(1))
                    border.color: Theme.line
                    MouseArea { id: rowMouse; anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.NoButton }
                    Rectangle {
                        id: iconBox
                        x: Theme.px(21)
                        anchors.verticalCenter: parent.verticalCenter
                        width: Theme.px(44); height: width; radius: Theme.px(12)
                        color: Qt.rgba(232/255, 121/255, 43/255, 0.16)
                        Image {
                            anchors.centerIn: parent
                            width: Theme.px(22); height: width
                            source: "icons/" + modelData.icon + ".svg"
                            sourceSize: Qt.size(width, height)
                        }
                    }
                    Column {
                        anchors.left: iconBox.right
                        anchors.leftMargin: Theme.px(16)
                        anchors.right: change.left
                        anchors.rightMargin: Theme.px(16)
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.px(2)
                        Text {
                            text: modelData.label
                            color: Theme.muted
                            font.family: Theme.font
                            font.pixelSize: Theme.px(13)
                        }
                        Text {
                            objectName: "value_" + modelData.kind
                            width: parent.width
                            elide: Text.ElideRight
                            text: modelData.value
                            color: Theme.text
                            font.family: Theme.font
                            font.pixelSize: Theme.px(17)
                            font.weight: Font.Medium
                        }
                    }
                    Btn {
                        id: change
                        objectName: "change_" + modelData.kind
                        anchors.right: parent.right
                        anchors.rightMargin: Theme.px(21)
                        anchors.verticalCenter: parent.verticalCenter
                        text: "Change"
                        kind: "outline"; fill: "transparent"; border: Theme.line2
                        h: 40; padX: 16; fontSize: 14; weight: Font.Normal
                        Accessible.name: "Change " + modelData.label.toLowerCase()
                        onClicked: win.openPicker(modelData.kind)
                    }
                }
            }
        }
        Item { width: 1; height: Theme.px(40) }
        Item {
            width: parent.width
            height: okBtn.height
            Btn { text: "Back"; kind: "text"; padX: 22; fontSize: 15; onClicked: installer.goBack() }
            Btn {
                id: okBtn
                objectName: "regionNext"
                anchors.right: parent.right
                text: "Looks good"
                onClicked: installer.goNext()
            }
        }
    }
}
