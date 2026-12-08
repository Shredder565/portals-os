// MOCK of Kirigami.Icon. Resolves names through the `mockIconPaths`
// context property (filled by render.py from installed icon themes),
// accepts file:// URLs / absolute paths, else draws a lettered placeholder.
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
    readonly property bool valid: true

    implicitWidth: 32
    implicitHeight: 32

    readonly property string _name: source === undefined || source === null ? "" : String(source)
    readonly property string _file: {
        if (isMask) return ""; // symbolic icons: drawn as glyphs below
        if (_name.startsWith("file://") || _name.startsWith("qrc:")) return _name;
        if (_name.startsWith("/")) return "file://" + _name;
        if (typeof mockIconPaths !== "undefined" && mockIconPaths[_name]) return "file://" + mockIconPaths[_name];
        return "";
    }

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

    // Monochrome (isMask) icons that are not in the local themes: draw a
    // simple glyph in `color`, the way a symbolic Breeze icon would look.
    readonly property string _glyph: _name.indexOf("next") >= 0 ? "›"
        : _name.indexOf("previous") >= 0 ? "‹" : ""
    Text {
        anchors.centerIn: parent
        visible: icon.isMask && img.status !== Image.Ready && icon._glyph !== ""
        text: icon._glyph
        color: icon.color
        font.pixelSize: Math.max(8, Math.round(parent.height * 1.4))
    }
    Item {
        anchors.fill: parent
        visible: icon.isMask && img.status !== Image.Ready && icon._name.indexOf("search") >= 0
        Rectangle {
            x: parent.width * 0.05; y: parent.height * 0.05
            width: parent.width * 0.62; height: width; radius: width / 2
            color: "transparent"; border.width: Math.max(1, parent.width / 9); border.color: icon.color
        }
        Rectangle {
            x: parent.width * 0.62; y: parent.height * 0.58
            width: parent.width * 0.4; height: Math.max(1, parent.width / 8); radius: height / 2
            rotation: 45; transformOrigin: Item.Left; color: icon.color
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: img.status !== Image.Ready && !icon.isMask
        radius: width * 0.22
        color: {
            let h = 0;
            for (let i = 0; i < icon._name.length; ++i) h = (h * 31 + icon._name.charCodeAt(i)) % 360;
            return Qt.hsla(h / 360, 0.45, 0.45, 1);
        }
        Text {
            anchors.centerIn: parent
            text: icon._name.replace(/^.*[.\/-]/, "").charAt(0).toUpperCase()
            color: "white"
            font.pixelSize: Math.max(8, Math.round(parent.height * 0.5))
            font.bold: true
        }
    }
}
