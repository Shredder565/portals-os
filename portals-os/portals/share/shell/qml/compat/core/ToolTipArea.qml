// Portals shell stand-in for PlasmaCore.ToolTipArea: same properties and
// functions. The tooltip itself is a small layer surface of its own
// (ToolTipWindow.qml, the taskbar's surface is only as tall as the bar),
// shown by the shell (`shell.showToolTip`) after the usual delay. Like
// Windows 11 it shows the window title(s) (subText) of a running app, else
// its name (mainText).
import QtQuick

Item {
    id: area
    property Item mainItem: null
    property string mainText: ""
    property string subText: ""
    property int textFormat: Text.AutoText
    property var icon: ""
    property var image: ""
    property int location: 4 // BottomEdge
    property bool active: true
    property bool interactive: false
    property int timeout: -1
    readonly property bool containsMouse: _hover.hovered
    property bool _shown: false

    readonly property var _shell: typeof shell !== "undefined" ? shell : null

    function showToolTip() {
        if (!_shell || !active) return;
        const text = subText !== "" ? subText : mainText;
        if (text === "") return;
        _shell.showToolTip(text, area.mapToItem(null, area.width / 2, 0).x,
                           typeof taskbarScreen !== "undefined" ? taskbarScreen : "");
        _shown = true;
    }
    function hideToolTip() {
        _timer.stop();
        if (_shown && _shell) _shell.hideToolTip();
        _shown = false;
    }
    function hideImmediately() { hideToolTip(); }

    onActiveChanged: if (!active) hideToolTip()
    Component.onDestruction: hideToolTip()

    HoverHandler {
        id: _hover
        onHoveredChanged: hovered ? _timer.restart() : area.hideToolTip()
    }
    Timer {
        id: _timer
        interval: 700
        onTriggered: if (_hover.hovered) area.showToolTip()
    }
}
