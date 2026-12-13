// Portals shell: adapted from org.portals.start/contents/ui/MenuView.qml (keep the two in step).
/*
    Portals Start — popup content (fullRepresentation).

    Kept free of Plasmoid/kicker imports so it can be rendered by the
    offscreen test harness with mock models. All data comes in through
    properties; in production main.qml passes the org.kde.plasma.private.kicker
    models (RootModel, RunnerModel, RecentUsageModel) and SessionManagement.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Effects
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

FocusScope {
    id: startMenu

    //BEGIN public API
    property var rootModel: null          // Kicker.RootModel
    property var runnerModel: null        // Kicker.RunnerModel (mergeResults: true)
    property var recentModel: null        // Kicker.RecentUsageModel (optional)
    property var session: null            // SessionManagement
    property var favoritesModel: rootModel ? rootModel.favoritesModel : null
    property string userName: ""
    property string avatarSource: ""
    // Draw our own rounded background. Off inside Plasma (the dialog frame
    // from the Plasma theme provides it), on in the test harness.
    property bool framed: false
    property int columns: 6

    // "pinned" | "allapps"
    property string page: "pinned"
    readonly property string searchText: searchField.text
    readonly property bool searching: searchText.length > 0

    signal closeRequested()

    function reset() {
        searchField.clear();
        page = "pinned";
        pinnedGrid.positionViewAtBeginning();
        allAppsList.positionViewAtBeginning();
        searchField.forceActiveFocus();
    }

    function setSearchText(text) {
        if (searchField.text !== text) {
            searchField.text = text;
        }
    }

    // Launch row `index` of a kicker model. Like Kickoff: close the popup
    // when the backend asks for it (trigger() returns true).
    function launch(model, index, actionId) {
        if (!model || index < 0) {
            return;
        }
        const close = model.trigger(index, actionId || "", null);
        if (close || !actionId) {
            startMenu.closeRequested();
        }
    }

    function launchCurrentSearchResult() {
        if (!searchModel || searchModel.count < 1) {
            return;
        }
        launch(searchModel, Math.max(0, searchList.currentIndex), "");
    }

    function handleEscape() {
        if (searching) {
            searchField.clear();
        } else if (page !== "pinned") {
            page = "pinned";
        } else {
            startMenu.closeRequested();
        }
        searchField.forceActiveFocus();
    }

    // actionList role is a QVariantList of maps in kicker; tolerate a
    // ListModel-like object too (test mocks).
    function hasAction(list, actionId) {
        if (!list) {
            return false;
        }
        const n = list.length !== undefined ? list.length : (list.count !== undefined ? list.count : 0);
        for (let i = 0; i < n; ++i) {
            const item = list.length !== undefined ? list[i] : list.get(i);
            if (item && item.actionId === actionId) {
                return true;
            }
        }
        return false;
    }

    function tint(c, a) {
        return Qt.rgba(c.r, c.g, c.b, a);
    }
    //END

    readonly property real s: Kirigami.Units.gridUnit / 18
    readonly property int outerMargin: Math.round(32 * s)

    implicitWidth: Math.round(640 * s)
    implicitHeight: Math.round(700 * s)
    Layout.preferredWidth: implicitWidth
    Layout.preferredHeight: implicitHeight
    Layout.minimumWidth: Math.round(520 * s)
    Layout.minimumHeight: Math.round(560 * s)
    Layout.maximumWidth: implicitWidth
    Layout.maximumHeight: implicitHeight

    // Bumped when the root model is rebuilt so modelForRow() is re-queried
    // (same reason Kickoff juggles appsModelRow).
    property int _rootRevision: 0
    Connections {
        target: startMenu.rootModel
        ignoreUnknownSignals: true
        function onModelReset() { startMenu._rootRevision++; }
        function onCountChanged() { startMenu._rootRevision++; }
        function onRefreshed() { startMenu._rootRevision++; }
    }

    // "All Applications" sub-model of RootModel (description KICKER_ALL_MODEL;
    // row 1 when showFavoritesPlaceholder is on, as in Kickoff).
    readonly property var appsModel: {
        startMenu._rootRevision;
        if (!rootModel) {
            return null;
        }
        const n = rootModel.count;
        for (let i = 0; i < n; ++i) {
            const m = rootModel.modelForRow(i);
            if (m && m.description === "KICKER_ALL_MODEL") {
                return m;
            }
        }
        return n > 1 ? rootModel.modelForRow(1) : null;
    }

    // Merged runner results, exactly how Kickoff reads them.
    readonly property var searchModel: runnerModel && runnerModel.count ? runnerModel.modelForRow(0) : null

    Keys.priority: Keys.AfterItem
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape) {
            startMenu.handleEscape();
            event.accepted = true;
            return;
        }
        // Typing anywhere goes to the search field.
        if (!searchField.activeFocus && event.text.length > 0
                && event.text.charCodeAt(0) >= 32 && event.text.charCodeAt(0) !== 127
                && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))) {
            searchField.forceActiveFocus();
            searchField.insert(searchField.cursorPosition, event.text);
            event.accepted = true;
        }
    }

    // ---------------------------------------------------------------- frame
    Rectangle {
        id: frame
        anchors.fill: parent
        visible: startMenu.framed
        radius: Math.round(10 * startMenu.s)
        color: Kirigami.Theme.backgroundColor
        border.width: 1
        border.color: startMenu.tint(Kirigami.Theme.textColor, 0.12)
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // ------------------------------------------------------- search
        PlasmaComponents3.TextField {
            id: searchField
            Layout.fillWidth: true
            Layout.topMargin: Math.round(24 * startMenu.s)
            Layout.leftMargin: startMenu.outerMargin
            Layout.rightMargin: startMenu.outerMargin
            Layout.preferredHeight: Math.round(38 * startMenu.s)
            focus: true

            placeholderText: i18n("Type here to search")
            leftPadding: Math.round(40 * startMenu.s)
            rightPadding: Math.round(12 * startMenu.s)
            verticalAlignment: TextInput.AlignVCenter
            color: Kirigami.Theme.textColor
            placeholderTextColor: startMenu.tint(Kirigami.Theme.textColor, 0.6)
            selectionColor: Kirigami.Theme.highlightColor
            selectedTextColor: Kirigami.Theme.highlightedTextColor
            Accessible.name: placeholderText

            background: Rectangle {
                radius: height / 2
                color: startMenu.tint(Kirigami.Theme.textColor, searchField.activeFocus ? 0.10 : 0.07)
                border.width: 1
                border.color: searchField.activeFocus
                    ? Kirigami.Theme.highlightColor
                    : startMenu.tint(Kirigami.Theme.textColor, 0.14)

                Kirigami.Icon {
                    anchors.left: parent.left
                    anchors.leftMargin: Math.round(14 * startMenu.s)
                    anchors.verticalCenter: parent.verticalCenter
                    width: Math.round(16 * startMenu.s)
                    height: width
                    source: "search"
                    color: Kirigami.Theme.textColor
                    isMask: true
                }
            }

            onTextChanged: {
                if (startMenu.runnerModel) {
                    startMenu.runnerModel.query = text;
                }
                searchList.currentIndex = 0;
            }

            Keys.onEscapePressed: startMenu.handleEscape()
            Keys.onReturnPressed: startMenu.launchCurrentSearchResult()
            Keys.onEnterPressed: startMenu.launchCurrentSearchResult()
            Keys.onDownPressed: event => {
                if (startMenu.searching) {
                    searchList.incrementCurrentIndex();
                } else if (startMenu.page === "pinned") {
                    pinnedGrid.forceActiveFocus();
                } else {
                    allAppsList.forceActiveFocus();
                }
            }
            Keys.onUpPressed: event => {
                if (startMenu.searching) {
                    searchList.decrementCurrentIndex();
                }
            }
        }

        // ------------------------------------------------------- pages
        Item {
            id: pages
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.topMargin: Math.round(20 * startMenu.s)
            Layout.leftMargin: startMenu.outerMargin
            Layout.rightMargin: startMenu.outerMargin
            Layout.bottomMargin: Math.round(12 * startMenu.s)

            // ---- Pinned + Recommended
            ColumnLayout {
                id: pinnedPage
                anchors.fill: parent
                spacing: Math.round(8 * startMenu.s)
                opacity: !startMenu.searching && startMenu.page === "pinned" ? 1 : 0
                visible: opacity > 0
                Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }

                SectionHeader {
                    title: i18n("Pinned")
                    buttonText: i18n("All apps")
                    buttonIcon: "go-next-symbolic"
                    iconAfterText: true
                    onButtonClicked: startMenu.page = "allapps"
                }

                GridView {
                    id: pinnedGrid
                    Layout.fillWidth: true
                    readonly property int rows: Math.max(1, Math.min(3, Math.ceil(count / startMenu.columns)))
                    Layout.preferredHeight: rows * cellHeight
                    cellWidth: Math.floor(width / startMenu.columns)
                    cellHeight: Math.round(88 * startMenu.s)
                    clip: true
                    interactive: contentHeight > height
                    boundsBehavior: Flickable.StopAtBounds
                    keyNavigationEnabled: true
                    activeFocusOnTab: true
                    model: startMenu.favoritesModel
                    currentIndex: -1
                    // drag a pin to reorder (Windows 11)
                    property int dragFrom: -1
                    property int dragTo: -1

                    delegate: AppTile {
                        id: pinTile
                        required property int index
                        required property var model
                        width: pinnedGrid.cellWidth
                        height: pinnedGrid.cellHeight
                        scaleFactor: startMenu.s
                        draggable: startMenu.favoritesModel !== null && startMenu.favoritesModel.moveRow !== undefined
                        dropBefore: pinnedGrid.dragFrom >= 0 && pinnedGrid.dragTo === index && index < pinnedGrid.dragFrom
                        dropAfter: pinnedGrid.dragFrom >= 0 && pinnedGrid.dragTo === index && index > pinnedGrid.dragFrom
                        onDraggingChanged: if (dragging) { pinnedGrid.dragFrom = index; pinnedGrid.dragTo = index; }
                        onDragMoved: (x, y) => {
                            const p = pinTile.mapToItem(pinnedGrid.contentItem, x, y);
                            const t = pinnedGrid.indexAt(p.x, p.y);
                            pinnedGrid.dragTo = t >= 0 ? t : (p.y < 0 ? 0 : pinnedGrid.count - 1);
                        }
                        onDropped: {
                            const from = pinnedGrid.dragFrom, to = pinnedGrid.dragTo;
                            pinnedGrid.dragFrom = -1;
                            pinnedGrid.dragTo = -1;
                            if (from >= 0 && to >= 0 && from !== to)
                                Qt.callLater(() => startMenu.favoritesModel.moveRow(from, to));
                        }
                        label: model.display || ""
                        iconSource: model.decoration || ""
                        focus: GridView.isCurrentItem
                        onActivated: startMenu.launch(startMenu.favoritesModel, index, "")
                        onContextMenuRequested: (x, y) => contextMenu.openFor(this, x, y, startMenu.favoritesModel, index,
                                                                              model.favoriteId || "", model.actionList)
                    }

                    onActiveFocusChanged: if (activeFocus && currentIndex < 0 && count > 0) currentIndex = 0
                    Keys.onUpPressed: event => {
                        if (currentIndex < startMenu.columns) {
                            searchField.forceActiveFocus();
                        } else {
                            moveCurrentIndexUp();
                        }
                    }

                    PlasmaComponents3.Label {
                        anchors.centerIn: parent
                        visible: pinnedGrid.count === 0
                        text: i18n("Right-click an app in All apps to pin it here")
                        color: Kirigami.Theme.textColor
                        opacity: 0.6
                    }
                }

                SectionHeader {
                    Layout.topMargin: Math.round(12 * startMenu.s)
                    visible: startMenu.recentModel !== null
                    title: i18n("Recommended")
                }

                GridView {
                    id: recentGrid
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    visible: startMenu.recentModel !== null
                    cellWidth: Math.floor(width / 2)
                    cellHeight: Math.round(56 * startMenu.s)
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    interactive: contentHeight > height
                    model: startMenu.recentModel
                    currentIndex: -1

                    delegate: AppRow {
                        required property int index
                        required property var model
                        width: recentGrid.cellWidth - Math.round(4 * startMenu.s)
                        height: recentGrid.cellHeight - Math.round(4 * startMenu.s)
                        scaleFactor: startMenu.s
                        iconSize: 32
                        label: model.display || ""
                        subtitle: model.description || ""
                        iconSource: model.decoration || ""
                        onActivated: startMenu.launch(startMenu.recentModel, index, "")
                    }

                    PlasmaComponents3.Label {
                        anchors.centerIn: parent
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        visible: recentGrid.count === 0
                        text: i18n("Your recently opened files and apps will show up here.")
                        color: Kirigami.Theme.textColor
                        opacity: 0.6
                    }
                }
            }

            // ---- All apps
            ColumnLayout {
                id: allAppsPage
                anchors.fill: parent
                spacing: Math.round(8 * startMenu.s)
                opacity: !startMenu.searching && startMenu.page === "allapps" ? 1 : 0
                visible: opacity > 0
                Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }

                SectionHeader {
                    title: i18n("All apps")
                    buttonText: i18n("Back")
                    buttonIcon: "go-previous-symbolic"
                    iconAfterText: false
                    onButtonClicked: startMenu.page = "pinned"
                }

                ListView {
                    id: allAppsList
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    keyNavigationEnabled: true
                    activeFocusOnTab: true
                    currentIndex: -1
                    model: startMenu.page === "allapps" || allAppsPage.visible ? startMenu.appsModel : null
                    reuseItems: true

                    section.property: "group"
                    section.criteria: ViewSection.FirstCharacter
                    section.delegate: Item {
                        required property string section
                        width: ListView.view ? ListView.view.width : 0
                        height: Math.round(36 * startMenu.s)
                        PlasmaComponents3.Label {
                            anchors.left: parent.left
                            anchors.leftMargin: Math.round(12 * startMenu.s)
                            anchors.bottom: parent.bottom
                            anchors.bottomMargin: Math.round(4 * startMenu.s)
                            text: parent.section.toUpperCase()
                            color: Kirigami.Theme.highlightColor
                            font.bold: true
                        }
                    }

                    delegate: AppRow {
                        required property int index
                        required property var model
                        width: allAppsList.width - (allAppsScroll.visible ? allAppsScroll.width : 0)
                        scaleFactor: startMenu.s
                        iconSize: 24
                        label: model.display || ""
                        iconSource: model.decoration || ""
                        focus: ListView.isCurrentItem
                        onActivated: startMenu.launch(startMenu.appsModel, index, "")
                        onContextMenuRequested: (x, y) => contextMenu.openFor(this, x, y, startMenu.appsModel, index,
                                                                              model.favoriteId || "", model.actionList)
                    }

                    onActiveFocusChanged: if (activeFocus && currentIndex < 0 && count > 0) currentIndex = 0
                    Keys.onUpPressed: event => {
                        if (currentIndex <= 0) {
                            searchField.forceActiveFocus();
                        } else {
                            decrementCurrentIndex();
                        }
                    }

                    PlasmaComponents3.ScrollBar.vertical: PlasmaComponents3.ScrollBar {
                        id: allAppsScroll
                    }
                }
            }

            // ---- Search results
            ColumnLayout {
                id: searchPage
                anchors.fill: parent
                spacing: Math.round(8 * startMenu.s)
                opacity: startMenu.searching ? 1 : 0
                visible: opacity > 0
                Behavior on opacity { NumberAnimation { duration: Kirigami.Units.shortDuration } }

                ListView {
                    id: searchList
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    boundsBehavior: Flickable.StopAtBounds
                    keyNavigationEnabled: true
                    highlightFollowsCurrentItem: false
                    model: startMenu.searchModel
                    currentIndex: 0

                    section.property: "group"
                    section.delegate: Item {
                        required property string section
                        width: ListView.view ? ListView.view.width : 0
                        height: Math.round(32 * startMenu.s)
                        PlasmaComponents3.Label {
                            anchors.left: parent.left
                            anchors.leftMargin: Math.round(4 * startMenu.s)
                            anchors.bottom: parent.bottom
                            anchors.bottomMargin: Math.round(4 * startMenu.s)
                            text: parent.section
                            color: Kirigami.Theme.textColor
                            opacity: 0.7
                            font.bold: true
                        }
                    }

                    delegate: AppRow {
                        required property int index
                        required property var model
                        width: searchList.width - (searchScroll.visible ? searchScroll.width : 0)
                        scaleFactor: startMenu.s
                        iconSize: 32
                        current: index === searchList.currentIndex
                        label: model.display || ""
                        subtitle: model.description || ""
                        iconSource: model.decoration || ""
                        onActivated: startMenu.launch(startMenu.searchModel, index, "")
                        onContextMenuRequested: (x, y) => contextMenu.openFor(this, x, y, startMenu.searchModel, index,
                                                                              model.favoriteId || "", model.actionList)
                    }

                    PlasmaComponents3.ScrollBar.vertical: PlasmaComponents3.ScrollBar {
                        id: searchScroll
                    }

                    PlasmaComponents3.Label {
                        anchors.centerIn: parent
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        visible: searchList.count === 0
                        text: i18n("No results for “%1”", startMenu.searchText)
                        color: Kirigami.Theme.textColor
                        opacity: 0.7
                    }
                }
            }
        }

        // ------------------------------------------------------- footer
        Item {
            id: footer
            Layout.fillWidth: true
            Layout.preferredHeight: Math.round(64 * startMenu.s)
            Layout.leftMargin: startMenu.framed ? 1 : 0
            Layout.rightMargin: startMenu.framed ? 1 : 0
            Layout.bottomMargin: startMenu.framed ? 1 : 0
            clip: true

            // Rounded bottom corners only: the rounded top edge is pushed
            // above the clip rect, so the translucent tint never overlaps.
            Rectangle {
                readonly property real r: startMenu.framed ? frame.radius - 1 : 0
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: parent.height + r
                radius: r
                color: startMenu.tint(Kirigami.Theme.textColor, 0.045)
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: startMenu.tint(Kirigami.Theme.textColor, 0.12)
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: Math.round(48 * startMenu.s)
                anchors.rightMargin: Math.round(48 * startMenu.s)
                spacing: Math.round(12 * startMenu.s)

                // user
                Item {
                    id: avatar
                    Layout.preferredWidth: Math.round(32 * startMenu.s)
                    Layout.preferredHeight: Math.round(32 * startMenu.s)

                    Rectangle {
                        id: avatarFallback
                        anchors.fill: parent
                        radius: width / 2
                        color: Kirigami.Theme.highlightColor
                        visible: avatarImage.status !== Image.Ready
                        PlasmaComponents3.Label {
                            anchors.centerIn: parent
                            text: {
                                const parts = String(startMenu.userName).trim().split(/\s+/).filter(p => p.length > 0);
                                if (parts.length === 0) return "?";
                                return (parts[0][0] + (parts.length > 1 ? parts[parts.length - 1][0] : "")).toUpperCase();
                            }
                            color: Kirigami.Theme.highlightedTextColor
                            font.bold: true
                        }
                    }
                    Image {
                        id: avatarImage
                        anchors.fill: parent
                        source: startMenu.avatarSource
                        sourceSize.width: width * 2
                        sourceSize.height: height * 2
                        fillMode: Image.PreserveAspectCrop
                        visible: false
                    }
                    Rectangle {
                        id: avatarMask
                        anchors.fill: parent
                        radius: width / 2
                        visible: false
                        layer.enabled: true
                    }
                    MultiEffect {
                        anchors.fill: parent
                        source: avatarImage
                        maskEnabled: true
                        maskSource: avatarMask
                        visible: avatarImage.status === Image.Ready
                    }
                }
                PlasmaComponents3.Label {
                    Layout.fillWidth: true
                    text: startMenu.userName
                    color: Kirigami.Theme.textColor
                    elide: Text.ElideRight
                }

                // power
                PlasmaComponents3.ToolButton {
                    id: powerButton
                    icon.name: "system-shutdown"
                    icon.width: Math.round(20 * startMenu.s)
                    icon.height: Math.round(20 * startMenu.s)
                    display: PlasmaComponents3.AbstractButton.IconOnly
                    text: i18n("Power")
                    Accessible.name: text
                    down: pressed || powerMenu.visible
                    onClicked: powerMenu.popup(powerButton, powerButton.width - powerMenu.implicitWidth,
                                               -powerMenu.implicitHeight - Math.round(6 * startMenu.s))
                    PlasmaComponents3.ToolTip {
                        text: powerButton.text
                        visible: powerButton.hovered && !powerMenu.visible
                    }
                }
            }
        }
    }

    // ---------------------------------------------------------- menus
    PlasmaComponents3.Menu {
        id: powerMenu

        function run(fn) {
            startMenu.closeRequested();
            if (startMenu.session) {
                fn();
            }
        }

        PlasmaComponents3.MenuItem {
            text: i18n("Lock")
            icon.name: "system-lock-screen"
            enabled: !startMenu.session || startMenu.session.canLock
            onTriggered: powerMenu.run(() => startMenu.session.lock())
        }
        PlasmaComponents3.MenuItem {
            text: i18n("Sign out")
            icon.name: "system-log-out"
            enabled: !startMenu.session || startMenu.session.canLogout
            onTriggered: powerMenu.run(() => startMenu.session.requestLogout())
        }
        PlasmaComponents3.MenuSeparator {}
        PlasmaComponents3.MenuItem {
            text: i18n("Sleep")
            icon.name: "system-suspend"
            enabled: !startMenu.session || startMenu.session.canSuspend
            onTriggered: powerMenu.run(() => startMenu.session.suspend())
        }
        PlasmaComponents3.MenuItem {
            text: i18n("Restart")
            icon.name: "system-reboot"
            enabled: !startMenu.session || startMenu.session.canReboot
            onTriggered: powerMenu.run(() => startMenu.session.requestReboot())
        }
        PlasmaComponents3.MenuItem {
            text: i18n("Shut down")
            icon.name: "system-shutdown"
            enabled: !startMenu.session || startMenu.session.canShutdown
            onTriggered: powerMenu.run(() => startMenu.session.requestShutdown())
        }
    }

    PlasmaComponents3.Menu {
        id: contextMenu

        property var targetModel: null
        property int targetIndex: -1
        property string favoriteId: ""
        property bool isPinned: false
        property bool canPinTaskbar: false

        function openFor(item, x, y, model, index, favoriteId, actionList) {
            targetModel = model;
            targetIndex = index;
            contextMenu.favoriteId = favoriteId;
            isPinned = favoriteId !== "" && startMenu.favoritesModel !== null && startMenu.favoritesModel.isFavorite(favoriteId);
            canPinTaskbar = startMenu.hasAction(actionList, "addToTaskManager");
            popup(item, x, y);
        }

        PlasmaComponents3.MenuItem {
            text: contextMenu.isPinned ? i18n("Unpin from Start") : i18n("Pin to Start")
            icon.name: contextMenu.isPinned ? "window-unpin" : "window-pin"
            enabled: contextMenu.favoriteId !== "" && startMenu.favoritesModel !== null
            onTriggered: {
                if (contextMenu.isPinned) {
                    startMenu.favoritesModel.removeFavorite(contextMenu.favoriteId);
                } else {
                    startMenu.favoritesModel.addFavorite(contextMenu.favoriteId);
                }
            }
        }
        PlasmaComponents3.MenuItem {
            // Provided by kicker's createAddLauncherActionList() only when a
            // task manager in this containment can accept the launcher.
            text: i18n("Pin to taskbar")
            icon.name: "pin"
            visible: contextMenu.canPinTaskbar
            height: visible ? implicitHeight : 0
            onTriggered: contextMenu.targetModel.trigger(contextMenu.targetIndex, "addToTaskManager", null)
        }
    }

    // ---------------------------------------------------------- components
    component SectionHeader: RowLayout {
        id: header
        property string title
        property string buttonText: ""
        property string buttonIcon: ""
        property bool iconAfterText: true
        signal buttonClicked()

        Layout.fillWidth: true
        Layout.preferredHeight: Math.round(32 * startMenu.s)
        Layout.leftMargin: Math.round(16 * startMenu.s)
        Layout.rightMargin: Math.round(16 * startMenu.s)

        PlasmaComponents3.Label {
            text: header.title
            color: Kirigami.Theme.textColor
            font.bold: true
        }
        Item { Layout.fillWidth: true }

        // Pill-shaped "All apps >" / "< Back" button
        Rectangle {
            id: pill
            visible: header.buttonText !== ""
            Layout.preferredHeight: Math.round(26 * startMenu.s)
            Layout.preferredWidth: pillRow.implicitWidth + Math.round(20 * startMenu.s)
            radius: Math.round(5 * startMenu.s)
            color: startMenu.tint(Kirigami.Theme.textColor, pillMouse.pressed ? 0.05 : (pillMouse.containsMouse || pill.activeFocus ? 0.13 : 0.08))
            border.width: pill.activeFocus ? 2 : 1
            border.color: pill.activeFocus ? Kirigami.Theme.highlightColor : startMenu.tint(Kirigami.Theme.textColor, 0.10)
            activeFocusOnTab: true
            Accessible.role: Accessible.Button
            Accessible.name: header.buttonText
            Keys.onReturnPressed: header.buttonClicked()
            Keys.onSpacePressed: header.buttonClicked()

            RowLayout {
                id: pillRow
                anchors.centerIn: parent
                spacing: Math.round(6 * startMenu.s)
                layoutDirection: header.iconAfterText ? Qt.LeftToRight : Qt.RightToLeft
                PlasmaComponents3.Label {
                    text: header.buttonText
                    color: Kirigami.Theme.textColor
                    font.pointSize: Kirigami.Theme.smallFont.pointSize
                }
                Kirigami.Icon {
                    Layout.preferredWidth: Math.round(12 * startMenu.s)
                    Layout.preferredHeight: Math.round(12 * startMenu.s)
                    source: header.buttonIcon
                    color: Kirigami.Theme.textColor
                    isMask: true
                }
            }
            MouseArea {
                id: pillMouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: header.buttonClicked()
            }
        }
    }
}
