/*
    Right-click menu of a task. A PlasmaExtras.Menu (native QMenu window)
    like Plasma 6.3's ContextMenu.qml, so it is not clipped by the panel.
    Created per click by TaskBar.qml and destroyed when closed.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.extras as PlasmaExtras

PlasmaExtras.Menu {
    id: menu

    property var tasksModel: null
    property var modelIndex: null
    property int location: PlasmaCore.Types.BottomEdge

    property string appName: ""
    property string launcherUrl: ""
    property string launcherUrlWithoutIcon: ""
    property bool pinned: false
    property bool isLauncher: false
    property bool isGroup: false
    property bool canClose: true
    property bool editable: true

    signal menuClosed()

    placement: {
        if (location === PlasmaCore.Types.LeftEdge) {
            return PlasmaExtras.Menu.RightPosedTopAlignedPopup;
        } else if (location === PlasmaCore.Types.TopEdge) {
            return PlasmaExtras.Menu.BottomPosedLeftAlignedPopup;
        } else if (location === PlasmaCore.Types.RightEdge) {
            return PlasmaExtras.Menu.LeftPosedTopAlignedPopup;
        }
        return PlasmaExtras.Menu.TopPosedLeftAlignedPopup;
    }

    onStatusChanged: {
        if (status === PlasmaExtras.Menu.Closed) {
            menuClosed();
            Qt.callLater(menu.destroy);
        }
    }

    PlasmaExtras.MenuItem {
        section: true
        text: menu.appName
        visible: menu.appName !== ""
    }

    PlasmaExtras.MenuItem {
        text: i18n("New window")
        icon: "window-new"
        onClicked: menu.tasksModel.requestNewInstance(menu.modelIndex)
    }

    PlasmaExtras.MenuItem {
        visible: menu.editable && !menu.pinned
        enabled: menu.launcherUrlWithoutIcon !== ""
        text: i18n("Pin to taskbar")
        icon: "window-pin"
        onClicked: menu.tasksModel.requestAddLauncher(menu.launcherUrl)
    }

    PlasmaExtras.MenuItem {
        visible: menu.editable && menu.pinned
        text: i18n("Unpin from taskbar")
        icon: "window-unpin"
        onClicked: menu.tasksModel.requestRemoveLauncher(menu.launcherUrlWithoutIcon)
    }

    PlasmaExtras.MenuItem {
        separator: true
        visible: !menu.isLauncher
    }

    PlasmaExtras.MenuItem {
        visible: !menu.isLauncher
        enabled: menu.canClose
        text: menu.isGroup ? i18n("Close all windows") : i18n("Close window")
        icon: "window-close"
        onClicked: menu.tasksModel.requestClose(menu.modelIndex)
    }
}
