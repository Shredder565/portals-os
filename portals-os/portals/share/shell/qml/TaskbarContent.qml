/*
    Portals shell: what the taskbar shows (also loaded on its own by the
    render tests). See TaskbarWindow.qml.

    One taskbar per screen: its context has tasksModel (the windows on that
    screen), taskbarScreen (the screen's name) and taskbarPrimary. The
    system tray (the ^ overflow button and the icons shown in the taskbar)
    is on the primary screen's taskbar only, as on Windows.
*/
import QtQuick
import "compat/kirigami" as Kirigami
import "compat/core" as PlasmaCore

Rectangle {
    id: bar

    // the panel look of the Plasma panel in the widgets' test harness
    color: Qt.rgba(0.17, 0.11, 0.08, 0.92)

    readonly property var shellObj: typeof shell !== "undefined" ? shell : null
    readonly property string popup: shellObj ? shellObj.popup : ""
    // the context property (TaskBar has its own "tasksModel" property)
    readonly property var tasksSource: typeof tasksModel !== "undefined" ? tasksModel : null
    readonly property string screenName: typeof taskbarScreen !== "undefined" ? taskbarScreen : ""
    readonly property bool primary: typeof taskbarPrimary !== "undefined" ? taskbarPrimary : true
    readonly property var trayObj: typeof tray !== "undefined" ? tray : null
    property alias trayOverflowButton: overflowButton
    property alias taskBar: taskBar
    property alias startButton: startButton
    property alias quickSettingsButton: qsButton
    property alias clockButton: clockButton

    Rectangle {
        anchors.top: parent.top
        width: parent.width
        height: 1
        color: Qt.rgba(1, 1, 1, 0.08)
    }

    // ---- Start + tasks, centred
    Row {
        id: middle
        anchors.centerIn: parent
        height: parent.height
        spacing: Math.round(Kirigami.Units.smallSpacing / 2)

        // Start button (org.portals.start compactRepresentation)
        MouseArea {
            id: startButton
            objectName: "startButton"
            width: Math.round(bar.height * 1.04)
            height: bar.height
            hoverEnabled: true
            Accessible.name: i18n("Start")
            Accessible.role: Accessible.Button
            readonly property bool expanded: bar.popup === "start"
            onClicked: if (bar.shellObj) bar.shellObj.togglePopup("start", bar.mapFromItem(startButton, width / 2, 0).x)

            Rectangle {
                anchors.fill: parent
                anchors.margins: Math.max(2, Math.round(parent.height * 0.07))
                radius: Kirigami.Units.cornerRadius
                color: Kirigami.Theme.textColor
                opacity: startButton.expanded ? 0.14 : (startButton.containsMouse ? 0.08 : 0)
                Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }
            }
            Kirigami.Icon {
                anchors.centerIn: parent
                width: Math.round(parent.height * 0.56)
                height: width
                source: typeof startIcon !== "undefined" && startIcon !== "" ? startIcon : "start-here-kde-symbolic"
                fallback: "start-here-kde-symbolic"
                scale: startButton.pressed ? 0.88 : 1
                Behavior on scale { NumberAnimation { duration: Kirigami.Units.shortDuration } }
            }
        }

        TaskBar {
            id: taskBar
            objectName: "taskBar"
            width: implicitWidth
            height: parent.height
            location: PlasmaCore.Types.BottomEdge
            shell: bar.shellObj
            tasksModel: bar.tasksSource
        }
    }

    // which screen was clicked: popups open there (seen first, then passed on)
    MouseArea {
        anchors.fill: parent
        z: 1000
        acceptedButtons: Qt.AllButtons
        onPressed: mouse => {
            if (bar.shellObj) {
                bar.shellObj.setActiveScreen(bar.screenName);
                bar.shellObj.hideToolTip();       // a click: the button does something
            }
            mouse.accepted = false;
        }
        onWheel: wheel => { wheel.accepted = false; }
    }

    // ---- tray: hidden icons (^), shown icons, Quick Settings, clock
    Row {
        id: trayRow
        anchors.right: parent.right
        anchors.rightMargin: Kirigami.Units.smallSpacing
        anchors.verticalCenter: parent.verticalCenter
        height: parent.height - Kirigami.Units.smallSpacing * 2
        spacing: Kirigami.Units.smallSpacing

        MouseArea {
            id: overflowButton
            objectName: "trayOverflowButton"
            visible: bar.primary && bar.trayObj !== null && bar.trayObj.hiddenModel.count > 0
            width: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 4
            height: parent.height
            hoverEnabled: true
            Accessible.name: i18n("Show hidden icons")
            Accessible.role: Accessible.Button
            readonly property bool expanded: bar.popup === "trayoverflow"
            onClicked: if (bar.shellObj) bar.shellObj.togglePopup("trayoverflow",
                                                                    bar.mapFromItem(overflowButton, width / 2, 0).x)
            Rectangle {
                anchors.fill: parent
                anchors.topMargin: Kirigami.Units.smallSpacing
                anchors.bottomMargin: Kirigami.Units.smallSpacing
                radius: Kirigami.Units.cornerRadius + 1
                color: Kirigami.Theme.textColor
                opacity: overflowButton.expanded ? 0.14 : (overflowButton.containsMouse ? 0.08 : 0)
            }
            Kirigami.Icon {
                anchors.centerIn: parent
                width: Kirigami.Units.iconSizes.small
                height: width
                source: "go-up"
                isMask: true
                color: Kirigami.Theme.textColor
                rotation: overflowButton.expanded ? 180 : 0
                Behavior on rotation { NumberAnimation { duration: Kirigami.Units.shortDuration } }
            }
        }

        Repeater {
            model: bar.primary && bar.trayObj ? bar.trayObj.shownModel : null
            TrayIcon {
                height: trayRow.height
                tray: bar.trayObj
                shellObj: bar.shellObj
            }
        }

        PanelButton {
            id: qsButton
            objectName: "quickSettingsButton"
            height: parent.height
            width: implicitWidth
            backend: quickSettings
            expanded: bar.popup === "quicksettings"
            onToggleRequested: if (bar.shellObj && !wasExpanded) bar.shellObj.togglePopup("quicksettings", 0)
                               else if (bar.shellObj) bar.shellObj.closePopup()
        }

        ClockButton {
            id: clockButton
            objectName: "clockButton"
            height: parent.height
            width: implicitWidth
            backend: clockBackend
            expanded: bar.popup === "calendar"
            onToggleRequested: if (bar.shellObj && !wasExpanded) bar.shellObj.togglePopup("calendar", 0)
                               else if (bar.shellObj) bar.shellObj.closePopup()
        }

        // "Show desktop" sliver at the far right, like Windows
        MouseArea {
            objectName: "showDesktop"
            width: Kirigami.Units.smallSpacing * 2
            height: parent.height
            hoverEnabled: true
            onClicked: if (bar.shellObj) bar.shellObj.showDesktop()
            Rectangle {
                anchors.centerIn: parent
                width: 1
                height: parent.height * 0.6
                color: Kirigami.Theme.textColor
                opacity: parent.containsMouse ? 0.5 : 0.18
            }
        }
    }
}
