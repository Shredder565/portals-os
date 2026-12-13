/*
    Portals shell: the toast cards (see ToastWindow.qml). Newest at the bottom,
    next to the taskbar, like Windows. Click a toast: its default action
    (if any) and it goes away; X: dismiss; action buttons: that action.
*/
import QtQuick
import QtQuick.Layouts
import "compat/kirigami" as Kirigami
import "compat/components" as PlasmaComponents3

Item {
    id: stack

    property var source: typeof notifications !== "undefined" ? notifications : null
    readonly property int cardWidth: Kirigami.Units.gridUnit * 20
    readonly property int pad: 12

    implicitWidth: cardWidth + pad * 2
    implicitHeight: list.count > 0 ? list.contentHeight + pad * 2 : 0

    function tint(c, a) { return Qt.rgba(c.r, c.g, c.b, a); }

    ListView {
        id: list
        objectName: "toastList"
        anchors.fill: parent
        anchors.margins: stack.pad
        interactive: false
        spacing: Kirigami.Units.largeSpacing
        verticalLayoutDirection: ListView.BottomToTop
        model: stack.source ? stack.source.popups : null

        add: Transition {
            NumberAnimation { property: "x"; from: stack.cardWidth / 3; duration: 180; easing.type: Easing.OutCubic }
            NumberAnimation { property: "opacity"; from: 0; to: 1; duration: 180 }
        }
        displaced: Transition {
            NumberAnimation { property: "y"; duration: 160; easing.type: Easing.OutCubic }
        }

        delegate: Rectangle {
            id: toast
            objectName: "toast"
            required property int index
            required property var model
            width: ListView.view.width
            implicitHeight: body.implicitHeight + 28
            height: implicitHeight
            radius: 8
            color: Kirigami.Theme.backgroundColor
            border.width: 1
            border.color: model.urgency === 2 ? Kirigami.Theme.highlightColor : stack.tint(Kirigami.Theme.textColor, 0.14)

            HoverHandler { id: hover }
            TapHandler {
                onTapped: {
                    if (toast.model.hasDefaultAction) stack.source.invokeAction(toast.model.notificationId, "default");
                    else stack.source.hidePopup(toast.model.notificationId);
                }
            }

            ColumnLayout {
                id: body
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: 14
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.smallSpacing
                    Kirigami.Icon {
                        Layout.preferredWidth: Kirigami.Units.iconSizes.small
                        Layout.preferredHeight: Kirigami.Units.iconSizes.small
                        source: toast.model.applicationIconName || "preferences-desktop-notification"
                        fallback: "preferences-desktop-notification"
                    }
                    PlasmaComponents3.Label {
                        Layout.fillWidth: true
                        text: toast.model.applicationName || i18n("Notification")
                        font: Kirigami.Theme.smallFont
                        opacity: 0.75
                        elide: Text.ElideRight
                        textFormat: Text.PlainText
                    }
                    PlasmaComponents3.ToolButton {
                        objectName: "toastClose"
                        Layout.preferredWidth: Kirigami.Units.gridUnit * 1.4
                        Layout.preferredHeight: Layout.preferredWidth
                        icon.name: "window-close"
                        display: PlasmaComponents3.ToolButton.IconOnly
                        text: i18n("Close")
                        opacity: hover.hovered ? 1 : 0.6
                        onClicked: stack.source.closePopup(toast.model.notificationId)
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.largeSpacing
                    Kirigami.Icon {
                        readonly property string src: toast.model.image || toast.model.iconName || ""
                        visible: src !== "" && src !== toast.model.applicationIconName
                        Layout.preferredWidth: Kirigami.Units.iconSizes.large
                        Layout.preferredHeight: Kirigami.Units.iconSizes.large
                        Layout.alignment: Qt.AlignTop
                        source: src
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            text: toast.model.summary || ""
                            font.weight: Font.DemiBold
                            wrapMode: Text.WordWrap
                            maximumLineCount: 2
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                        }
                        PlasmaComponents3.Label {
                            Layout.fillWidth: true
                            visible: text !== ""
                            text: toast.model.body || ""
                            textFormat: Text.StyledText
                            wrapMode: Text.WordWrap
                            maximumLineCount: 4
                            elide: Text.ElideRight
                            opacity: 0.85
                            onLinkActivated: link => Qt.openUrlExternally(link)
                        }
                    }
                }

                // action buttons (all but "default")
                Flow {
                    Layout.fillWidth: true
                    Layout.topMargin: Kirigami.Units.smallSpacing
                    visible: actions.count > 0
                    spacing: Kirigami.Units.smallSpacing
                    Repeater {
                        id: actions
                        model: {
                            const names = toast.model.actionNames || [];
                            const labels = toast.model.actionLabels || [];
                            const out = [];
                            for (let i = 0; i < names.length; ++i)
                                if (names[i] !== "default") out.push({ key: names[i], label: labels[i] || names[i] });
                            return out;
                        }
                        PlasmaComponents3.Button {
                            required property var modelData
                            text: modelData.label
                            onClicked: stack.source.invokeAction(toast.model.notificationId, modelData.key)
                        }
                    }
                }
            }
        }
    }
}
