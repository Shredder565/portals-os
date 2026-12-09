/*
    Portals lock screen UI.

    Behaviour mirrors the upstream Breeze lock screen
    (plasma-desktop Plasma/6.3 desktoppackage/contents/lockscreen/LockScreenUi.qml):
      - the UI wakes on key press / click and calls authenticator.startAuthenticating()
      - the password is passed to authenticator.respond(password)
      - authenticator.failed(kind) with kind == 0 (interactive) => error + 3 s grace lock,
        then clearPassword() and startAuthenticating() again
      - authenticator.succeeded(): Qt.quit() if a prompt was shown (hadPrompt),
        otherwise (passwordless account) NoPasswordUnlock.qml is pushed
      - info/error/prompt messages from PAM are collected in root.notification
      - Sleep / Hibernate / Switch User actions, Caps Lock state, keyboard layout switcher
    The look follows the Portals SDDM theme (share/sddm/themes/portals/Main.qml).

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQml
import QtQuick
import QtQuick.Controls.Basic

import org.kde.plasma.private.sessions 2.0
import org.kde.plasma.private.keyboardindicator as KeyboardIndicator

Item {
    id: lockScreenUi

    // The LockScreen.qml root item (notification, clearPassword(), suspend*...).
    property Item lockRoot

    // ---------------------------------------------------------------- style
    QtObject {
        id: colors
        readonly property color accent: "#E8731A"
        readonly property color accentHover: "#F28C38"
        readonly property color accentPressed: Qt.darker(accent, 1.12)
        readonly property color bark: "#2B1D14"
        readonly property color barkLight: "#3A281B"
        readonly property color barkDark: "#1E140C"
        readonly property color cream: "#F3E6D6"
        readonly property color muted: "#B79C82"
        readonly property color warn: "#F7B27A"
    }

    readonly property real s: Math.max(0.7, Math.min(1.8, Math.min(width / 1920, height / 1080)))
    readonly property string fontFamily: Qt.application.font.family

    // If we're using software rendering, MultiEffect does nothing: use fallbacks.
    readonly property bool effectsUsable: GraphicsInfo.api !== GraphicsInfo.Software
                                          && GraphicsInfo.api !== GraphicsInfo.Unknown

    // The lock-screen wallpaper configured in System Settings, provided by the greeter
    // as the `wallpaper` context property (the same object upstream feeds to WallpaperFader).
    readonly property Item wallpaperSource: (typeof wallpaper !== "undefined" && wallpaper) ? wallpaper : null

    readonly property bool showClock: typeof config === "undefined" || !config
                                      || config.alwaysShowClock === undefined || !!config.alwaysShowClock

    readonly property string userName: typeof kscreenlocker_userName !== "undefined" ? String(kscreenlocker_userName) : ""
    readonly property string userIcon: (typeof kscreenlocker_userImage !== "undefined" && kscreenlocker_userImage !== "")
                                       ? "file://" + String(kscreenlocker_userImage).split("/").map(encodeURIComponent).join("/")
                                       : ""

    property string errorText: ""

    function handleMessage(msg) {
        if (!msg) {
            return;
        }
        if (!lockRoot.notification) {
            lockRoot.notification += msg;
        } else if (lockRoot.notification.includes(msg)) {
            lockRoot.notificationRepeated();
        } else {
            lockRoot.notification += "\n" + msg;
        }
        notificationRemoveTimer.restart();
    }

    Connections {
        target: authenticator
        function onFailed(kind) {
            if (kind != 0) { // if this is coming from the noninteractive authenticators
                return;
            }
            lockScreenUi.errorText = i18nd("plasma_shell_org.kde.plasma.desktop", "That password is incorrect. Try again.");
            mainBlock.mainPasswordBox.clear();
            graceLockTimer.restart();
            mainBlock.playRejectAnimation();
        }

        function onSucceeded() {
            if (authenticator.hadPrompt) {
                Qt.quit();
            } else {
                mainStack.replace(null, Qt.resolvedUrl("NoPasswordUnlock.qml"),
                    {
                        userName: lockScreenUi.userName,
                        userIcon: lockScreenUi.userIcon,
                        fontFamily: lockScreenUi.fontFamily,
                        s: lockScreenUi.s,
                    },
                    StackView.Immediate,
                );
                mainStack.forceActiveFocus();
            }
        }

        function onInfoMessageChanged() {
            lockScreenUi.handleMessage(authenticator.infoMessage);
        }

        function onErrorMessageChanged() {
            lockScreenUi.handleMessage(authenticator.errorMessage);
        }

        function onPromptChanged(msg) {
            lockScreenUi.handleMessage(authenticator.prompt);
        }
        function onPromptForSecretChanged(msg) {
            mainBlock.showPassword = false;
            if (lockScreenRoot.uiVisible) {
                mainBlock.mainPasswordBox.forceActiveFocus();
            }
        }
    }

    SessionManagement {
        id: sessionManagement
    }

    KeyboardIndicator.KeyState {
        id: capsLockState
        key: Qt.Key_CapsLock
    }

    Connections {
        target: sessionManagement
        function onAboutToSuspend() {
            lockRoot.clearPassword();
        }
    }

    Timer {
        id: clockTimer
        property date now: new Date()
        interval: 1000
        repeat: true
        running: true
        triggeredOnStart: true
        onTriggered: now = new Date()
    }

    MouseArea {
        id: lockScreenRoot
        objectName: "lockScreenRoot"

        property bool uiVisible: false
        property bool cursorShown: false
        property bool blockUI: mainStack.depth > 1 || mainBlock.mainPasswordBox.text.length > 0

        anchors.fill: parent
        hoverEnabled: true
        cursorShape: (uiVisible || cursorShown) ? Qt.ArrowCursor : Qt.BlankCursor
        focus: true

        function wake() {
            uiVisible = true;
            fadeoutTimer.restart();
        }

        onPressed: wake()
        onPositionChanged: {
            cursorShown = true;
            if (uiVisible) {
                fadeoutTimer.restart();
            }
        }
        onWheel: wheel => wake()

        onUiVisibleChanged: {
            if (blockUI) {
                fadeoutTimer.running = false;
            } else if (uiVisible) {
                fadeoutTimer.restart();
            }
            if (uiVisible) {
                refreshSnapshot();
                if (mainStack.currentItem === mainBlock) {
                    mainBlock.mainPasswordBox.forceActiveFocus();
                } else {
                    mainStack.forceActiveFocus();
                }
            } else {
                lockScreenUi.errorText = "";
                cursorShown = false;
                lockScreenRoot.forceActiveFocus();
            }
            authenticator.startAuthenticating();
        }
        onBlockUIChanged: {
            if (blockUI) {
                fadeoutTimer.running = false;
                uiVisible = true;
            } else {
                fadeoutTimer.restart();
            }
        }

        Keys.onPressed: event => {
            if (event.key === Qt.Key_Escape) {
                // If the escape key is pressed, kscreenlocker will turn off the screen.
                // We do not want to show the password prompt in this case.
                if (uiVisible) {
                    uiVisible = false;
                    lockRoot.clearPassword();
                    lockScreenRoot.forceActiveFocus();
                }
                event.accepted = true;
                return;
            }
            if (uiVisible) {
                fadeoutTimer.restart();
                event.accepted = false;
                return;
            }
            if (event.key === Qt.Key_CapsLock || event.key === Qt.Key_Shift
                    || event.key === Qt.Key_Control || event.key === Qt.Key_Alt
                    || event.key === Qt.Key_Meta || event.key === Qt.Key_NumLock
                    || event.key === Qt.Key_AltGr || event.key === Qt.Key_Super_L
                    || event.key === Qt.Key_Super_R) {
                return;
            }
            wake();
            // Typing straight away should not lose the first character.
            if (event.text.length > 0 && event.text.trim() !== "" && event.text.charCodeAt(0) >= 32
                    && mainStack.currentItem === mainBlock && mainBlock.mainPasswordBox.enabled) {
                mainBlock.mainPasswordBox.insert(mainBlock.mainPasswordBox.cursorPosition, event.text);
            }
            event.accepted = true;
        }

        Timer {
            id: fadeoutTimer
            interval: 10000
            onTriggered: {
                if (!lockScreenRoot.blockUI) {
                    mainBlock.showPassword = false;
                    lockScreenRoot.uiVisible = false;
                }
            }
        }
        Timer {
            id: notificationRemoveTimer
            interval: 3000
            onTriggered: lockRoot.notification = ""
        }
        Timer {
            id: graceLockTimer
            objectName: "graceLockTimer"
            interval: 3000
            onTriggered: {
                lockRoot.clearPassword();
                authenticator.startAuthenticating();
            }
        }

        // ------------------------------------------------------- background
        Rectangle {
            id: fallbackBackground
            anchors.fill: parent
            visible: !lockScreenUi.wallpaperSource && fallbackImage.status !== Image.Ready
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#4A2E1A" }
                GradientStop { position: 0.45; color: colors.bark }
                GradientStop { position: 1.0; color: colors.barkDark }
            }
            Rectangle {
                anchors.fill: parent
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: Qt.rgba(0.91, 0.45, 0.10, 0.22) }
                    GradientStop { position: 0.6; color: "transparent" }
                }
            }
        }

        // Used only when the greeter gives us no wallpaper item.
        Image {
            id: fallbackImage
            anchors.fill: parent
            source: lockScreenUi.wallpaperSource ? "" : lockScreenUi.lockRoot.fallbackWallpaper
            fillMode: Image.PreserveAspectCrop
            sourceSize.width: lockScreenUi.width
            sourceSize.height: lockScreenUi.height
            cache: false
            visible: status === Image.Ready
        }

        readonly property Item blurSourceItem: lockScreenUi.wallpaperSource
                                              ? lockScreenUi.wallpaperSource
                                              : (fallbackImage.status === Image.Ready ? fallbackImage : null)

        Loader {
            id: blurLoader
            anchors.fill: parent
            active: lockScreenRoot.blurSourceItem !== null && lockScreenUi.effectsUsable
            source: "BlurredWallpaper.qml"
            opacity: lockScreenRoot.uiVisible ? 1 : 0
            visible: opacity > 0
            onLoaded: item.source = Qt.binding(() => lockScreenRoot.blurSourceItem)
            Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
        }

        // Cheap fallback blur when MultiEffect is unavailable (software rendering,
        // e.g. in VMs): a tiny snapshot of the wallpaper, smoothly upscaled.
        property url lowResSnapshot: ""
        function refreshSnapshot() {
            if (blurLoader.status === Loader.Ready || !lockScreenUi.wallpaperSource
                    || lockScreenUi.wallpaperSource.width <= 0 || lockScreenUi.wallpaperSource.height <= 0) {
                return;
            }
            const h = Math.max(1, Math.round(48 * lockScreenUi.wallpaperSource.height / lockScreenUi.wallpaperSource.width));
            lockScreenUi.wallpaperSource.grabToImage(result => {
                lockScreenRoot.lowResSnapshot = result.url;
            }, Qt.size(48, h));
        }

        Image {
            id: lowResBlur
            anchors.fill: parent
            source: blurLoader.status !== Loader.Ready && !lockScreenUi.wallpaperSource
                    && fallbackImage.status === Image.Ready ? fallbackImage.source : ""
            fillMode: Image.PreserveAspectCrop
            sourceSize.width: 48
            smooth: true
            cache: false
            opacity: lockScreenRoot.uiVisible ? 1 : 0
            visible: opacity > 0 && status === Image.Ready
            Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
        }
        Image {
            id: lowResSnapshotImage
            anchors.fill: parent
            source: blurLoader.status !== Loader.Ready && lockScreenUi.wallpaperSource ? lockScreenRoot.lowResSnapshot : ""
            fillMode: Image.PreserveAspectCrop
            smooth: true
            cache: false
            opacity: lockScreenRoot.uiVisible ? 1 : 0
            visible: opacity > 0 && status === Image.Ready
            Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
        }

        // Dim overlay (stronger if the wallpaper could not be blurred).
        Rectangle {
            anchors.fill: parent
            color: colors.barkDark
            opacity: !lockScreenRoot.uiVisible ? 0.0
                     : (blurLoader.status === Loader.Ready || lowResBlur.visible || lowResSnapshotImage.visible ? 0.45 : 0.7)
            Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
        }

        // -------------------------------------------------------- lock view
        Item {
            id: lockView
            objectName: "lockView"
            width: parent.width
            height: parent.height
            opacity: lockScreenRoot.uiVisible ? 0 : 1
            visible: opacity > 0
            y: lockScreenRoot.uiVisible ? -parent.height * 0.35 : 0

            Behavior on y { NumberAnimation { duration: 480; easing.type: Easing.OutCubic } }
            Behavior on opacity { NumberAnimation { duration: 380; easing.type: Easing.OutCubic } }

            // Readability scrims over the wallpaper.
            Rectangle {
                anchors { left: parent.left; right: parent.right; top: parent.top }
                height: parent.height * 0.55
                gradient: Gradient {
                    GradientStop { position: 0.0; color: Qt.rgba(0.08, 0.05, 0.03, 0.45) }
                    GradientStop { position: 1.0; color: "transparent" }
                }
            }
            Rectangle {
                anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                height: parent.height * 0.25
                gradient: Gradient {
                    GradientStop { position: 0.0; color: "transparent" }
                    GradientStop { position: 1.0; color: Qt.rgba(0.08, 0.05, 0.03, 0.45) }
                }
            }

            Column {
                id: clockColumn
                objectName: "clock"
                anchors.horizontalCenter: parent.horizontalCenter
                y: parent.height * 0.13
                spacing: 2 * lockScreenUi.s
                visible: lockScreenUi.showClock

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    color: colors.cream
                    font.family: lockScreenUi.fontFamily
                    font.pixelSize: Math.round(132 * lockScreenUi.s)
                    font.weight: Font.DemiBold
                    textFormat: Text.PlainText
                    text: Qt.formatTime(clockTimer.now, Qt.locale(), Locale.ShortFormat)
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    color: colors.cream
                    font.family: lockScreenUi.fontFamily
                    font.pixelSize: Math.round(26 * lockScreenUi.s)
                    font.weight: Font.Medium
                    textFormat: Text.PlainText
                    text: Qt.locale().toString(clockTimer.now, "dddd, MMMM d")
                }
            }

            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 48 * lockScreenUi.s
                spacing: 10 * lockScreenUi.s
                opacity: 0.9

                Text {
                    anchors.verticalCenter: parent.verticalCenter
                    text: "⌃"
                    color: colors.cream
                    font.family: lockScreenUi.fontFamily
                    font.pixelSize: Math.round(18 * lockScreenUi.s)
                    SequentialAnimation on anchors.verticalCenterOffset {
                        loops: Animation.Infinite
                        running: lockView.visible
                        NumberAnimation { from: 0; to: -4 * lockScreenUi.s; duration: 900; easing.type: Easing.InOutSine }
                        NumberAnimation { from: -4 * lockScreenUi.s; to: 0; duration: 900; easing.type: Easing.InOutSine }
                    }
                }
                Text {
                    objectName: "hint"
                    anchors.verticalCenter: parent.verticalCenter
                    text: i18nd("plasma_shell_org.kde.plasma.desktop", "Press a key or click to unlock")
                    color: colors.cream
                    font.family: lockScreenUi.fontFamily
                    font.pixelSize: Math.round(15 * lockScreenUi.s)
                }
            }
        }

        // ----------------------------------------------------- sign-in view
        Item {
            id: signInView
            objectName: "signInView"
            anchors.fill: parent
            enabled: lockScreenRoot.uiVisible
            opacity: lockScreenRoot.uiVisible ? 1 : 0
            visible: opacity > 0
            scale: lockScreenRoot.uiVisible ? 1.0 : 1.04

            Behavior on opacity { NumberAnimation { duration: 420; easing.type: Easing.OutCubic } }
            Behavior on scale { NumberAnimation { duration: 480; easing.type: Easing.OutCubic } }

            StackView {
                id: mainStack
                objectName: "mainStack"
                anchors.fill: parent
                focus: true

                initialItem: MainBlock {
                    id: mainBlock
                    objectName: "mainBlock"
                    lockRoot: lockScreenUi.lockRoot
                    lockScreenUiVisible: lockScreenRoot.uiVisible
                    s: lockScreenUi.s
                    fontFamily: lockScreenUi.fontFamily
                    userName: lockScreenUi.userName
                    userIcon: lockScreenUi.userIcon
                    errorText: lockScreenUi.errorText
                    capsLockOn: capsLockState.locked
                    notificationMessage: lockScreenUi.lockRoot.notification
                    busy: !!authenticator.busy
                    graceLocked: graceLockTimer.running

                    StackView.onStatusChanged: {
                        // prepare for presenting again to the user
                        if (StackView.status === StackView.Activating) {
                            mainPasswordBox.clear();
                            mainPasswordBox.focus = true;
                            lockScreenUi.lockRoot.notification = "";
                        }
                    }

                    onPasswordResult: password => {
                        lockScreenUi.errorText = "";
                        authenticator.respond(password);
                    }
                    onEdited: lockScreenUi.errorText = ""
                    onClicked: {
                        mainPasswordBox.forceActiveFocus();
                        fadeoutTimer.restart();
                    }
                }
            }

            // Actions (bottom-right), as upstream: Sleep, Hibernate, Switch User,
            // plus the keyboard layout switcher when there are several layouts.
            Row {
                id: actionRow
                anchors { right: parent.right; bottom: parent.bottom; rightMargin: 24 * lockScreenUi.s; bottomMargin: 24 * lockScreenUi.s }
                spacing: 6 * lockScreenUi.s

                Loader {
                    id: layoutLoader
                    anchors.verticalCenter: parent.verticalCenter
                    source: "KeyboardLayoutButton.qml"
                    visible: status === Loader.Ready && item.shown
                    onLoaded: {
                        item.size = Qt.binding(() => 40 * lockScreenUi.s);
                        item.fontFamily = Qt.binding(() => lockScreenUi.fontFamily);
                    }
                }

                IconButton {
                    objectName: "sleepButton"
                    anchors.verticalCenter: parent.verticalCenter
                    visible: lockScreenUi.lockRoot.suspendToRamSupported
                    size: 40 * lockScreenUi.s
                    fontFamily: lockScreenUi.fontFamily
                    iconSource: "assets/sleep.svg"
                    label: i18nd("plasma_shell_org.kde.plasma.desktop", "Sleep")
                    onClicked: lockScreenUi.lockRoot.suspendToRam()
                }
                IconButton {
                    objectName: "hibernateButton"
                    anchors.verticalCenter: parent.verticalCenter
                    visible: lockScreenUi.lockRoot.suspendToDiskSupported
                    size: 40 * lockScreenUi.s
                    fontFamily: lockScreenUi.fontFamily
                    iconSource: "assets/hibernate.svg"
                    label: i18nd("plasma_shell_org.kde.plasma.desktop", "Hibernate")
                    onClicked: lockScreenUi.lockRoot.suspendToDisk()
                }
                IconButton {
                    objectName: "switchUserButton"
                    anchors.verticalCenter: parent.verticalCenter
                    visible: !!sessionManagement.canSwitchUser
                    size: 40 * lockScreenUi.s
                    fontFamily: lockScreenUi.fontFamily
                    iconSource: "assets/switch-user.svg"
                    label: i18nd("plasma_shell_org.kde.plasma.desktop", "Switch user")
                    onClicked: sessionManagement.switchUser()
                }
            }
        }

        // ---------------------------------------------- brand mark (top-left)
        Row {
            anchors { left: parent.left; top: parent.top; leftMargin: 28 * lockScreenUi.s; topMargin: 24 * lockScreenUi.s }
            spacing: 10 * lockScreenUi.s
            opacity: 0.92
            Image {
                anchors.verticalCenter: parent.verticalCenter
                source: "assets/logo.svg"
                width: 28 * lockScreenUi.s
                height: width
                sourceSize.width: width * 2
                sourceSize.height: height * 2
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "Portals"
                color: colors.cream
                font.family: lockScreenUi.fontFamily
                font.pixelSize: Math.round(16 * lockScreenUi.s)
                font.weight: Font.DemiBold
            }
        }

        PropertyAnimation {
            id: launchAnimation
            target: lockScreenRoot
            property: "opacity"
            from: 0
            to: 1
            duration: 500
        }

        Component.onCompleted: launchAnimation.start()
    }

    Component.onCompleted: lockScreenRoot.forceActiveFocus()
}
