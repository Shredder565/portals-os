// Portals shell: adapted from org.portals.quicksettings/contents/ui/SliderRow.qml (keep the two in step).
/*
    Icon + slider + value row (volume, brightness). The icon is a button
    when `iconClickable` (mute), a chevron on the right when `hasDetails`.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls as QQC2
import "compat/components" as PlasmaComponents3
import "compat/kirigami" as Kirigami

RowLayout {
    id: row

    property string iconName
    property string iconToolTip
    property bool iconClickable: false
    property bool hasDetails: false
    property string detailsToolTip
    property string accessibleName
    property real value: 0
    property real from: 0
    property real to: 100
    property real stepSize: 1
    // text shown right of the slider; defaults to the percentage
    property string valueText: Math.round((slider.value - from) / Math.max(1, to - from) * 100) + "%"

    readonly property alias slider: slider

    signal moved(real value)
    signal released()
    signal iconClicked()
    signal detailsRequested()

    spacing: Kirigami.Units.smallSpacing

    PlasmaComponents3.ToolButton {
        id: iconButton
        objectName: "iconButton"
        visible: row.iconClickable
        Layout.preferredWidth: Kirigami.Units.iconSizes.medium + Kirigami.Units.smallSpacing
        Layout.preferredHeight: Layout.preferredWidth
        icon.name: row.iconName
        display: QQC2.AbstractButton.IconOnly
        text: row.iconToolTip
        onClicked: row.iconClicked()
        PlasmaComponents3.ToolTip.text: row.iconToolTip
        PlasmaComponents3.ToolTip.visible: hovered && row.iconToolTip !== ""
        PlasmaComponents3.ToolTip.delay: Kirigami.Units.toolTipDelay
    }

    // decorative icon (brightness): same footprint as the button
    Item {
        visible: !row.iconClickable
        Layout.preferredWidth: Kirigami.Units.iconSizes.medium + Kirigami.Units.smallSpacing
        Layout.preferredHeight: Layout.preferredWidth
        Kirigami.Icon {
            anchors.centerIn: parent
            width: Kirigami.Units.iconSizes.small
            height: width
            source: row.iconName
        }
    }

    PlasmaComponents3.Slider {
        id: slider
        objectName: "slider"
        Layout.fillWidth: true
        from: row.from
        to: row.to
        stepSize: row.stepSize
        Accessible.name: row.accessibleName
        onMoved: row.moved(value)
        onPressedChanged: if (!pressed) row.released()

        // follow the backend value except while the user drags
        Binding on value {
            value: row.value
            when: !slider.pressed
            restoreMode: Binding.RestoreNone
        }
    }

    PlasmaComponents3.Label {
        Layout.minimumWidth: Kirigami.Units.gridUnit * 2
        horizontalAlignment: Text.AlignRight
        text: row.valueText
        font.features: { "tnum": 1 }
    }

    PlasmaComponents3.ToolButton {
        objectName: "detailsButton"
        visible: row.hasDetails
        Layout.preferredWidth: Kirigami.Units.iconSizes.medium
        Layout.preferredHeight: Layout.preferredWidth
        icon.name: "go-next-symbolic"
        display: QQC2.AbstractButton.IconOnly
        text: row.detailsToolTip
        onClicked: row.detailsRequested()
        PlasmaComponents3.ToolTip.text: row.detailsToolTip
        PlasmaComponents3.ToolTip.visible: hovered && row.detailsToolTip !== ""
        PlasmaComponents3.ToolTip.delay: Kirigami.Units.toolTipDelay
    }
}
