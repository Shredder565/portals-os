// Portals shell stand-in for Kirigami.Icon. Icon names go through the
// "icon" image provider (portals/shell/icons.py: QIcon.fromTheme with
// Portals fallbacks); isMask icons are recoloured to `color` there.
// file:// URLs and absolute paths are shown as they are. If nothing is
// found, a lettered tile (or nothing, for masks) is drawn.
import QtQuick

Item {
    id: icon
    property var source: ""
    property var fallback: ""
    property bool active: false
    property bool selected: false
    property bool isMask: false
    property bool roundToIconSize: true
    property color color: "transparent"
    readonly property bool valid: _found
    // the provider answers 1x1 transparent for unknown names
    readonly property bool _found: img.status === Image.Ready && img.implicitWidth > 1

    implicitWidth: 32
    implicitHeight: 32

    readonly property string _name: source === undefined || source === null ? "" : String(source)
    readonly property string _url: {
        const n = _name;
        if (n === "") return "";
        if (n.startsWith("file:") || n.startsWith("qrc:") || n.startsWith("image:")) return n;
        if (n.startsWith("/")) return "file://" + n;
        let q = "image://icon/" + encodeURIComponent(n);
        const opts = [];
        if (isMask && color.a > 0) opts.push("color=" + encodeURIComponent(color.toString()));
        if (fallback && String(fallback) !== "") opts.push("fallback=" + encodeURIComponent(String(fallback)));
        return opts.length ? q + "?" + opts.join("&") : q;
    }

    Image {
        id: img
        anchors.fill: parent
        source: icon._url
        sourceSize.width: Math.max(16, Math.round(icon.width)) * 2
        sourceSize.height: Math.max(16, Math.round(icon.height)) * 2
        fillMode: Image.PreserveAspectFit
        asynchronous: false
        cache: true
        smooth: true
        visible: icon._found
    }

    Rectangle {
        anchors.fill: parent
        visible: !icon._found && icon._name !== "" && !icon.isMask
        radius: width * 0.22
        color: {
            let h = 0;
            for (let i = 0; i < icon._name.length; ++i) h = (h * 31 + icon._name.charCodeAt(i)) % 360;
            return Qt.hsla(h / 360, 0.45, 0.45, 1);
        }
        Text {
            anchors.centerIn: parent
            text: icon._name.replace(/-symbolic$/, "").replace(/^.*[.\/-]/, "").charAt(0).toUpperCase()
            color: "white"
            font.pixelSize: Math.max(8, Math.round(parent.height * 0.5))
            font.bold: true
        }
    }
}
