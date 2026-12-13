// Portals sign-in screen (portals-login greeter).
//
// Derived from the Portals SDDM theme (share/sddm/themes/portals/Main.qml):
// same look, same context object names (sddm, userModel, sessionModel,
// keyboard, config), so the two stay easy to compare. Additions: PAM prompts
// (expired password -> new password), messages from the sign-in service,
// a Windows-style power menu with Sleep, and a "larger text" toggle.
// The "sddm" object here is portals.login.greeter.Backend. Only plain QtQuick / QtQuick.Controls are imported here;
// QtQuick.Effects is used optionally through Loaders (BlurredWallpaper.qml,
// RoundedImage.qml), so the theme degrades gracefully without it.
import QtQml
import QtQuick
import QtQuick.Controls.Basic

Rectangle {
    id: root
    width: 1920
    height: 1080
    color: palette_.barkDark

    // ---------------------------------------------------------------- style
    QtObject {
        id: palette_
        readonly property color accent: root.cfg("accent", "#E8731A")
        readonly property color accentHover: Qt.lighter(accent, 1.12)
        readonly property color accentPressed: Qt.darker(accent, 1.12)
        readonly property color bark: "#2B1D14"
        readonly property color barkLight: "#3A281B"
        readonly property color barkDark: "#1E140C"
        readonly property color cream: "#F3E6D6"
        readonly property color muted: "#B79C82"
        readonly property color warn: "#F7B27A"
    }

    property real a11yScale: 1.0
    readonly property real s: Math.max(0.7, Math.min(2.4, Math.min(width / 1920, height / 1080) * a11yScale))
    readonly property string fontFamily: cfg("font", "") !== "" ? cfg("font", "") : Qt.application.font.family
    readonly property bool use24h: String(cfg("clock24h", "true")).toLowerCase() !== "false"

    function cfg(key, fallback) {
        if (typeof config === "undefined" || config === null)
            return fallback
        var v = config[key]
        return (v === undefined || v === null || String(v) === "") ? fallback : String(v)
    }

    // ---------------------------------------------------------------- state
    property bool locked: true
    property bool busy: false
    property string errorText: ""
    property string infoText: ""
    property string promptText: ""   // a PAM question (e.g. "New password:")
    property bool promptEcho: false
    property bool welcome: false
    property int userIndex: (userModel && userModel.lastIndex >= 0) ? userModel.lastIndex : 0
    property int sessionIndex: (sessionModel && sessionModel.lastIndex >= 0) ? sessionModel.lastIndex : 0

    readonly property var currentUser: users.count > userIndex && userIndex >= 0 ? users.objectAt(userIndex) : null
    readonly property string currentUserName: currentUser ? currentUser.name : manualUser.text
    readonly property string currentDisplayName: currentUser
                                                 ? (currentUser.realName !== "" ? currentUser.realName : currentUser.name)
                                                 : ""
    readonly property bool capsLockOn: typeof keyboard !== "undefined" && keyboard !== null && !!keyboard.capsLock

    // Plain data mirror of the models, so values can be read outside delegates.
    Instantiator {
        id: users
        model: userModel
        delegate: QtObject {
            readonly property string name: model.name !== undefined ? model.name : ""
            readonly property string realName: model.realName !== undefined && model.realName !== null ? model.realName : ""
            readonly property string icon: model.icon !== undefined && model.icon !== null ? String(model.icon) : ""
        }
    }
    Instantiator {
        id: sessions
        model: sessionModel
        delegate: QtObject {
            readonly property string name: model.name !== undefined ? model.name : ""
        }
    }

    function unlock() {
        if (!locked)
            return
        locked = false
        focusPassword()
    }

    function lock() {
        if (promptText !== "") {
            promptText = ""
            infoText = ""
            busy = false
            sddm.cancel()
        }
        locked = true
        errorText = ""
        passwordField.text = ""
        lockView.forceActiveFocus()
    }

    function focusPassword() {
        if (users.count === 0 && manualUser.text === "")
            manualUser.forceActiveFocus()
        else
            passwordField.forceActiveFocus()
    }

    function selectUser(i) {
        if (i === userIndex)
            return focusPassword()
        userIndex = i
        errorText = ""
        passwordField.text = ""
        focusPassword()
    }

    function submit() {
        if (busy || welcome)
            return
        if (promptText !== "") {
            errorText = ""
            busy = true
            var answer = passwordField.text
            passwordField.text = ""
            sddm.respond(answer)
            return
        }
        var name = currentUserName
        if (name === "") {
            manualUser.forceActiveFocus()
            return
        }
        errorText = ""
        busy = true
        sddm.login(name, passwordField.text, sessionIndex)
    }

    Connections {
        target: sddm
        function onLoginFailed(message) {
            root.busy = false
            root.promptText = ""
            root.promptEcho = false
            root.infoText = ""
            if (root.locked)    // e.g. cancelled with Escape: stay on the lock view
                return
            root.errorText = message !== "" ? message : qsTr("That password is incorrect. Try again.")
            passwordField.text = ""
            shake.restart()
            root.focusPassword()
        }
        function onLoginSucceeded() {
            root.busy = false
            root.errorText = ""
            root.infoText = ""
            root.promptText = ""
            root.welcome = true
            fadeOut.start()
        }
        function onPromptRequested(text, echo) {
            root.busy = false
            root.promptText = text !== "" ? text : qsTr("Answer")
            root.promptEcho = echo
            passwordField.text = ""
            if (root.locked)
                root.unlock()
            else
                passwordField.forceActiveFocus()
        }
        function onInfoMessage(text, isError) {
            if (isError)
                root.errorText = text
            else
                root.infoText = text
            if (root.locked && isError)
                root.unlock()
        }
    }

    // ----------------------------------------------------------- background
    Rectangle {
        id: fallbackBackground
        anchors.fill: parent
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#4A2E1A" }
            GradientStop { position: 0.45; color: palette_.bark }
            GradientStop { position: 1.0; color: palette_.barkDark }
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

    Image {
        id: wallpaper
        anchors.fill: parent
        source: root.cfg("background", "")
        fillMode: Image.PreserveAspectCrop
        sourceSize.width: root.width
        sourceSize.height: root.height
        asynchronous: false
        cache: false
        visible: status === Image.Ready
    }

    // Real blur (MultiEffect) needs a hardware scene graph backend and the
    // QtQuick.Effects module; with the software backend MultiEffect is a no-op.
    readonly property bool effectsUsable: GraphicsInfo.api !== GraphicsInfo.Software
                                          && GraphicsInfo.api !== GraphicsInfo.Unknown

    Loader {
        id: blurLoader
        anchors.fill: parent
        active: wallpaper.status === Image.Ready && root.effectsUsable
        source: "BlurredWallpaper.qml"
        opacity: root.locked ? 0 : 1
        visible: opacity > 0
        onLoaded: item.source = wallpaper
        Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
    }

    // Cheap fallback blur: decode the wallpaper tiny and let bilinear
    // upscaling soften it. Works with every backend, no extra modules.
    Image {
        id: lowResBlur
        anchors.fill: parent
        source: wallpaper.status === Image.Ready && blurLoader.status !== Loader.Ready ? wallpaper.source : ""
        fillMode: Image.PreserveAspectCrop
        sourceSize.width: 48
        smooth: true
        cache: false
        opacity: root.locked ? 0 : 1
        visible: opacity > 0 && status === Image.Ready
        Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
    }

    // Dim overlay.
    Rectangle {
        anchors.fill: parent
        color: palette_.barkDark
        opacity: root.locked ? 0.0 : 0.45
        Behavior on opacity { NumberAnimation { duration: 450; easing.type: Easing.OutCubic } }
    }

    // ---------------------------------------------------------- lock view
    FocusScope {
        id: lockView
        width: root.width
        height: root.height
        focus: true
        enabled: root.locked
        opacity: root.locked ? 1 : 0
        property real dragOffset: 0
        y: root.locked ? dragOffset : -root.height * 0.35

        Behavior on y {
            enabled: !swipeArea.pressed
            NumberAnimation { duration: 480; easing.type: Easing.OutCubic }
        }
        Behavior on opacity { NumberAnimation { duration: 380; easing.type: Easing.OutCubic } }

        Keys.onPressed: function (event) {
            if (event.key === Qt.Key_CapsLock || event.key === Qt.Key_Shift
                    || event.key === Qt.Key_Control || event.key === Qt.Key_Alt
                    || event.key === Qt.Key_Meta || event.key === Qt.Key_NumLock)
                return
            event.accepted = true
            root.unlock()
        }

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
            anchors.horizontalCenter: parent.horizontalCenter
            y: parent.height * 0.13
            spacing: 2 * root.s

            Text {
                id: clockText
                anchors.horizontalCenter: parent.horizontalCenter
                color: palette_.cream
                font.family: root.fontFamily
                font.pixelSize: Math.round(132 * root.s)
                font.weight: Font.DemiBold
                text: root.use24h ? Qt.formatTime(clock.now, "HH:mm")
                                  : Qt.locale().toString(clock.now, Qt.locale().timeFormat(Locale.ShortFormat))
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                color: palette_.cream
                font.family: root.fontFamily
                font.pixelSize: Math.round(26 * root.s)
                font.weight: Font.Medium
                text: Qt.locale().toString(clock.now, "dddd, MMMM d")
            }
        }

        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 48 * root.s
            spacing: 10 * root.s
            opacity: 0.9

            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "⌃"
                color: palette_.cream
                font.family: root.fontFamily
                font.pixelSize: Math.round(18 * root.s)
                SequentialAnimation on anchors.verticalCenterOffset {
                    loops: Animation.Infinite
                    running: root.locked
                    NumberAnimation { from: 0; to: -4 * root.s; duration: 900; easing.type: Easing.InOutSine }
                    NumberAnimation { from: -4 * root.s; to: 0; duration: 900; easing.type: Easing.InOutSine }
                }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Click, press a key, or swipe up to sign in")
                color: palette_.cream
                font.family: root.fontFamily
                font.pixelSize: Math.round(15 * root.s)
            }
        }

        MouseArea {
            id: swipeArea
            anchors.fill: parent
            property real startY: 0
            onPressed: function (mouse) { startY = mouse.y }
            onPositionChanged: function (mouse) {
                lockView.dragOffset = Math.min(0, mouse.y - startY)
            }
            onReleased: {
                lockView.dragOffset = 0
                root.unlock()
            }
            onCanceled: lockView.dragOffset = 0
            onWheel: function (wheel) { root.unlock() }
        }
    }

    Timer {
        id: clock
        property date now: new Date()
        interval: 1000
        repeat: true
        running: true
        triggeredOnStart: true
        onTriggered: now = new Date()
    }

    // ------------------------------------------------------- sign-in view
    FocusScope {
        id: signInView
        anchors.fill: parent
        enabled: !root.locked
        opacity: root.locked ? 0 : 1
        visible: opacity > 0
        scale: root.locked ? 1.04 : 1.0

        Behavior on opacity { NumberAnimation { duration: 420; easing.type: Easing.OutCubic } }
        Behavior on scale { NumberAnimation { duration: 480; easing.type: Easing.OutCubic } }

        Keys.onEscapePressed: root.lock()

        // Click on empty space returns focus to the password field.
        MouseArea {
            anchors.fill: parent
            onClicked: root.focusPassword()
        }

        Column {
            id: card
            anchors.horizontalCenter: parent.horizontalCenter
            y: parent.height * 0.5 - avatarItem.height - 40 * root.s
            spacing: 0

            Avatar {
                id: avatarItem
                anchors.horizontalCenter: parent.horizontalCenter
                width: 176 * root.s
                height: width
                iconSource: root.currentUser ? root.currentUser.icon : ""
                label: root.currentDisplayName !== "" ? root.currentDisplayName : manualUser.text
                fontFamily: root.fontFamily
            }

            Item { width: 1; height: 20 * root.s }

            Text {
                id: userNameText
                anchors.horizontalCenter: parent.horizontalCenter
                visible: root.currentUser !== null
                text: root.currentDisplayName
                color: palette_.cream
                font.family: root.fontFamily
                font.pixelSize: Math.round(30 * root.s)
                font.weight: Font.DemiBold
            }

            // Shown only when SDDM provides no user list (hidden users).
            Rectangle {
                id: manualUserBox
                anchors.horizontalCenter: parent.horizontalCenter
                visible: root.currentUser === null
                width: 320 * root.s
                height: 40 * root.s
                radius: 6 * root.s
                color: Qt.rgba(0.17, 0.11, 0.08, 0.78)
                border.width: 1
                border.color: manualUser.activeFocus ? palette_.accent : Qt.rgba(0.95, 0.9, 0.84, 0.22)
                TextField {
                    id: manualUser
                    objectName: "userField"
                    anchors.fill: parent
                    anchors.leftMargin: 6 * root.s
                    placeholderText: qsTr("User name")
                    placeholderTextColor: palette_.muted
                    color: palette_.cream
                    selectionColor: palette_.accent
                    selectedTextColor: "#FFFFFF"
                    font.family: root.fontFamily
                    font.pixelSize: Math.round(15 * root.s)
                    verticalAlignment: TextInput.AlignVCenter
                    background: Item {}
                    KeyNavigation.tab: passwordField
                    onAccepted: passwordField.forceActiveFocus()
                }
            }

            Item { width: 1; height: 22 * root.s }

            Rectangle {
                id: passwordBox
                anchors.horizontalCenter: parent.horizontalCenter
                width: 320 * root.s
                height: 40 * root.s
                radius: 6 * root.s
                color: Qt.rgba(0.17, 0.11, 0.08, 0.78)
                border.width: 1
                border.color: Qt.rgba(0.95, 0.9, 0.84, passwordField.activeFocus ? 0.30 : 0.20)
                clip: true
                transform: Translate { id: shakeShift; x: 0 }

                SequentialAnimation {
                    id: shake
                    NumberAnimation { target: shakeShift; property: "x"; to: -10 * root.s; duration: 50 }
                    NumberAnimation { target: shakeShift; property: "x"; to: 10 * root.s; duration: 70 }
                    NumberAnimation { target: shakeShift; property: "x"; to: -6 * root.s; duration: 70 }
                    NumberAnimation { target: shakeShift; property: "x"; to: 4 * root.s; duration: 60 }
                    NumberAnimation { target: shakeShift; property: "x"; to: 0; duration: 50 }
                }

                // Windows-like accent underline when focused.
                Rectangle {
                    anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
                    height: 2 * root.s
                    color: passwordField.activeFocus ? palette_.accent : "transparent"
                }

                TextField {
                    id: passwordField
                    objectName: "passwordField"
                    anchors { left: parent.left; right: revealButton.left; top: parent.top; bottom: parent.bottom }
                    anchors.leftMargin: 6 * root.s
                    focus: true
                    enabled: !root.busy
                    echoMode: revealButton.checked || root.promptEcho ? TextInput.Normal : TextInput.Password
                    passwordCharacter: "•"
                    placeholderText: root.promptText !== "" ? root.promptText : qsTr("Password")
                    placeholderTextColor: palette_.muted
                    color: palette_.cream
                    selectionColor: palette_.accent
                    selectedTextColor: "#FFFFFF"
                    font.family: root.fontFamily
                    font.pixelSize: Math.round(15 * root.s)
                    font.letterSpacing: echoMode === TextInput.Password && text.length > 0 ? 1.5 : 0
                    verticalAlignment: TextInput.AlignVCenter
                    background: Item {}
                    Accessible.name: root.promptText !== "" ? root.promptText : qsTr("Password")
                    onAccepted: root.submit()
                    onTextEdited: root.errorText = ""
                    KeyNavigation.tab: submitButton
                }

                AbstractButton {
                    id: revealButton
                    objectName: "revealButton"
                    anchors { right: submitButton.left; verticalCenter: parent.verticalCenter; rightMargin: 2 * root.s }
                    width: 32 * root.s
                    height: 32 * root.s
                    checkable: true
                    hoverEnabled: true
                    focusPolicy: Qt.NoFocus
                    visible: passwordField.text.length > 0
                    Accessible.name: checked ? qsTr("Hide password") : qsTr("Show password")
                    background: Rectangle {
                        radius: 4 * root.s
                        color: revealButton.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.12) : "transparent"
                    }
                    contentItem: Item {
                        Image {
                            anchors.centerIn: parent
                            width: 18 * root.s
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
                    anchors { right: parent.right; verticalCenter: parent.verticalCenter; rightMargin: 4 * root.s }
                    width: 32 * root.s
                    height: 32 * root.s
                    hoverEnabled: true
                    enabled: !root.busy
                    Accessible.name: qsTr("Sign in")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Sign in")
                    background: Rectangle {
                        radius: 4 * root.s
                        color: submitButton.down ? palette_.accentPressed
                             : submitButton.hovered ? "#F28C38" : palette_.accent
                        opacity: root.busy ? 0.5 : 1
                        border.width: submitButton.visualFocus ? 2 : 0
                        border.color: palette_.cream
                    }
                    contentItem: Item {
                        Image {
                            anchors.centerIn: parent
                            width: 18 * root.s
                            height: width
                            sourceSize.width: width * 2
                            sourceSize.height: height * 2
                            source: "assets/arrow.svg"
                        }
                    }
                    onClicked: root.submit()
                    Keys.onReturnPressed: root.submit()
                    Keys.onEnterPressed: root.submit()
                }
            }

            Item { width: 1; height: 14 * root.s }

            // Status line: error / caps lock / busy. Fixed height to avoid jumps.
            Item {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 420 * root.s
                height: statusColumn.implicitHeight

                Column {
                    id: statusColumn
                    anchors.horizontalCenter: parent.horizontalCenter
                    spacing: 6 * root.s

                    Text {
                        objectName: "errorText"
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: 420 * root.s
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        visible: text !== ""
                        text: root.welcome ? qsTr("Welcome") : root.busy ? qsTr("Signing in…") : root.errorText
                        color: root.busy || root.welcome ? palette_.cream : palette_.warn
                        font.family: root.fontFamily
                        font.pixelSize: Math.round(15 * root.s)
                        font.weight: root.busy ? Font.Normal : Font.Medium
                    }
                    Text {
                        objectName: "infoText"
                        anchors.horizontalCenter: parent.horizontalCenter
                        width: 420 * root.s
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        visible: text !== "" && !root.welcome
                        text: !sddm.connected ? qsTr("Waiting for the sign-in service…") : root.infoText
                        color: palette_.cream
                        font.family: root.fontFamily
                        font.pixelSize: Math.round(14 * root.s)
                    }
                    Text {
                        anchors.horizontalCenter: parent.horizontalCenter
                        visible: root.capsLockOn
                        text: qsTr("Caps Lock is on")
                        color: palette_.muted
                        font.family: root.fontFamily
                        font.pixelSize: Math.round(14 * root.s)
                    }
                }
            }
        }

        // -------------------------------------------- user list (bottom-left)
        Column {
            id: userList
            anchors { left: parent.left; bottom: parent.bottom; leftMargin: 24 * root.s; bottomMargin: 24 * root.s }
            spacing: 4 * root.s
            visible: users.count > 1

            Repeater {
                model: userModel
                delegate: AbstractButton {
                    id: userEntry
                    required property int index
                    required property var model
                    readonly property bool selected: index === root.userIndex
                    readonly property string shownName: (model.realName !== undefined && model.realName !== null && model.realName !== "")
                                                        ? model.realName : model.name
                    width: 260 * root.s
                    height: 56 * root.s
                    hoverEnabled: true
                    focusPolicy: Qt.TabFocus
                    Accessible.name: shownName
                    onClicked: root.selectUser(index)

                    background: Rectangle {
                        radius: 6 * root.s
                        color: userEntry.selected ? Qt.rgba(0.95, 0.9, 0.84, 0.16)
                             : userEntry.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.09) : "transparent"
                        border.width: userEntry.visualFocus ? 2 : 0
                        border.color: palette_.accent
                        Rectangle {
                            visible: userEntry.selected
                            anchors { left: parent.left; verticalCenter: parent.verticalCenter }
                            width: 3 * root.s
                            height: parent.height * 0.4
                            radius: width / 2
                            color: palette_.accent
                        }
                    }
                    contentItem: Row {
                        leftPadding: 12 * root.s
                        spacing: 12 * root.s
                        Avatar {
                            anchors.verticalCenter: parent.verticalCenter
                            width: 36 * root.s
                            height: width
                            iconSource: userEntry.model.icon !== undefined && userEntry.model.icon !== null ? String(userEntry.model.icon) : ""
                            label: userEntry.shownName
                            fontFamily: root.fontFamily
                            ring: false
                        }
                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            width: 190 * root.s
                            elide: Text.ElideRight
                            text: userEntry.shownName
                            color: palette_.cream
                            font.family: root.fontFamily
                            font.pixelSize: Math.round(15 * root.s)
                            font.weight: userEntry.selected ? Font.DemiBold : Font.Normal
                        }
                    }
                }
            }
        }

        // ------------------------------------- session / power (bottom-right)
        Row {
            id: bottomBar
            anchors { right: parent.right; bottom: parent.bottom; rightMargin: 24 * root.s; bottomMargin: 24 * root.s }
            spacing: 6 * root.s

            ComboBox {
                id: sessionBox
                objectName: "sessionBox"
                anchors.verticalCenter: parent.verticalCenter
                visible: sessions.count > 1
                model: sessionModel
                textRole: "name"
                currentIndex: root.sessionIndex
                onActivated: function (i) { root.sessionIndex = i }
                width: Math.max(160 * root.s, Math.min(320 * root.s, implicitContentWidthHint + 80 * root.s))
                height: 40 * root.s
                hoverEnabled: true
                focusPolicy: Qt.TabFocus
                font.family: root.fontFamily
                font.pixelSize: Math.round(14 * root.s)
                Accessible.name: qsTr("Session")

                property real implicitContentWidthHint: sessionMetrics.advanceWidth
                TextMetrics {
                    id: sessionMetrics
                    font: sessionBox.font
                    text: sessionBox.displayText
                }

                background: Rectangle {
                    radius: 6 * root.s
                    color: sessionBox.pressed ? Qt.rgba(0.95, 0.9, 0.84, 0.10)
                         : sessionBox.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.16) : "transparent"
                    border.width: sessionBox.visualFocus ? 2 : 0
                    border.color: palette_.accent
                }
                contentItem: Row {
                    spacing: 8 * root.s
                    leftPadding: 10 * root.s
                    Image {
                        anchors.verticalCenter: parent.verticalCenter
                        source: "assets/session.svg"
                        width: 18 * root.s
                        height: width
                        sourceSize.width: width * 2
                        sourceSize.height: height * 2
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        width: sessionBox.width - 66 * root.s
                        elide: Text.ElideRight
                        text: sessionBox.displayText
                        color: palette_.cream
                        font: sessionBox.font
                    }
                }
                indicator: Text {
                    x: sessionBox.width - width - 10 * root.s
                    anchors.verticalCenter: parent.verticalCenter
                    text: "⌃"
                    rotation: sessionBox.popup.visible ? 0 : 180
                    color: palette_.muted
                    font.pixelSize: Math.round(12 * root.s)
                }
                delegate: ItemDelegate {
                    id: sessionDelegate
                    required property int index
                    required property var model
                    width: sessionBox.popup.width - 8 * root.s
                    height: 36 * root.s
                    highlighted: sessionBox.highlightedIndex === index
                    hoverEnabled: true
                    contentItem: Text {
                        leftPadding: 6 * root.s
                        text: sessionDelegate.model.name
                        color: palette_.cream
                        font: sessionBox.font
                        verticalAlignment: Text.AlignVCenter
                        elide: Text.ElideRight
                    }
                    background: Rectangle {
                        radius: 4 * root.s
                        color: sessionDelegate.highlighted || sessionDelegate.hovered ? Qt.rgba(0.95, 0.9, 0.84, 0.12) : "transparent"
                        Rectangle {
                            visible: sessionBox.currentIndex === sessionDelegate.index
                            anchors { left: parent.left; verticalCenter: parent.verticalCenter }
                            width: 3 * root.s
                            height: parent.height * 0.45
                            radius: width / 2
                            color: palette_.accent
                        }
                    }
                }
                popup: Popup {
                    y: -height - 6 * root.s
                    width: Math.max(sessionBox.width, 240 * root.s)
                    x: sessionBox.width - width
                    padding: 4 * root.s
                    implicitHeight: contentItem.implicitHeight + 2 * padding
                    contentItem: ListView {
                        clip: true
                        implicitHeight: Math.min(contentHeight, 360 * root.s)
                        model: sessionBox.popup.visible ? sessionBox.delegateModel : null
                        currentIndex: sessionBox.highlightedIndex
                    }
                    background: Rectangle {
                        radius: 8 * root.s
                        color: palette_.bark
                        border.width: 1
                        border.color: Qt.rgba(0.95, 0.9, 0.84, 0.16)
                    }
                }
            }

            IconButton {
                id: layoutButton
                objectName: "layoutButton"
                anchors.verticalCenter: parent.verticalCenter
                readonly property var layouts: (typeof keyboard !== "undefined" && keyboard && keyboard.layouts) ? keyboard.layouts : []
                readonly property int current: (typeof keyboard !== "undefined" && keyboard) ? keyboard.currentLayout : 0
                visible: layouts.length > 0
                size: 40 * root.s
                accent: palette_.accent
                fontFamily: root.fontFamily
                label: {
                    if (layouts.length === 0 || current < 0 || current >= layouts.length)
                        return ""
                    var l = layouts[current]
                    var n = l && l.shortName !== undefined ? String(l.shortName) : ""
                    return n !== "" ? n.toUpperCase() : "?"
                }
                tip: {
                    if (layouts.length === 0 || current < 0 || current >= layouts.length)
                        return qsTr("Keyboard layout")
                    var l = layouts[current]
                    return l && l.longName ? String(l.longName) : qsTr("Keyboard layout")
                }
                onClicked: keyboard.currentLayout = (current + 1) % layouts.length
            }

            IconButton {
                id: a11yButton
                objectName: "a11yButton"
                anchors.verticalCenter: parent.verticalCenter
                size: 40 * root.s
                accent: palette_.accent
                iconSource: "assets/accessibility.svg"
                checkable: true
                checked: root.a11yScale > 1.0
                tip: checked ? qsTr("Normal text size") : qsTr("Larger text")
                onClicked: root.a11yScale = root.a11yScale > 1.0 ? 1.0 : 1.3
            }

            IconButton {
                id: powerButton
                objectName: "powerButton"
                anchors.verticalCenter: parent.verticalCenter
                visible: sddm.canPowerOff || sddm.canReboot || sddm.canSuspend
                size: 40 * root.s
                accent: palette_.accent
                iconSource: "assets/power.svg"
                tip: powerMenu.visible ? "" : qsTr("Power")
                Accessible.name: qsTr("Power")
                onClicked: powerMenu.visible ? powerMenu.close() : powerMenu.open()

                Popup {
                    id: powerMenu
                    objectName: "powerMenu"
                    width: 220 * root.s
                    x: powerButton.width - width
                    y: -height - 6 * root.s
                    padding: 4 * root.s
                    modal: false
                    focus: true
                    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
                    background: Rectangle {
                        radius: 8 * root.s
                        color: palette_.bark
                        border.width: 1
                        border.color: Qt.rgba(0.95, 0.9, 0.84, 0.16)
                    }
                    contentItem: Column {
                        spacing: 2 * root.s
                        Repeater {
                            model: [
                                { key: "suspend", name: "sleepItem", label: qsTr("Sleep"), icon: "assets/sleep.svg", shown: sddm.canSuspend },
                                { key: "poweroff", name: "powerOffItem", label: qsTr("Shut down"), icon: "assets/power.svg", shown: sddm.canPowerOff },
                                { key: "reboot", name: "rebootItem", label: qsTr("Restart"), icon: "assets/restart.svg", shown: sddm.canReboot }
                            ]
                            delegate: ItemDelegate {
                                id: powerItem
                                required property var modelData
                                objectName: modelData.name
                                visible: modelData.shown
                                width: powerMenu.width - 2 * powerMenu.padding
                                height: visible ? 38 * root.s : 0
                                hoverEnabled: true
                                Accessible.name: modelData.label
                                contentItem: Row {
                                    spacing: 12 * root.s
                                    leftPadding: 8 * root.s
                                    Image {
                                        anchors.verticalCenter: parent.verticalCenter
                                        source: powerItem.modelData.icon
                                        width: 18 * root.s
                                        height: width
                                        sourceSize.width: width * 2
                                        sourceSize.height: height * 2
                                    }
                                    Text {
                                        anchors.verticalCenter: parent.verticalCenter
                                        text: powerItem.modelData.label
                                        color: palette_.cream
                                        font.family: root.fontFamily
                                        font.pixelSize: Math.round(14 * root.s)
                                    }
                                }
                                background: Rectangle {
                                    radius: 4 * root.s
                                    color: powerItem.hovered || powerItem.visualFocus ? Qt.rgba(0.95, 0.9, 0.84, 0.12) : "transparent"
                                }
                                onClicked: {
                                    powerMenu.close()
                                    sddm.power(powerItem.modelData.key)
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // --------------------------------------------- brand mark (top-left)
    Row {
        anchors { left: parent.left; top: parent.top; leftMargin: 28 * root.s; topMargin: 24 * root.s }
        spacing: 10 * root.s
        opacity: 0.92
        Image {
            anchors.verticalCenter: parent.verticalCenter
            source: "assets/logo.svg"
            width: 28 * root.s
            height: width
            sourceSize.width: width * 2
            sourceSize.height: height * 2
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            text: "Portals"
            color: palette_.cream
            font.family: root.fontFamily
            font.pixelSize: Math.round(16 * root.s)
            font.weight: Font.DemiBold
        }
    }

    // Fade to dark after a successful login, while the session starts.
    Rectangle {
        id: fadeCover
        anchors.fill: parent
        color: palette_.barkDark
        opacity: 0
        visible: opacity > 0
        NumberAnimation on opacity {
            id: fadeOut
            running: false
            to: 1
            duration: 600
            easing.type: Easing.InQuad
        }
    }

    Component.onCompleted: lockView.forceActiveFocus()
}
