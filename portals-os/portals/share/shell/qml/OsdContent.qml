// Portals shell: what the volume / brightness display shows (OsdWindow.qml;
// render tests). Context: osd (portals/shell/osd.py).
import QtQuick
import QtQuick.Layouts
import "compat/kirigami" as Kirigami

Item {
    id: root
    objectName: "osdContent"
    readonly property var o: typeof osd !== "undefined" ? osd : null
    readonly property int value: o ? o.value : 0
    readonly property bool muted: o ? o.muted : false
    implicitWidth: Kirigami.Units.gridUnit * 11
    implicitHeight: Kirigami.Units.gridUnit * 2.9

    opacity: o && o.shown ? 1 : 0
    Behavior on opacity { NumberAnimation { duration: 150 } }

    Rectangle {
        id: pill
        anchors.fill: parent
        anchors.margins: 2
        radius: Kirigami.Units.cornerRadius * 2 + 2
        color: Kirigami.Theme.backgroundColor
        border.width: 1
        border.color: Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b, 0.14)

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: Kirigami.Units.largeSpacing * 2
            anchors.rightMargin: Kirigami.Units.largeSpacing * 2
            spacing: Kirigami.Units.largeSpacing + 2

            Kirigami.Icon {
                objectName: "osdIcon"
                Layout.preferredWidth: Kirigami.Units.iconSizes.small + 2
                Layout.preferredHeight: Kirigami.Units.iconSizes.small + 2
                source: root.o ? root.o.icon : ""
                isMask: true
                color: Kirigami.Theme.textColor
            }
            Item {
                Layout.fillWidth: true
                implicitHeight: 4
                Rectangle {
                    anchors.fill: parent
                    radius: 2
                    color: Qt.rgba(Kirigami.Theme.textColor.r, Kirigami.Theme.textColor.g, Kirigami.Theme.textColor.b, 0.25)
                }
                Rectangle {
                    objectName: "osdBar"
                    width: parent.width * Math.max(0, Math.min(100, root.value)) / 100
                    height: parent.height
                    radius: 2
                    color: Kirigami.Theme.highlightColor
                    opacity: root.muted ? 0.4 : 1
                    Behavior on width { NumberAnimation { duration: 90 } }
                }
            }
            Text {
                objectName: "osdValue"
                Layout.preferredWidth: Kirigami.Units.gridUnit * 1.6
                horizontalAlignment: Text.AlignRight
                text: root.value
                color: Kirigami.Theme.textColor
                opacity: root.muted ? 0.5 : 1
                font.pointSize: Kirigami.Theme.defaultFont.pointSize
                font.weight: Font.DemiBold
            }
        }
    }
}
