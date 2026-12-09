/*
    Portals lock screen: shown instead of the password block when PAM unlocked
    without asking for anything (passwordless account), as upstream
    NoPasswordUnlock.qml (plasma-desktop Plasma/6.3): an "Unlock" button that
    calls Qt.quit(). The greeter only exits if the authenticator really is unlocked.

    SPDX-License-Identifier: GPL-2.0-or-later
*/
import QtQuick
import QtQuick.Controls.Basic

FocusScope {
    id: noPassword
    objectName: "noPasswordUnlock"

    property real s: 1
    property string fontFamily: ""
    property string userName: ""
    property string userIcon: ""

    focus: true

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        y: parent.height * 0.5 - avatarItem.height - 40 * noPassword.s
        spacing: 0

        Avatar {
            id: avatarItem
            anchors.horizontalCenter: parent.horizontalCenter
            width: 176 * noPassword.s
            height: width
            iconSource: noPassword.userIcon
            label: noPassword.userName
            fontFamily: noPassword.fontFamily
        }

        Item { width: 1; height: 20 * noPassword.s }

        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: noPassword.userName
            textFormat: Text.PlainText
            color: "#F3E6D6"
            font.family: noPassword.fontFamily
            font.pixelSize: Math.round(30 * noPassword.s)
            font.weight: Font.DemiBold
        }

        Item { width: 1; height: 22 * noPassword.s }

        AbstractButton {
            id: loginButton
            objectName: "unlockButton"
            anchors.horizontalCenter: parent.horizontalCenter
            width: 200 * noPassword.s
            height: 40 * noPassword.s
            focus: true
            hoverEnabled: true
            text: i18nd("plasma_shell_org.kde.plasma.desktop", "Unlock")
            Accessible.name: text
            background: Rectangle {
                radius: 6 * noPassword.s
                color: loginButton.down ? Qt.darker("#E8731A", 1.12)
                     : loginButton.hovered ? "#F28C38" : "#E8731A"
                border.width: loginButton.activeFocus ? 2 : 0
                border.color: "#F3E6D6"
            }
            contentItem: Text {
                text: loginButton.text
                color: "#FFFFFF"
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                font.family: noPassword.fontFamily
                font.pixelSize: Math.round(15 * noPassword.s)
                font.weight: Font.DemiBold
            }
            onClicked: Qt.quit()
            Keys.onEnterPressed: clicked()
            Keys.onReturnPressed: clicked()
        }
    }

    Component.onCompleted: forceActiveFocus()
}
