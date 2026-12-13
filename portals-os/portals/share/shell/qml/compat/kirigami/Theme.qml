// Portals shell stand-in for Kirigami.Theme: the Portals Autumn dark
// ("pumpkin") palette the panel widgets are drawn with. Values match the
// palette of the plasmoid test harness (tests/*/mocks), so the shell looks
// like the Plasma widgets. Overridable at runtime through the shell's
// `shellTheme` context object (see portals/shell/app.py).
pragma Singleton
import QtQuick

QtObject {
    readonly property var _o: typeof shellTheme !== "undefined" ? shellTheme : ({})
    function _c(name, dflt) { return _o[name] !== undefined && _o[name] !== "" ? _o[name] : dflt; }

    property color highlightColor: _c("highlightColor", "#E8731A")
    property color highlightedTextColor: _c("highlightedTextColor", "#FFFFFF")
    property color backgroundColor: _c("backgroundColor", "#2B1D14")
    property color alternateBackgroundColor: _c("alternateBackgroundColor", "#33231A")
    property color textColor: _c("textColor", "#F3E6D6")
    property color disabledTextColor: "#9C8B7C"
    property color hoverColor: "#F8A662"
    property color focusColor: highlightColor
    property color linkColor: "#F59B50"
    property color negativeTextColor: "#E85C52"
    property color neutralTextColor: "#F2B33D"
    property color positiveTextColor: "#96BE5A"
    property font defaultFont: Qt.application.font
    property font smallFont: Qt.font({ family: Qt.application.font.family,
                                       pointSize: Math.max(7, Qt.application.font.pointSize - 1) })
}
