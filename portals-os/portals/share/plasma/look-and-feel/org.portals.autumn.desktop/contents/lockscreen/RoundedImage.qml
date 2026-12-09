// Copied from the Portals SDDM theme (share/sddm/themes/portals); keep in sync.
// Circular mask for avatar pictures. Loaded through a Loader (see Avatar.qml)
// so a missing QtQuick.Effects module only disables the picture, not the theme.
import QtQuick
import QtQuick.Effects

Item {
    id: rounded
    property alias source: effect.source

    MultiEffect {
        id: effect
        anchors.fill: parent
        maskEnabled: true
        maskSource: mask
        maskThresholdMin: 0.5
        maskSpreadAtMin: 1.0
    }

    Item {
        id: mask
        width: rounded.width
        height: rounded.height
        layer.enabled: true
        layer.smooth: true
        visible: false
        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: "black"
        }
    }
}
