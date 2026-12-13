/*
    Portals shell: the clock widget's backend without Plasma. The time is a
    plain Timer (aligned to the minute; every second while the flyout is
    open); notifications and Do not disturb come from the shell's own
    notification server (portals/shell/notifications.py, context property
    `notifications`). Same API as org.portals.clock/contents/ui/ClockBackend.qml.
*/
import QtQuick

Item {
    id: backend

    property bool showSeconds: false
    property bool expanded: false
    property var source: typeof notifications !== "undefined" ? notifications : null
    // tests set a fixed time
    property var fixedDateTime: null

    property date currentDateTime: fixedDateTime ? fixedDateTime : new Date()

    Timer {
        id: tick
        running: !backend.fixedDateTime
        repeat: true
        interval: backend.showSeconds || backend.expanded ? 1000 : Math.max(1000, 60000 - (new Date().getSeconds() * 1000))
        onTriggered: {
            backend.currentDateTime = new Date();
            interval = backend.showSeconds || backend.expanded ? 1000 : 60000 - (new Date().getSeconds() * 1000);
        }
    }
    onExpandedChanged: if (!fixedDateTime) currentDateTime = new Date()

    readonly property var historyModel: source ? source.historyModel : null
    readonly property bool serverValid: source ? source.serverValid : false
    readonly property int count: source ? source.count : 0
    readonly property int unreadCount: source ? source.unreadCount : 0
    readonly property bool dndOn: source ? source.dndOn : false

    function clearAll(): void { if (source) source.clearAll(); }
    function closeNotification(row: int): void { if (source) source.closeNotification(row); }
    function activateNotification(row: int): void { if (source) source.activateNotification(row); }
    function markAllRead(): void { if (source) source.markAllRead(); }
    function setDnd(enable: bool): void { if (source) source.setDnd(enable); }
}
