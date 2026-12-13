// MOCK of KeyboardLayoutSwitcher (plasma-workspace components/workspace).
import QtQuick
MouseArea {
    property alias keyboardLayout: keyboardLayout
    readonly property bool hasMultipleKeyboardLayouts: keyboardLayout.layoutsList.length > 1
    readonly property var layoutNames: keyboardLayout.layoutsList.length ? keyboardLayout.layoutsList[keyboardLayout.layout]
                                                                         : { shortName: "", displayName: "", longName: "" }
    QtObject {
        id: keyboardLayout
        property int layout: 0
        property var layoutsList: mockKeys.layouts
        function switchToNextLayout() { layout = (layout + 1) % layoutsList.length; }
        function switchToPreviousLayout() { layout = (layout + layoutsList.length - 1) % layoutsList.length; }
    }
}
