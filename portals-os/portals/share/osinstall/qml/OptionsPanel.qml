import QtQuick

// Less common account settings: sign-in name, computer name, no password,
// automatic sign-in.
Overlay {
    id: p
    title: "More options"
    cardWidth: 560
    cardHeight: 560
    firstFocus: user.input

    onShownChanged: if (shown) { user.text = installer.userName; host.text = installer.hostName }

    Column {
        width: parent.width
        spacing: Theme.px(16)
        Field {
            id: user
            objectName: "userField"
            label: "Sign-in name"
            onEdited: (t) => installer.setUserName(t)
        }
        Field {
            id: host
            objectName: "hostField"
            label: "Computer name"
            onEdited: (t) => installer.setHostName(t)
        }
        Connections {
            target: installer
            function onChanged() {
                if (!user.input.activeFocus) user.text = installer.userName
                if (!host.input.activeFocus) host.text = installer.hostName
            }
        }
        Item { width: 1; height: Theme.px(2) }
        Toggle {
            objectName: "noPasswordToggle"
            text: "No password (test machines only)"
            note: "Anyone can sign in and act as administrator without a password."
            checked: installer.noPassword
            onToggled: (on) => installer.setNoPassword(on)
        }
        Toggle {
            objectName: "autoLoginToggle"
            text: "Sign in automatically"
            checked: installer.autoLogin
            onToggled: (on) => installer.setAutoLogin(on)
        }
    }
    Btn {
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        text: "Done"
        h: 46; padX: 26
        onClicked: p.close()
    }
}
