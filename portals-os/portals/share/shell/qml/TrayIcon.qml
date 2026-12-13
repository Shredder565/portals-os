/*
    Portals shell: one system tray icon (StatusNotifierItem, portals/shell/tray.py),
    in the taskbar or in the hidden-icons flyout. Left click activates, middle
    click is the secondary action, right click opens the app's menu (in the
    popup layer), the wheel scrolls; hovering shows the tooltip.
*/
import QtQuick
import "compat/kirigami" as Kirigami

MouseArea {
    id: icon
    objectName: "trayIcon"

    required property string key
    required property var model
    property var tray: null
    property var shellObj: null
    property bool inFlyout: false

    readonly property string toolTip: model.toolTip || ""
    width: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 4
    height: width
    hoverEnabled: true
    acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
    Accessible.name: model.title || ""
    Accessible.role: Accessible.Button

    function centerX(): real { return icon.mapToItem(null, width / 2, 0).x; }

    onClicked: mouse => {
        if (!tray) return;
        tipTimer.stop();
        if (shellObj) {
            shellObj.hideToolTip();
            shellObj.setPopupAnchor(centerX());
        }
        if (mouse.button === Qt.RightButton) {
            tray.contextMenu(key);
        } else if (mouse.button === Qt.MiddleButton) {
            tray.secondaryActivate(key);
        } else {
            tray.activate(key);
            if (inFlyout && shellObj && shellObj.popup === "trayoverflow") shellObj.closePopup();
        }
    }
    onWheel: wheel => {
        if (tray) tray.scroll(key, wheel.angleDelta.y !== 0 ? wheel.angleDelta.y : wheel.angleDelta.x,
                              wheel.angleDelta.y === 0);
    }
    onContainsMouseChanged: {
        if (containsMouse && !inFlyout) {
            tipTimer.restart();
        } else {
            tipTimer.stop();
            if (shellObj) shellObj.hideToolTip();
        }
    }
    Timer {
        id: tipTimer
        interval: Kirigami.Units.toolTipDelay
        onTriggered: if (icon.shellObj && icon.containsMouse)
            icon.shellObj.showToolTip(icon.toolTip, icon.centerX(),
                                      typeof taskbarScreen !== "undefined" ? taskbarScreen : "")
    }

    Rectangle {
        anchors.fill: parent
        anchors.topMargin: icon.inFlyout ? 0 : Kirigami.Units.smallSpacing
        anchors.bottomMargin: icon.inFlyout ? 0 : Kirigami.Units.smallSpacing
        radius: Kirigami.Units.cornerRadius + 1
        color: Kirigami.Theme.textColor
        opacity: icon.pressed ? 0.05 : (icon.containsMouse ? 0.08 : 0)
    }
    Kirigami.Icon {
        anchors.centerIn: parent
        width: Kirigami.Units.iconSizes.small + 2
        height: width
        source: icon.model.icon || "application-x-executable"
        active: icon.containsMouse
    }
    // needs attention: a small dot, like a badge
    Rectangle {
        visible: icon.model.status === "NeedsAttention"
        width: 6
        height: 6
        radius: 3
        color: Kirigami.Theme.highlightColor
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Kirigami.Units.smallSpacing + 2
    }
}
