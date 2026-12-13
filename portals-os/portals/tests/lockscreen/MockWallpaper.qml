// Stand-in for the WallpaperItem kscreenlocker_greet creates from the configured
// lock-screen wallpaper plugin (org.kde.image) and exposes as `wallpaper`.
import QtQuick
Item {
    property url image
    Image {
        anchors.fill: parent
        source: parent.image
        fillMode: Image.PreserveAspectCrop
        sourceSize.width: 1920
        sourceSize.height: 1080
    }
}
