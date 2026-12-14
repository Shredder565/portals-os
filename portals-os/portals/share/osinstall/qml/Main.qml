import QtQuick

// Install Portals. Everything comes from `installer` (portals.osinstall.gui.Installer).
Window {
    id: win
    objectName: "installerWindow"
    title: "Install Portals"
    color: Theme.bg
    visible: true
    minimumWidth: 1024
    minimumHeight: 700
    width: Math.max(minimumWidth, Math.min(1280, Screen.desktopAvailableWidth || 1280))
    height: Math.max(minimumHeight, Math.min(800, Screen.desktopAvailableHeight || 800))

    readonly property int screen: installer.screen

    Binding { target: Theme; property: "s"; value: Math.min(win.width / 1280, win.height / 800) }
    Binding { target: Theme; property: "font"; value: installer.fontFamily }
    Binding { target: Theme; property: "motion"; value: installer.motion }
    Binding { target: Theme; property: "focusVisible"; value: installer.keyboardFocus }

    onClosing: (close) => { if (!installer.canClose()) close.accepted = false }

    function openPicker(kind) { picker.open(kind) }
    function openLog() { logPanel.open() }
    function openOptions() { options.open() }

    // ---------------------------------------------------------- background
    Item {
        anchors.fill: parent
        clip: true
        Image {   // the big pumpkin glow, rising from the bottom
            width: Theme.px(900); height: width
            x: (parent.width - width) / 2
            y: parent.height * 0.58
            source: "image://fx/glow/e8792b4d/1a"
            sourceSize: Qt.size(Math.min(1024, width), Math.min(1024, width))
            smooth: true
        }
        Image {   // a faint warm light top right
            width: Theme.px(640); height: width
            x: parent.width - width + Theme.px(180)
            y: -Theme.px(260)
            source: "image://fx/glow/ffb85c1f"
            sourceSize: Qt.size(Math.min(1024, width), Math.min(1024, width))
            smooth: true
        }
    }

    // ------------------------------------------------------------- top bar
    Item {
        id: topBar
        objectName: "topBar"
        anchors.left: parent.left
        anchors.right: parent.right
        height: Theme.px(72)
        Row {
            anchors.left: parent.left
            anchors.leftMargin: Theme.px(32)
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.px(10)
            Image {
                anchors.verticalCenter: parent.verticalCenter
                width: Theme.px(26); height: width
                source: "icons/logo-small.svg"
                sourceSize: Qt.size(width, height)
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: "Portals"
                color: Theme.text
                font.family: Theme.font
                font.pixelSize: Theme.px(16)
                font.weight: Font.DemiBold
                font.letterSpacing: -0.01 * Theme.px(16)
            }
        }
        Row {
            id: steps
            objectName: "stepBar"
            anchors.centerIn: parent
            spacing: Theme.px(6)
            visible: win.screen >= 1 && win.screen <= 4
            Accessible.role: Accessible.ProgressBar
            Accessible.name: "Setup progress, step " + Math.max(1, win.screen) + " of 5"
            Repeater {
                model: 5
                Rectangle {
                    width: Theme.px(56); height: Math.max(2, Theme.px(4)); radius: height
                    color: index + 1 <= Math.max(1, win.screen) ? Theme.accent : Qt.rgba(1, 0.925, 0.863, 0.14)
                    Behavior on color { ColorAnimation { duration: Theme.dur } }
                }
            }
        }
        Rectangle {
            anchors.right: parent.right
            anchors.rightMargin: Theme.px(32)
            anchors.verticalCenter: parent.verticalCenter
            width: chip.implicitWidth + Theme.px(24)
            height: chip.implicitHeight + Theme.px(12)
            radius: height / 2
            color: "transparent"
            border.width: Math.max(1, Theme.px(1))
            border.color: Qt.rgba(1, 0.902, 0.824, 0.14)
            Text {
                id: chip
                anchors.centerIn: parent
                text: "Early development build · test in a VM"
                color: Theme.chip
                font.family: Theme.font
                font.pixelSize: Theme.px(12)
            }
        }
    }

    // ------------------------------------------------------------- screens
    FocusScope {
        id: stage
        anchors.fill: parent
        anchors.topMargin: Theme.px(72)
        focus: true
        WelcomeScreen { index: 0; current: win.screen }
        RegionScreen { index: 1; current: win.screen }
        DiskScreen { index: 2; current: win.screen }
        AccountScreen { index: 3; current: win.screen }
        ReviewScreen { index: 4; current: win.screen }
        InstallingScreen { index: 5; current: win.screen }
        DoneScreen { index: 6; current: win.screen }
        FailedScreen { index: 7; current: win.screen }
    }

    // ------------------------------------------------------------ overlays
    Picker { id: picker; objectName: "picker" }
    LogPanel { id: logPanel; objectName: "logPanel" }
    OptionsPanel { id: options; objectName: "optionsPanel" }

    Rectangle {
        id: toast
        objectName: "toast"
        property alias text: toastText.text
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Theme.px(32)
        width: toastText.implicitWidth + Theme.px(40)
        height: toastText.implicitHeight + Theme.px(24)
        radius: Theme.px(14)
        color: Theme.panel
        border.width: Math.max(1, Theme.px(1))
        border.color: Theme.line2
        opacity: 0
        visible: opacity > 0
        Behavior on opacity { NumberAnimation { duration: Theme.dur } }
        Text {
            id: toastText
            anchors.centerIn: parent
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(15)
        }
        Timer { id: toastTimer; interval: 3500; onTriggered: toast.opacity = 0 }
        Connections {
            target: installer
            function onToast(msg) { toast.text = msg; toast.opacity = 1; toastTimer.restart() }
            function onChanged() { if (!installer.busy && toast.text.indexOf("being installed") >= 0) toast.opacity = 0 }
        }
    }
}
