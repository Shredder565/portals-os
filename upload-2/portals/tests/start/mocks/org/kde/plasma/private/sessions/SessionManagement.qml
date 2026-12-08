// MOCK of SessionManagement (plasma-workspace libkworkspace).
import QtQuick
QtObject {
    property bool canLock: true
    property bool canLogout: true
    property bool canSuspend: true
    property bool canReboot: true
    property bool canShutdown: true
    property bool canHibernate: false
    property bool canSwitchUser: true
    property string lastAction: ""
    function lock() { lastAction = "lock"; console.log("[mock] session.lock()"); }
    function requestLogout(mode) { lastAction = "logout"; console.log("[mock] session.requestLogout()"); }
    function suspend() { lastAction = "suspend"; console.log("[mock] session.suspend()"); }
    function requestReboot(mode) { lastAction = "reboot"; console.log("[mock] session.requestReboot()"); }
    function requestShutdown(mode) { lastAction = "shutdown"; console.log("[mock] session.requestShutdown()"); }
}
