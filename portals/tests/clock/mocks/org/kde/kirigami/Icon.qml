// MOCK of Kirigami.Icon. Resolves names through the `mockIconPaths`
// context property (filled by render.py: full-colour icons from installed
// themes, and Breeze symbolic names mapped to recoloured Adwaita symbolic
// SVGs so monochrome glyphs read on the dark theme), accepts file:// URLs /
// absolute paths, else draws a lettered placeholder.
import QtQuick

Item {
    id: icon
    property var source: ""
    property var fallback: "unknown"
    property bool active: false
    property bool selected: false
    property bool isMask: false
    property bool roundToIconSize: true
    property color color: "transparent"
    readonly property bool valid: _file !== ""

    implicitWidth: 32
    implicitHeight: 32

    readonly property string _name: source === undefined || source === null ? "" : String(source)
    function _lookup(n) {
        if (n.startsWith("file://") || n.startsWith("qrc:")) return n;
        if (n.startsWith("/")) return "file://" + n;
        if (typeof mockIconPaths !== "undefined") {
            if (mockIconPaths[n]) return "file://" + mockIconPaths[n];
            const plain = n.replace(/-symbolic$/, "");
            if (mockIconPaths[plain]) return "file://" + mockIconPaths[plain];
            if (mockIconPaths[plain + "-symbolic"]) return "file://" + mockIconPaths[plain + "-symbolic"];
        }
        return "";
    }
    readonly property string _file: _name === "" ? "" : _lookup(_name)

    Image {
        id: img
        anchors.fill: parent
        source: icon._file
        sourceSize.width: width * 2
        sourceSize.height: height * 2
        fillMode: Image.PreserveAspectFit
        smooth: true
        visible: status === Image.Ready
    }

    Rectangle {
        anchors.fill: parent
        visible: img.status !== Image.Ready && icon._name !== ""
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
