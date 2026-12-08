// MOCK of PlasmaExtras.MenuItem (QMenuItem): plain data object.
import QtQuick

QtObject {
    property string text: ""
    property var icon: ""
    property bool separator: false
    property bool section: false
    property bool checkable: false
    property bool checked: false
    property bool enabled: true
    property bool visible: true
    property QtObject action: null

    signal clicked()
    signal toggled(bool checked)
}
