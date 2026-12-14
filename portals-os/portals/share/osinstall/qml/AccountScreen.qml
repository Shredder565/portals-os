import QtQuick

Page {
    id: s
    objectName: "accountScreen"
    firstFocus: nameField.input
    readonly property var errors: installer.errors

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        y: Theme.px(56)
        width: Theme.px(600)

        Title {
            text: "Who's using this PC?"
            sub: "Pick a picture and a name. You can change both later."
        }
        Row {
            spacing: Theme.px(12)
            Repeater {
                model: installer.avatarColors
                FocusScope {
                    id: av
                    objectName: "avatar_" + index
                    readonly property bool selected: installer.avatar === index
                    width: Theme.px(64); height: width
                    activeFocusOnTab: true
                    Accessible.role: Accessible.RadioButton
                    Accessible.name: "Picture " + (index + 1)
                    Accessible.checked: selected
                    Accessible.onPressAction: installer.setAvatar(index)
                    Rectangle {   // 0 0 0 3px background, 0 0 0 6px accent
                        anchors.fill: parent
                        anchors.margins: -Theme.px(6)
                        radius: width / 2
                        color: Theme.accent
                        visible: av.selected || (av.activeFocus && Theme.focusVisible)
                        opacity: av.selected ? 1 : 0.55
                        Rectangle {
                            anchors.fill: parent
                            anchors.margins: Theme.px(3)
                            radius: width / 2
                            color: Theme.bg
                        }
                    }
                    Image {
                        anchors.fill: parent
                        source: "image://fx/avatar/" + modelData.substring(1)
                        sourceSize: Qt.size(width, height)
                    }
                    Text {
                        anchors.centerIn: parent
                        text: installer.initial !== "" ? installer.initial : "P"
                        color: Theme.accentInk
                        font.family: Theme.font
                        font.pixelSize: Theme.px(24)
                        font.weight: Font.Bold
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: { av.forceActiveFocus(); installer.setAvatar(index) }
                    }
                    Keys.onPressed: (e) => {
                        if (e.key === Qt.Key_Space || e.key === Qt.Key_Return || e.key === Qt.Key_Enter) {
                            e.accepted = true; installer.setAvatar(index)
                        }
                    }
                }
            }
        }
        Item { width: 1; height: Theme.px(28) }
        Column {
            width: parent.width
            spacing: Theme.px(14)
            Field {
                id: nameField
                objectName: "nameField"
                label: "Your name"
                placeholder: "Alex Morgan"
                error: s.errors.name || ""
                onEdited: (t) => installer.setFullName(t)
                Component.onCompleted: text = installer.fullName
            }
            Field {
                id: pw
                objectName: "passwordField"
                label: "Password"
                password: true
                enabled: !installer.noPassword
                placeholder: installer.noPassword ? "No password (test machine)" : ""
                error: s.errors.password || ""
                onEdited: (t) => installer.setPassword(t)
            }
            Field {
                id: pw2
                objectName: "password2Field"
                label: "Confirm password"
                password: true
                enabled: !installer.noPassword
                error: s.errors.password2 || ""
                onEdited: (t) => installer.setPassword2(t)
            }
            Connections {
                target: installer
                function onChanged() {
                    if (installer.noPassword) { pw.text = ""; pw2.text = "" }
                }
            }
            Row {
                spacing: 0
                Text {
                    objectName: "signInName"
                    text: "Sign-in name: "
                    color: Theme.muted
                    font.family: Theme.font
                    font.pixelSize: Theme.px(13)
                }
                Text {
                    text: installer.userName !== "" ? installer.userName : "—"
                    color: Theme.text
                    font.family: Theme.font
                    font.pixelSize: Theme.px(13)
                }
                Text {
                    text: "  ·  "
                    color: Theme.muted
                    font.family: Theme.font
                    font.pixelSize: Theme.px(13)
                }
                Link {
                    objectName: "moreOptions"
                    text: "More options"
                    font.pixelSize: Theme.px(13)
                    onClicked: win.openOptions()
                }
            }
            Text {
                objectName: "accountError"
                width: parent.width
                visible: text !== ""
                text: s.errors.other || ""
                wrapMode: Text.WordWrap
                color: Theme.error
                font.family: Theme.font
                font.pixelSize: Theme.px(13)
            }
        }
        Item { width: 1; height: Theme.px(34) }
        Item {
            width: parent.width
            height: Theme.px(50)
            Btn { text: "Back"; kind: "text"; padX: 22; fontSize: 15; onClicked: installer.goBack() }
            Btn {
                objectName: "accountNext"
                anchors.right: parent.right
                text: "Continue"
                onClicked: {
                    if (!installer.goNext()) {
                        if (s.errors.name) nameField.input.forceActiveFocus()
                        else if (s.errors.password) pw.input.forceActiveFocus()
                        else if (s.errors.password2) pw2.input.forceActiveFocus()
                    }
                }
            }
        }
    }
    Keys.onReturnPressed: installer.goNext()
}
