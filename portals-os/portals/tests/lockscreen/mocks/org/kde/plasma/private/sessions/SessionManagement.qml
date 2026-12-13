// MOCK of SessionManagement (plasma-workspace libkworkspace), backed by the
// Python `mockSession` context object so the harness can flip canSwitchUser.
import QtQuick
QtObject {
    readonly property bool canSwitchUser: mockSession.canSwitchUser
    readonly property bool canLock: true
    signal aboutToSuspend()
    function switchUser() { mockSession.record("switchUser"); }
    function lock() { mockSession.record("lock"); }
}
