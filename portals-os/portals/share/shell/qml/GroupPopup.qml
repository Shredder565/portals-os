// Portals shell: adapted from org.portals.taskbar/contents/ui/GroupPopup.qml (keep the two in step).
/*
    Contents of the group popup: the windows of a grouped task, listed
    through a DelegateModel rooted at the group's parent index (the same
    technique as Plasma 6.3's GroupDialog.qml).

    SPDX-License-Identifier: GPL-2.0-or-later
*/

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQml.Models
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

Item {
    id: popup

    property var tasksModel: null
    property int parentRow: -1
    property int iconSize: Kirigami.Units.iconSizes.smallMedium

    signal done()

    readonly property int rowHeight: Math.max(iconSize, Kirigami.Units.gridUnit) + Kirigami.Units.smallSpacing * 3

    width: Kirigami.Units.gridUnit * 17
    height: column.implicitHeight + Kirigami.Units.smallSpacing * 2
    implicitWidth: width
    implicitHeight: height
    Layout.minimumWidth: width
    Layout.minimumHeight: height
    Layout.maximumWidth: width
    Layout.maximumHeight: height

    ColumnLayout {
        id: column
        anchors.fill: parent
        anchors.margins: Kirigami.Units.smallSpacing
        spacing: Math.round(Kirigami.Units.smallSpacing / 2)

        Repeater {
            model: DelegateModel {
                id: windows
                model: popup.parentRow >= 0 ? popup.tasksModel : null
                rootIndex: popup.tasksModel ? popup.tasksModel.makeModelIndex(Math.max(0, popup.parentRow)) : null

                delegate: Item {
                    id: row

                    required property var model
                    required property int index

                    readonly property bool hovered: rowHover.hovered

                    Layout.fillWidth: true
                    Layout.preferredHeight: popup.rowHeight

                    function childIndex(): var {
                        return popup.tasksModel.makeModelIndex(popup.parentRow, index);
                    }

                    HoverHandler {
                        id: rowHover
                    }

                    TapHandler {
                        acceptedButtons: Qt.LeftButton
                        onTapped: {
                            popup.tasksModel.requestActivate(row.childIndex());
                            popup.done();
                        }
                    }

                    TapHandler {
                        acceptedButtons: Qt.MiddleButton
                        onTapped: popup.tasksModel.requestClose(row.childIndex())
                    }

                    Rectangle {
                        anchors.fill: parent
                        radius: Kirigami.Units.cornerRadius !== undefined ? Kirigami.Units.cornerRadius : 5
                        color: Kirigami.Theme.textColor
                        opacity: row.hovered ? 0.10 : (row.model.IsActive ? 0.06 : 0)
                    }

                    // active window marker, same accent as the taskbar pill
                    Rectangle {
                        visible: row.model.IsActive === true
                        anchors.left: parent.left
                        anchors.verticalCenter: parent.verticalCenter
                        width: 3
                        height: parent.height * 0.45
                        radius: 1.5
                        color: Kirigami.Theme.highlightColor
                    }

                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: Kirigami.Units.smallSpacing * 2
                        anchors.rightMargin: Kirigami.Units.smallSpacing
                        spacing: Kirigami.Units.smallSpacing * 2

                        Kirigami.Icon {
                            Layout.preferredWidth: popup.iconSize
                            Layout.preferredHeight: popup.iconSize
                            source: row.model.decoration
                            fallback: "application-x-executable"
                            opacity: row.model.IsMinimized === true ? 0.6 : 1
                        }

                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            text: row.model.display || ""
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                            opacity: row.model.IsMinimized === true ? 0.7 : 1
                        }

                        PlasmaComponents3.ToolButton {
                            Layout.preferredWidth: popup.rowHeight - Kirigami.Units.smallSpacing * 2
                            Layout.preferredHeight: Layout.preferredWidth
                            visible: row.hovered || row.model.IsActive === true
                            icon.name: "window-close"
                            display: PlasmaComponents3.ToolButton.IconOnly
                            text: i18n("Close window")
                            onClicked: popup.tasksModel.requestClose(row.childIndex())
                        }
                    }
                }
            }
        }
    }
}
