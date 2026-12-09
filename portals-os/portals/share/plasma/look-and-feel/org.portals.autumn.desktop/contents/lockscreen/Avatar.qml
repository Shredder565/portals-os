// Copied from the Portals SDDM theme (share/sddm/themes/portals); keep in sync.
import QtQuick

// Round user picture. Falls back to a pumpkin circle with the user's initial
// when there is no picture (or only SDDM's generic default face).
Item {
    id: avatar
    property string iconSource: ""
    property string label: ""
    property string fontFamily: ""
    property bool ring: true
    property color accent: "#E8731A"

    width: 96
    height: 96

    readonly property bool hasCustomIcon: iconSource !== ""
                                          && !/\/faces\/\.face\.icon$/.test(iconSource)
                                          && !/default\.face\.icon$/.test(iconSource)
    // MultiEffect masking needs a hardware backend; otherwise use a Canvas.
    readonly property bool effectsUsable: GraphicsInfo.api !== GraphicsInfo.Software
                                          && GraphicsInfo.api !== GraphicsInfo.Unknown
    readonly property bool pictureShown: picture.status === Image.Ready
                                         && (maskLoader.status === Loader.Ready || canvasFallback.visible)

    Rectangle {
        anchors.fill: parent
        radius: width / 2
        visible: !avatar.pictureShown
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#F59A45" }
            GradientStop { position: 1.0; color: "#C2560C" }
        }
        Text {
            anchors.centerIn: parent
            text: avatar.label.length > 0 ? avatar.label.charAt(0).toUpperCase() : "?"
            color: "#FFF4E6"
            font.family: avatar.fontFamily
            font.pixelSize: Math.round(avatar.height * 0.44)
            font.weight: Font.DemiBold
        }
    }

    Image {
        id: picture
        anchors.fill: parent
        visible: false
        source: avatar.hasCustomIcon ? avatar.iconSource : ""
        sourceSize.width: Math.ceil(avatar.width * 2)
        sourceSize.height: Math.ceil(avatar.height * 2)
        fillMode: Image.PreserveAspectCrop
        smooth: true
        mipmap: true
        asynchronous: true
    }

    Loader {
        id: maskLoader
        anchors.fill: parent
        active: picture.status === Image.Ready && avatar.effectsUsable
        source: "RoundedImage.qml"
        onLoaded: item.source = picture
    }

    Canvas {
        id: canvasFallback
        anchors.fill: parent
        visible: picture.status === Image.Ready && !avatar.effectsUsable
        antialiasing: true
        property url img: visible ? picture.source : ""
        onImgChanged: {
            if (img == "")
                return
            if (isImageLoaded(img))
                requestPaint()
            else
                loadImage(img)
        }
        onVisibleChanged: if (visible) requestPaint()
        onImageLoaded: requestPaint()
        onWidthChanged: requestPaint()
        onPaint: {
            var ctx = getContext("2d")
            ctx.reset()
            if (img == "" || !isImageLoaded(img))
                return
            ctx.save()
            ctx.beginPath()
            ctx.arc(width / 2, height / 2, width / 2, 0, 2 * Math.PI)
            ctx.closePath()
            ctx.clip()
            // cover-fit the picture into the circle
            var iw = picture.implicitWidth, ih = picture.implicitHeight
            var sc = Math.max(width / Math.max(1, iw), height / Math.max(1, ih))
            ctx.drawImage(img, (width - iw * sc) / 2, (height - ih * sc) / 2, iw * sc, ih * sc)
            ctx.restore()
        }
    }

    Rectangle {
        anchors.fill: parent
        radius: width / 2
        color: "transparent"
        visible: avatar.ring
        border.width: Math.max(1, Math.round(avatar.width / 64))
        border.color: Qt.rgba(0.95, 0.9, 0.84, 0.28)
    }
}
