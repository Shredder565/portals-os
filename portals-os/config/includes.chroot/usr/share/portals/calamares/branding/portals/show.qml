import QtQuick 2.0;
import calamares.slideshow 1.0;

Presentation
{
    id: presentation

    Slide {
        Text {
            anchors.centerIn: parent
            text: "Portals runs your Windows apps on Linux.<br/>Each app gets its own capsule, so one app can never break another."
            wrapMode: Text.WordWrap
            width: parent.width * 0.8
            horizontalAlignment: Text.Center
            font.pixelSize: 18
        }
    }

    function onActivate() { }
    function onLeave() { }
}
