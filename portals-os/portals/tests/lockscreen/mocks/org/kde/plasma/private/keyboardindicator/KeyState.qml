// MOCK of KeyState (plasma-workspace applets/keyboardindicator plugin).
import QtQuick
QtObject {
    property int key: 0
    readonly property bool pressed: false
    readonly property bool latched: false
    readonly property bool locked: key === Qt.Key_CapsLock ? mockKeys.capsLock : false
}
