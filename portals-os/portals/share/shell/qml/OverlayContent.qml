/*
    Portals shell: contents of the popup layer (see OverlayWindow.qml). Also
    rendered on its own by tests/shell/render.py.
*/
import QtQuick
import QtQuick.Layouts
import "compat/kirigami" as Kirigami
import "compat/components" as PlasmaComponents3

FocusScope {
    id: overlay
    focus: true

    readonly property var shellObj: typeof shell !== "undefined" ? shell : null
    readonly property string popup: shellObj ? shellObj.popup : ""
    readonly property real popupX: shellObj ? shellObj.popupX : width / 2
    readonly property int gap: 12
    // the tasks of the taskbar the popup belongs to (one per screen)
    readonly property var tasksSource: shellObj && shellObj.popupTasks ? shellObj.popupTasks
                                       : (typeof tasksModel !== "undefined" ? tasksModel : null)
    readonly property var trayObj: typeof tray !== "undefined" ? tray : null
    // context properties, read here (inside MenuView the names are its own properties)
    readonly property string ctxUserName: typeof userName !== "undefined" ? userName : ""
    readonly property string ctxAvatar: typeof avatarSource !== "undefined" ? avatarSource : ""

    property alias startMenu: startLoader.item
    property alias quickSettingsView: qsLoader.item
    property alias clockFlyout: clockLoader.item
    property alias taskMenu: taskMenu
    property alias groupPopup: groupCard
    property alias trayOverflow: trayOverflow
    property alias trayMenu: trayMenuSlot

    property bool startUsed: false
    property bool qsUsed: false
    property bool clockUsed: false
    function close() { if (shellObj) shellObj.closePopup(); }
    function tint(c, a) { return Qt.rgba(c.r, c.g, c.b, a); }

    onPopupChanged: {
        if (popup === "start") startUsed = true;
        if (popup === "quicksettings") qsUsed = true;
        if (popup === "calendar") clockUsed = true;
        if (popup === "start" && startLoader.item) startLoader.item.reset();
        if (popup === "calendar" && clockLoader.item) clockLoader.item.reset();
        if (popup !== "quicksettings" && qsLoader.item) qsLoader.item.reset();
        if (typeof quickSettings !== "undefined" && quickSettings) quickSettings.expanded = popup === "quicksettings";
        if (typeof clockBackend !== "undefined" && clockBackend) {
            if (clockBackend.expanded && popup !== "calendar") clockBackend.markAllRead();
            clockBackend.expanded = popup === "calendar";
        }
        forceActiveFocus();
        const item = popup === "start" ? startLoader.item : popup === "quicksettings" ? qsLoader.item
                   : popup === "calendar" ? clockLoader.item : null;
        if (item) item.forceActiveFocus();
    }

    Keys.onEscapePressed: close()

    // clicks outside every popup
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
        onPressed: overlay.close()
    }

    // Popups slide up a little when they open (Windows 11)
    component PopupSlot: Item {
        id: slot
        property bool shown: false
        opacity: shown ? 1 : 0
        visible: opacity > 0
        transform: Translate { y: slot.shown ? 0 : 24; Behavior on y { NumberAnimation { duration: 160; easing.type: Easing.OutCubic } } }
        Behavior on opacity { NumberAnimation { duration: 120 } }
        // swallow clicks inside the popup
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; z: -1 }
    }

    // ---------------------------------------------------------- Start
    PopupSlot {
        id: startSlot
        objectName: "startPopup"
        shown: overlay.popup === "start"
        width: startLoader.item ? startLoader.item.implicitWidth : 640
        height: startLoader.item ? startLoader.item.implicitHeight : 700
        x: Math.round((overlay.width - width) / 2)
        y: overlay.height - height - overlay.gap
        Loader {
            id: startLoader
            anchors.fill: parent
            // created on first open, then kept (opens instantly next time)
            active: overlay.startUsed
            focus: overlay.popup === "start"
            sourceComponent: MenuView {
                focus: true
                framed: true
                rootModel: typeof startRoot !== "undefined" ? startRoot : null
                runnerModel: typeof startRunner !== "undefined" ? startRunner : null
                recentModel: typeof startRecent !== "undefined" ? startRecent : null
                session: typeof startSession !== "undefined" ? startSession : null
                userName: overlay.ctxUserName
                avatarSource: overlay.ctxAvatar
                onCloseRequested: overlay.close()
                Component.onCompleted: reset()
            }
        }
    }

    // ---------------------------------------------------------- Quick Settings
    PopupSlot {
        id: qsSlot
        objectName: "quickSettingsPopup"
        shown: overlay.popup === "quicksettings"
        width: qsLoader.item ? qsLoader.item.implicitWidth : 360
        height: qsLoader.item ? qsLoader.item.implicitHeight : 400
        x: overlay.width - width - overlay.gap
        y: overlay.height - height - overlay.gap
        Loader {
            id: qsLoader
            anchors.fill: parent
            // created on first open, then kept (opens instantly next time)
            active: overlay.qsUsed
            focus: overlay.popup === "quicksettings"
            sourceComponent: QuickSettingsView {
                focus: true
                framed: true
                backend: quickSettings
                Keys.onEscapePressed: event => {
                    if (page !== "main") { page = "main"; } else { overlay.close(); }
                    event.accepted = true;
                }
            }
        }
    }

    // ---------------------------------------------------------- clock flyout
    PopupSlot {
        id: clockSlot
        objectName: "calendarPopup"
        shown: overlay.popup === "calendar"
        width: clockLoader.item ? clockLoader.item.implicitWidth : 360
        height: clockLoader.item ? clockLoader.item.implicitHeight : 600
        x: overlay.width - width - overlay.gap
        y: overlay.height - height - overlay.gap
        Loader {
            id: clockLoader
            anchors.fill: parent
            // created on first open, then kept (opens instantly next time)
            active: overlay.clockUsed
            focus: overlay.popup === "calendar"
            sourceComponent: ClockFlyout {
                focus: true
                framed: true
                backend: clockBackend
            }
        }
    }

    // ---------------------------------------------------------- task menu
    PopupSlot {
        id: taskMenu
        objectName: "taskMenu"
        shown: overlay.popup === "taskmenu"
        readonly property var m: overlay.shellObj ? overlay.shellObj.taskMenu : ({})
        width: Kirigami.Units.gridUnit * 13
        height: menuColumn.implicitHeight + Kirigami.Units.smallSpacing * 2
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX - width / 2)))
        y: overlay.height - height - 8

        function index() { return overlay.tasksSource.makeModelIndex(m.row !== undefined ? m.row : -1); }
        function act(fn) { fn(); overlay.close(); }

        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        ColumnLayout {
            id: menuColumn
            anchors.fill: parent
            anchors.margins: Kirigami.Units.smallSpacing
            spacing: 0
            PlasmaComponents3.Label {
                Layout.fillWidth: true
                Layout.margins: Kirigami.Units.smallSpacing * 2
                visible: text !== ""
                text: taskMenu.m.appName || ""
                font.weight: Font.DemiBold
                opacity: 0.75
                elide: Text.ElideRight
            }
            MenuEntry {
                objectName: "menuNewWindow"
                visible: taskMenu.m.canNewInstance !== false
                text: i18n("New window"); iconName: "window-new"
                onTriggered: taskMenu.act(() => overlay.tasksSource.requestNewInstance(taskMenu.index()))
            }
            MenuEntry {
                objectName: "menuPin"
                visible: !!taskMenu.m.editable && !taskMenu.m.pinned && (taskMenu.m.launcherUrl || "") !== ""
                text: i18n("Pin to taskbar"); iconName: "window-pin"
                onTriggered: taskMenu.act(() => overlay.tasksSource.requestAddLauncher(taskMenu.m.launcherUrl))
            }
            MenuEntry {
                objectName: "menuUnpin"
                visible: !!taskMenu.m.editable && !!taskMenu.m.pinned
                text: i18n("Unpin from taskbar"); iconName: "window-unpin"
                onTriggered: taskMenu.act(() => overlay.tasksSource.requestRemoveLauncher(taskMenu.m.launcherUrl))
            }
            Rectangle {
                Layout.fillWidth: true
                Layout.margins: Kirigami.Units.smallSpacing
                implicitHeight: 1
                visible: !taskMenu.m.isLauncher
                color: overlay.tint(Kirigami.Theme.textColor, 0.12)
            }
            MenuEntry {
                objectName: "menuClose"
                visible: !taskMenu.m.isLauncher
                enabled: taskMenu.m.canClose !== false
                text: taskMenu.m.isGroup ? i18n("Close all windows") : i18n("Close window")
                iconName: "window-close"
                onTriggered: taskMenu.act(() => overlay.tasksSource.requestClose(taskMenu.index()))
            }
        }
    }

    // ---------------------------------------------------------- desktop menu
    PopupSlot {
        id: desktopMenu
        objectName: "desktopMenu"
        shown: overlay.popup === "desktop"
        width: Kirigami.Units.gridUnit * 12
        height: desktopColumn.implicitHeight + Kirigami.Units.smallSpacing * 2
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX)))
        y: Math.max(8, Math.min(overlay.height - height - 8, Math.round(overlay.shellObj ? overlay.shellObj.popupY : 0)))
        function act(cmd) { overlay.shellObj.run(cmd); overlay.close(); }
        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        ColumnLayout {
            id: desktopColumn
            anchors.fill: parent
            anchors.margins: Kirigami.Units.smallSpacing
            spacing: 0
            MenuEntry {
                text: i18n("Personalize"); iconName: "preferences-desktop-wallpaper"
                onTriggered: desktopMenu.act("portals settings appearance")
            }
            MenuEntry {
                text: i18n("Display settings"); iconName: "preferences-desktop-display"
                onTriggered: desktopMenu.act("portals settings display")
            }
            MenuEntry {
                text: i18n("Open Terminal"); iconName: "utilities-terminal"
                onTriggered: desktopMenu.act("portals-terminal")
            }
        }
    }

    // ---------------------------------------------------------- desktop item menu
    PopupSlot {
        id: desktopItemMenu
        objectName: "desktopItemMenu"
        shown: overlay.popup === "desktopitem"
        readonly property var item: overlay.shellObj ? overlay.shellObj.desktopItem : ({})
        width: Kirigami.Units.gridUnit * 12
        height: itemColumn.implicitHeight + Kirigami.Units.smallSpacing * 2
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX)))
        y: Math.max(8, Math.min(overlay.height - height - 8, Math.round(overlay.shellObj ? overlay.shellObj.popupY : 0)))
        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        ColumnLayout {
            id: itemColumn
            anchors.fill: parent
            anchors.margins: Kirigami.Units.smallSpacing
            spacing: 0
            MenuEntry {
                objectName: "desktopItemOpen"
                text: i18n("Open"); iconName: "document-open"
                onTriggered: { overlay.shellObj.openPath(desktopItemMenu.item.path); overlay.close(); }
            }
            MenuEntry {
                objectName: "desktopItemDelete"
                text: i18n("Delete"); iconName: "edit-delete"
                onTriggered: { overlay.shellObj.trashPath(desktopItemMenu.item.path); overlay.close(); }
            }
        }
    }

    // ---------------------------------------------------------- tray: hidden icons (^)
    PopupSlot {
        id: trayOverflow
        objectName: "trayOverflow"
        shown: overlay.popup === "trayoverflow"
        width: overflowGrid.columnsShown * (Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 6)
               + Kirigami.Units.smallSpacing * 4
        height: overflowGrid.rowsShown * (Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 6)
                + Kirigami.Units.smallSpacing * 4
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX - width / 2)))
        y: overlay.height - height - overlay.gap
        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        Grid {
            id: overflowGrid
            readonly property int count: overflowRepeater.count
            readonly property int columnsShown: Math.max(1, Math.min(5, count))
            readonly property int rowsShown: Math.max(1, Math.ceil(count / columnsShown))
            anchors.centerIn: parent
            columns: columnsShown
            spacing: Kirigami.Units.smallSpacing * 2
            Repeater {
                id: overflowRepeater
                model: overlay.trayObj ? overlay.trayObj.hiddenModel : null
                TrayIcon {
                    width: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 4
                    tray: overlay.trayObj
                    shellObj: overlay.shellObj
                    inFlyout: true
                }
            }
        }
    }

    // ---------------------------------------------------------- tray: an app's menu
    PopupSlot {
        id: trayMenuSlot
        objectName: "trayMenu"
        shown: overlay.popup === "traymenu"
        readonly property var menu: overlay.trayObj ? overlay.trayObj.menu : null
        readonly property string key: menu ? menu.itemKey : ""
        width: Kirigami.Units.gridUnit * 14
        height: trayColumn.implicitHeight + Kirigami.Units.smallSpacing * 2
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX - width / 2)))
        y: overlay.height - height - 8
        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        ColumnLayout {
            id: trayColumn
            anchors.fill: parent
            anchors.margins: Kirigami.Units.smallSpacing
            spacing: 0
            MenuEntry {
                objectName: "trayMenuBack"
                visible: trayMenuSlot.menu !== null && trayMenuSlot.menu.canGoBack
                text: trayMenuSlot.menu ? trayMenuSlot.menu.title : ""
                iconName: "go-previous"
                onTriggered: trayMenuSlot.menu.back()
            }
            PlasmaComponents3.Label {
                Layout.fillWidth: true
                Layout.margins: Kirigami.Units.smallSpacing * 2
                visible: trayMenuSlot.menu !== null && trayMenuSlot.menu.busy && trayMenuRepeater.count === 0
                text: i18n("Loading…")
                opacity: 0.6
            }
            Repeater {
                id: trayMenuRepeater
                model: trayMenuSlot.menu ? trayMenuSlot.menu.items : []
                delegate: Item {
                    id: row
                    required property var modelData
                    Layout.fillWidth: true
                    implicitHeight: modelData.separator ? Kirigami.Units.smallSpacing * 2 + 1 : entryItem.implicitHeight
                    Rectangle {
                        visible: row.modelData.separator
                        anchors.centerIn: parent
                        width: parent.width - Kirigami.Units.smallSpacing * 2
                        height: 1
                        color: overlay.tint(Kirigami.Theme.textColor, 0.12)
                    }
                    MenuEntry {
                        id: entryItem
                        objectName: "trayMenuEntry"
                        visible: !row.modelData.separator
                        width: parent.width
                        enabled: row.modelData.enabled
                        text: row.modelData.label
                        iconName: row.modelData.toggleType !== "" ? (row.modelData.checked ? "checkmark" : "")
                                                                   : row.modelData.iconName
                        submenu: row.modelData.hasSubmenu
                        onTriggered: {
                            trayMenuSlot.menu.trigger(row.modelData.id);
                            if (!row.modelData.hasSubmenu) overlay.close();
                        }
                    }
                }
            }
            Rectangle {
                Layout.fillWidth: true
                Layout.margins: Kirigami.Units.smallSpacing
                implicitHeight: 1
                visible: trayMenuRepeater.count > 0 && !(trayMenuSlot.menu && trayMenuSlot.menu.canGoBack)
                color: overlay.tint(Kirigami.Theme.textColor, 0.12)
            }
            MenuEntry {
                id: trayPin
                objectName: "trayMenuPin"
                visible: trayMenuSlot.key !== "" && !(trayMenuSlot.menu && trayMenuSlot.menu.canGoBack)
                readonly property bool isShown: overlay.trayObj !== null && trayMenuSlot.shown
                                                && overlay.trayObj.isShown(trayMenuSlot.key)
                text: isShown ? i18n("Hide from taskbar") : i18n("Show in taskbar")
                iconName: isShown ? "window-unpin" : "window-pin"
                onTriggered: { overlay.trayObj.setShown(trayMenuSlot.key, !isShown); overlay.close(); }
            }
        }
    }

    component MenuEntry: Rectangle {
        id: entry
        property string text
        property string iconName
        property bool submenu: false
        signal triggered()
        Layout.fillWidth: true
        implicitHeight: Kirigami.Units.gridUnit * 1.9
        radius: Kirigami.Units.cornerRadius
        color: entryMouse.containsMouse && enabled ? overlay.tint(Kirigami.Theme.textColor, 0.10) : "transparent"
        opacity: enabled ? 1 : 0.5
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: Kirigami.Units.smallSpacing * 2
            anchors.rightMargin: Kirigami.Units.smallSpacing * 2
            spacing: Kirigami.Units.smallSpacing * 2
            Kirigami.Icon {
                Layout.preferredWidth: Kirigami.Units.iconSizes.small
                Layout.preferredHeight: Kirigami.Units.iconSizes.small
                source: entry.iconName
                isMask: true
                color: Kirigami.Theme.textColor
            }
            PlasmaComponents3.Label { Layout.fillWidth: true; text: entry.text; elide: Text.ElideRight }
            Kirigami.Icon {
                visible: entry.submenu
                Layout.preferredWidth: Kirigami.Units.iconSizes.small
                Layout.preferredHeight: Kirigami.Units.iconSizes.small
                source: "go-next"
                isMask: true
                color: Kirigami.Theme.textColor
            }
        }
        MouseArea {
            id: entryMouse
            anchors.fill: parent
            hoverEnabled: true
            onClicked: if (entry.enabled) entry.triggered()
        }
    }

    // ---------------------------------------------------------- group popup
    PopupSlot {
        id: groupCard
        objectName: "groupPopup"
        shown: overlay.popup === "group"
        width: groupView.width
        height: groupView.height
        x: Math.max(8, Math.min(overlay.width - width - 8, Math.round(overlay.popupX - width / 2)))
        y: overlay.height - height - 8
        Rectangle {
            anchors.fill: parent
            radius: Kirigami.Units.cornerRadius * 2
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: overlay.tint(Kirigami.Theme.textColor, 0.12)
        }
        GroupPopup {
            id: groupView
            tasksModel: overlay.tasksSource
            parentRow: overlay.shellObj ? overlay.shellObj.groupRow : -1
            onDone: overlay.close()
        }
    }
}
