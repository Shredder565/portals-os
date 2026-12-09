/*
    Portals lock screen - entry point loaded by kscreenlocker_greet
    ("lockscreenmainscript" = lockscreen/LockScreen.qml).

    Mirrors the root item of the upstream Breeze lock screen
    (plasma-desktop Plasma/6.3 desktoppackage/contents/lockscreen/LockScreen.qml):
    the properties/signals below are looked up by name by kscreenlocker.

    Context properties provided by the greeter (kscreenlocker greeterapp.cpp):
      authenticator            PamAuthenticators (respond(), startAuthenticating(), succeeded, failed, ...)
      kscreenlocker_userName   full name (or login name)
      kscreenlocker_userImage  path of the face icon ("" if none)
      config                   KConfigPropertyMap built from lockscreen/config.xml
      wallpaper                the configured lock-screen wallpaper (WallpaperItem), already
                               parented to this root item with z = -1000
      i18nd(), ...             KLocalizedQmlContext

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick

Item {
    id: root
    property bool debug: false
    property string notification
    signal clearPassword()
    signal notificationRepeated()

    // These are magical properties that kscreenlocker looks for
    property bool viewVisible: false
    property bool suspendToRamSupported: false
    property bool suspendToDiskSupported: false

    // These are magical signals that kscreenlocker looks for
    signal suspendToDisk()
    signal suspendToRam()

    // Portals: image used when the greeter provides no `wallpaper` item.
    property url fallbackWallpaper: "file:///usr/share/wallpapers/PortalsAutumn/contents/images_dark/3840x2160.png"

    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    implicitWidth: 800
    implicitHeight: 600

    LockScreenUi {
        anchors.fill: parent
        lockRoot: root
    }
}
