// MOCK of PlasmaCore.Dialog (a separate window in Plasma): an in-window
// popup that shows `mainItem` next to `visualParent` according to `location`.
import QtQuick
import QtQuick.Controls.Basic as C

C.Popup {
    id: dialog

    enum WindowType { Normal, Dock, DialogWindow, PopupMenu, Tooltip, Notification, OnScreenDisplay, CriticalNotification, AppletPopup }
    enum BackgroundHints { NoBackground = 0, StandardBackground = 1, SolidBackground = 2 }

    property Item mainItem: null
    property Item visualParent: null
    property int location: 4 // BottomEdge
    property int type: 0
    property int flags: 0
    property bool hideOnWindowDeactivate: false
    property bool outputOnly: false
    property int backgroundHints: 1

    padding: 6
    margins: 4
    closePolicy: hideOnWindowDeactivate ? (C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutside) : C.Popup.CloseOnEscape

    onMainItemChanged: if (mainItem) mainItem.parent = _content

    function _place() {
        if (!visualParent || !parent) return;
        const vp = visualParent;
        const pos = () => vp.mapToItem(dialog.parent, 0, 0);
        if (location === 3) { // TopEdge
            x = Qt.binding(() => pos().x + (vp.width - width) / 2);
            y = Qt.binding(() => pos().y + vp.height + 6);
        } else if (location === 5) { // LeftEdge
            x = Qt.binding(() => pos().x + vp.width + 6);
            y = Qt.binding(() => pos().y + (vp.height - height) / 2);
        } else if (location === 6) { // RightEdge
            x = Qt.binding(() => pos().x - width - 6);
            y = Qt.binding(() => pos().y + (vp.height - height) / 2);
        } else {
            x = Qt.binding(() => pos().x + (vp.width - width) / 2);
            y = Qt.binding(() => pos().y - height - 6);
        }
    }
    onAboutToShow: _place()
    onOpened: _place()
    onVisualParentChanged: if (visible) _place()

    background: Rectangle {
        color: "#3A2A1F"
        radius: 10
        border.color: Qt.rgba(1, 1, 1, 0.12)
    }
    contentItem: Item {
        id: _content
        implicitWidth: dialog.mainItem ? dialog.mainItem.width : 0
        implicitHeight: dialog.mainItem ? dialog.mainItem.height : 0
    }
}
