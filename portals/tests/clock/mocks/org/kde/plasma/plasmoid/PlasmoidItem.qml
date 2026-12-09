// MOCK of PlasmoidItem: shows compactRepresentation in place (the "panel"
// item) and fullRepresentation in an in-window popup above it while
// `expanded`, like Plasma's applet popup (an AppletPopup dialog). The
// full representation is created on first expansion, as in Plasma. Its
// size comes from its Layout.preferred* hints (falling back to implicit
// size); `collapseMarginsHint` removes the dialog padding.
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import org.kde.kirigami as Kirigami

Item {
    id: plasmoidItem

    property Component compactRepresentation: null
    property Component fullRepresentation: null
    property var preferredRepresentation: null
    property bool expanded: false
    property bool hideOnWindowDeactivate: true
    property string toolTipMainText
    property string toolTipSubText
    property int switchWidth: -1
    property int switchHeight: -1
    property Item compactRepresentationItem: null
    property Item fullRepresentationItem: null

    implicitWidth: compactRepresentationItem ? compactRepresentationItem.implicitWidth : 0
    implicitHeight: compactRepresentationItem ? compactRepresentationItem.implicitHeight : 0

    function _hint(item, pref, impl) {
        return pref > 0 ? pref : impl;
    }

    Component.onCompleted: {
        if (compactRepresentation) {
            compactRepresentationItem = compactRepresentation.createObject(plasmoidItem);
            compactRepresentationItem.anchors.fill = plasmoidItem;
        }
    }

    onExpandedChanged: {
        if (expanded && !fullRepresentationItem && fullRepresentation) {
            fullRepresentationItem = fullRepresentation.createObject(popupContent);
        }
        if (expanded) {
            popup.open();
        } else {
            popup.close();
        }
    }

    C.Popup {
        id: popup
        readonly property Item full: plasmoidItem.fullRepresentationItem
        readonly property bool collapse: full && full.collapseMarginsHint === true
        padding: collapse ? 0 : 8
        closePolicy: plasmoidItem.hideOnWindowDeactivate ? (C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutsideParent) : C.Popup.CloseOnEscape
        x: plasmoidItem.width - width
        y: -height - 10
        onClosed: plasmoidItem.expanded = false

        background: Rectangle {
            color: Kirigami.Theme.backgroundColor
            radius: 12
            border.color: Qt.rgba(1, 1, 1, 0.12)
        }
        contentItem: Item {
            id: popupContent
            implicitWidth: popup.full ? plasmoidItem._hint(popup.full, popup.full.Layout.preferredWidth, popup.full.implicitWidth) : 0
            implicitHeight: popup.full ? plasmoidItem._hint(popup.full, popup.full.Layout.preferredHeight, popup.full.implicitHeight) : 0
            Binding {
                target: popup.full
                property: "width"
                value: popupContent.width
                when: popup.full !== null
            }
            Binding {
                target: popup.full
                property: "height"
                value: popupContent.height
                when: popup.full !== null
            }
        }
    }
}
