/*
    Portals shell: notification toasts, bottom-right above the taskbar
    (Windows 11). A layer surface on the overlay layer that takes no
    keyboard focus; only as big as the toasts, so the rest of the screen
    stays clickable. Rows come from notifications.popups (newest first).
*/
import QtQuick
import QtQuick.Window
import "compat/kirigami" as Kirigami

Window {
    id: win
    objectName: "toastWindow"
    visible: false
    flags: Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus
    color: "transparent"
    title: "Portals notifications"
    width: toasts.implicitWidth
    height: Math.max(1, toasts.implicitHeight)

    property alias content: toasts

    ToastStack {
        id: toasts
        anchors.fill: parent
    }
}
