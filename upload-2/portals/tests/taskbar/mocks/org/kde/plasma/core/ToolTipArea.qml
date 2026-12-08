// MOCK of PlasmaCore.ToolTipArea: same properties/functions; shows an
// in-window popup above (or beside) the item after a short hover delay
// instead of Plasma's separate tooltip window.
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import org.kde.kirigami as Kirigami

Item {
    id: area

    property Item mainItem: null
    property string mainText: ""
    property string subText: ""
    property int textFormat: Text.AutoText
    property var icon: ""
    property var image: ""
    property int location: 4 // BottomEdge
    property bool active: true
    property bool interactive: false
    property int timeout: -1
    readonly property bool containsMouse: _hover.hovered

    function showToolTip() { if (area.active && area.mainText !== "") _tip.open(); }
    function hideToolTip() { _tip.close(); _timer.stop(); }
    function hideImmediately() { hideToolTip(); }

    onActiveChanged: if (!active) hideToolTip()

    HoverHandler {
        id: _hover
        onHoveredChanged: hovered ? _timer.restart() : area.hideToolTip()
    }

    Timer {
        id: _timer
        interval: 300
        onTriggered: area.showToolTip()
    }

    C.Popup {
        id: _tip
        closePolicy: C.Popup.NoAutoClose
        padding: 10
        margins: 4
        x: area.location === 5 ? area.width + 6 : (area.location === 6 ? -width - 6 : Math.round((area.width - width) / 2))
        y: area.location === 3 ? area.height + 6 : (area.location === 5 || area.location === 6 ? Math.round((area.height - height) / 2) : -height - 6)
        background: Rectangle {
            color: "#3A2A1F"
            radius: 8
            border.color: Qt.rgba(1, 1, 1, 0.12)
        }
        contentItem: RowLayout {
            spacing: 10
            Kirigami.Icon {
                Layout.preferredWidth: 32
                Layout.preferredHeight: 32
                Layout.alignment: Qt.AlignTop
                source: area.icon
                visible: area.icon !== "" && area.icon !== undefined && area.icon !== null
            }
            ColumnLayout {
                spacing: 2
                Text {
                    text: area.mainText
                    textFormat: area.textFormat
                    color: Kirigami.Theme.textColor
                    font.bold: true
                    font.pixelSize: 14
                }
                Text {
                    text: area.subText
                    visible: text !== ""
                    textFormat: area.textFormat
                    color: Kirigami.Theme.textColor
                    opacity: 0.8
                    font.pixelSize: 13
                    lineHeight: 1.15
                }
            }
        }
    }
}
