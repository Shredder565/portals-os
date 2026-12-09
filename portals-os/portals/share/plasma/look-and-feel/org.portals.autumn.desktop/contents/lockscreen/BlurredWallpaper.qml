// Copied from the Portals SDDM theme (share/sddm/themes/portals); keep in sync.
// Loaded through a Loader (LockScreenUi.qml) so the lock screen still works when the
// QtQuick.Effects module (Qt >= 6.5, package qml6-module-qtquick-effects) is
// not installed: the Loader simply fails and a plain dim overlay is used.
import QtQuick
import QtQuick.Effects

MultiEffect {
    autoPaddingEnabled: false
    blurEnabled: true
    blur: 1.0
    blurMax: 64
    blurMultiplier: 0.6
    saturation: -0.15
    brightness: -0.08
}
