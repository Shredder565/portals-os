/*
    Portals lock screen: the sign-in block (avatar, name, password field, messages).

    API mirrors upstream MainBlock.qml (plasma-desktop Plasma/6.3
    desktoppackage/contents/lockscreen/MainBlock.qml): mainPasswordBox, showPassword,
    lockScreenUiVisible, notificationMessage, signal passwordResult(password),
    startLogin(), and the fingerprint / smartcard hint labels.
    The look is the sign-in card of the Portals SDDM theme.

    SPDX-License-Identifier: LGPL-2.0-or-later
*/

import QtQuick
import QtQuick.Controls.Basic

import org.kde.kscreenlocker 1.0 as ScreenLocker

FocusScope {
    id: sessionManager

    property Item lockRoot
    readonly property alias mainPasswordBox: passwordField
    property bool lockScreenUiVisible: false
    property alias showPassword: revealButton.checked
    property string notificationMessage: ""
    property string errorText: ""
    property bool capsLockOn: false
    property bool busy: false
    property bool graceLocked: false

    property real s: 1
    property string fontFamily: ""
    property string userName: ""
    property string userIcon: ""

    readonly property color accent: "#E8731A"
    readonly property color cream: "#F3E6D6"
    readonly property color muted: "#B79C82"
    readonly property color warn: "#F7B27A"

    signal passwordResult(string password)
    signal edited()
    signal clicked()

    function startLogin() {
        const password = passwordField.text;
        // Works round https://bugreports.qt.io/browse/QTBUG-55460 (as upstream).
        submitButton.forceActiveFocus();
        passwordResult(password);
    }

    function playRejectAnimation() {
        shake.restart();
    }

    // Click on empty space returns focus to the password field.
    MouseArea {
        anchors.fill: parent
        onClicked: sessionManager.clicked()
    }

    Column {
        id: card
        anchors.horizontalCenter: parent.horizontalCenter
        y: parent.height * 0.5 - avatarItem.height - 40 * sessionManager.s
        spacing: 0

        Avatar {
            id: avatarItem
            anchors.horizontalCenter: parent.horizontalCenter
            width: 176 * sessionManager.s
            height: width
            iconSource: sessionManager.userIcon
            label: sessionManager.userName
            fontFamily: sessionManager.fontFamily
        }

        Item { width: 1; height: 20 * sessionManager.s }

        Text {
            objectName: "userNameText"
            anchors.horizontalCenter: parent.horizontalCenter
            text: sessionManager.userName
            textFormat: Text.PlainText
            color: sessionManager.cream
            font.family: sessionManager.fontFamily
            font.pixelSize: Math.round(30 * sessionManager.s)
            font.weight: Font.DemiBold
        }

        Item { width: 1; height: 22 * sessionManager.s }

        Rectangle {
            id: passwordBox
            anchors.horizontalCenter: parent.horizontalCenter
            width: 320 * sessionManager.s
            height: 40 * sessionManager.s
            radius: 6 * sessionManager.s
            color: Qt.rgba(0.17, 0.11, 0.08, 0.78)
            border.width: 1
            border.color: Qt.rgba(0.95, 0.9, 0.84, passwordField.activeFocus ? 0.30 : 0.20)
            opacity: passwordField.enabled ? 1 : 0.75
            clip: true
            transform: Translate { id: shakeShift; x: 0 }

            SequentialAnimation {
                id: shake
                NumberAnimation { target: shakeShift; property: "x"; to: -10 * sessionManager.s; duration: 50 }
                NumberAnimation { target: shakeShift; property: "x"; to: 10 * sessionManager.s; duration: 70 }
                NumberAnimation { target: shakeShift; property: "x"; to: -6 * sessionManager.s; duration: 70 }
                NumberAnimation { target: shakeShift; property: "x"; to: 4 * sessionManager.s; duration: 60 }
                NumberAnimation { target: shakeShift; property: "x"; to: 0; duration: 50 }
            }

            // Accent underline when focused.
            Rectangle {
                anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                height: 2 * sessionManager.s
                color: passwordField.activeFocus ? sessionManager.accent : "transparent"
            }

            TextField {
                id: passwordField
                objectName: "passwordField"
                anchors { left: parent.left; right: revealButton.left; top: parent.top; bottom: parent.bottom }
                anchors.leftMargin: 6 * sessionManager.s
                focus: true
                enabled: !sessionManager.busy && !sessionManager.graceLocked
                echoMode: revealButton.checked ? TextInput.Normal : TextInput.Password
                passwordCharacter: "•"
                placeholderText: i18nd("plasma_shell_org.kde.plasma.desktop", "Password")
                placeholderTextColor: sessionManager.muted
                color: sessionManager.cream
                selectionColor: sessionManager.accent
                selectedTextColor: "#FFFFFF"
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(15 * sessionManager.s)
                font.letterSpacing: echoMode === TextInput.Password && text.length > 0 ? 1.5 : 0
                verticalAlignment: TextInput.AlignVCenter
                inputMethodHints: Qt.ImhHiddenText | Qt.ImhSensitiveData | Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                background: Item {}
                // As upstream: the field keeps focus while the UI is hidden; don't
                // render a blinking cursor then.
                cursorVisible: activeFocus && sessionManager.lockScreenUiVisible
                Accessible.name: i18nd("plasma_shell_org.kde.plasma.desktop", "Password")
                onAccepted: {
                    if (sessionManager.lockScreenUiVisible) {
                        sessionManager.startLogin();
                    }
                }
                onTextEdited: sessionManager.edited()
                KeyNavigation.tab: submitButton

                Connections {
                    target: sessionManager.lockRoot
                    function onClearPassword() {
                        passwordField.forceActiveFocus();
                        passwordField.text = "";
                    }
                    function onNotificationRepeated() {
                        shake.restart();
                    }
                }
            }

            AbstractButton {
                id: revealButton
                objectName: "revealButton"
                anchors { right: submitButton.left; verticalCenter: parent.verticalCenter; rightMargin: 2 * sessionManager.s }
                width: 32 * sessionManager.s
                height: 32 * sessionManager.s
                checkable: true
                hoverEnabled: true
                focusPolicy: Qt.NoFocus
                visible: passwordField.text.length > 0
                Accessible.name: checked ? i18nd("plasma_shell_org.kde.plasma.desktop", "Hide password")
                                         : i18nd("plasma_shell_org.kde.plasma.desktop", "Show password")
                background: Rectangle {
                    radius: 4 * sessionManager.s
                    color: revealButton.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.12) : "transparent"
                }
                contentItem: Item {
                    Image {
                        anchors.centerIn: parent
                        width: 18 * sessionManager.s
                        height: width
                        sourceSize.width: width * 2
                        sourceSize.height: height * 2
                        source: revealButton.checked ? "assets/eye-off.svg" : "assets/eye.svg"
                        opacity: 0.85
                    }
                }
                onClicked: passwordField.forceActiveFocus()
            }

            AbstractButton {
                id: submitButton
                objectName: "submitButton"
                anchors { right: parent.right; verticalCenter: parent.verticalCenter; rightMargin: 4 * sessionManager.s }
                width: 32 * sessionManager.s
                height: 32 * sessionManager.s
                hoverEnabled: true
                enabled: passwordField.enabled
                Accessible.name: i18nd("plasma_shell_org.kde.plasma.desktop", "Unlock")
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: i18nd("plasma_shell_org.kde.plasma.desktop", "Unlock")
                background: Rectangle {
                    radius: 4 * sessionManager.s
                    color: submitButton.down ? Qt.darker(sessionManager.accent, 1.12)
                         : submitButton.hovered ? "#F28C38" : sessionManager.accent
                    opacity: submitButton.enabled ? 1 : 0.5
                    border.width: submitButton.visualFocus ? 2 : 0
                    border.color: sessionManager.cream
                }
                contentItem: Item {
                    Image {
                        anchors.centerIn: parent
                        width: 18 * sessionManager.s
                        height: width
                        sourceSize.width: width * 2
                        sourceSize.height: height * 2
                        source: "assets/arrow.svg"
                        mirror: sessionManager.LayoutMirroring.enabled
                    }
                }
                onClicked: sessionManager.startLogin()
                Keys.onReturnPressed: clicked()
                Keys.onEnterPressed: clicked()
            }
        }

        Item { width: 1; height: 14 * sessionManager.s }

        // Status lines: busy / error, Caps Lock, PAM messages, fingerprint / smartcard.
        Column {
            id: statusColumn
            anchors.horizontalCenter: parent.horizontalCenter
            width: 420 * sessionManager.s
            spacing: 6 * sessionManager.s

            Text {
                objectName: "errorText"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                visible: text !== ""
                text: sessionManager.busy ? i18nd("plasma_shell_org.kde.plasma.desktop", "Unlocking…") : sessionManager.errorText
                color: sessionManager.busy ? sessionManager.cream : sessionManager.warn
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(15 * sessionManager.s)
                font.weight: sessionManager.busy ? Font.Normal : Font.Medium
            }
            Text {
                objectName: "capsLockText"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                visible: sessionManager.capsLockOn
                text: i18nd("plasma_shell_org.kde.plasma.desktop", "Caps Lock is on")
                color: sessionManager.muted
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(14 * sessionManager.s)
            }
            Text {
                objectName: "notificationText"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                visible: text !== ""
                text: sessionManager.notificationMessage
                color: sessionManager.cream
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(14 * sessionManager.s)
            }

            FailableLabel {
                objectName: "fingerprintHint"
                kind: ScreenLocker.Authenticator.Fingerprint
                label: i18nd("plasma_shell_org.kde.plasma.desktop", "(or scan your fingerprint on the reader)")
                width: statusColumn.width
                normalColor: sessionManager.muted
                errorColor: sessionManager.warn
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(14 * sessionManager.s)
            }
            FailableLabel {
                objectName: "smartcardHint"
                kind: ScreenLocker.Authenticator.Smartcard
                label: i18nd("plasma_shell_org.kde.plasma.desktop", "(or scan your smartcard)")
                width: statusColumn.width
                normalColor: sessionManager.muted
                errorColor: sessionManager.warn
                font.family: sessionManager.fontFamily
                font.pixelSize: Math.round(14 * sessionManager.s)
            }
        }
    }

    // Hint for non-interactive authenticators (as upstream): shows the
    // authenticator's error for a moment, then goes back to the hint.
    component FailableLabel : Text {
        id: _failableLabel
        required property int kind
        required property string label
        property color normalColor: "#B79C82"
        property color errorColor: "#F7B27A"
        property bool showingError: false
        property string errorMessage: ""

        visible: (authenticator.authenticatorTypes & kind) !== 0
        text: showingError && errorMessage !== "" ? errorMessage : label
        color: showingError ? errorColor : normalColor
        textFormat: Text.PlainText
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.WordWrap

        Connections {
            target: authenticator
            function onNoninteractiveError(kind, authenticator) {
                if (kind & _failableLabel.kind) {
                    // `authenticator` here is the non-interactive PamAuthenticator that failed
                    _failableLabel.errorMessage = authenticator ? authenticator.errorMessage : "";
                    _failableLabel.showingError = true;
                    _timer.restart();
                }
            }
        }
        Timer {
            id: _timer
            interval: 5000
            onTriggered: _failableLabel.showingError = false
        }
    }
}
