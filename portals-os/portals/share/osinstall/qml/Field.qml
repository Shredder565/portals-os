import QtQuick

// A labelled text box.
FocusScope {
    id: f
    property string label: ""
    property string placeholder: ""
    property bool password: false
    property string error: ""
    property alias text: input.text
    property alias input: input
    signal edited(string text)

    width: parent ? parent.width : Theme.px(600)
    height: col.height
    opacity: enabled ? 1 : 0.5

    Column {
        id: col
        width: parent.width
        spacing: Theme.px(8)
        Item {
            width: parent.width
            height: lab.height
            Text {
                id: lab
                text: f.label
                color: Theme.text2
                font.family: Theme.font
                font.pixelSize: Theme.px(14)
            }
            Text {
                anchors.right: parent.right
                anchors.baseline: lab.baseline
                text: f.error
                color: Theme.error
                font.family: Theme.font
                font.pixelSize: Theme.px(13)
                elide: Text.ElideLeft
                width: Math.min(implicitWidth, parent.width - lab.width - Theme.px(16))
                horizontalAlignment: Text.AlignRight
            }
        }
        Rectangle {
            width: parent.width
            height: Theme.px(52)
            radius: Theme.px(14)
            color: Theme.card
            border.width: input.activeFocus ? Math.max(2, Theme.px(2)) : Math.max(1, Theme.px(1))
            border.color: f.error !== "" ? Theme.error : (input.activeFocus ? Theme.accent : Theme.line2)
            TextInput {
                id: input
                objectName: f.objectName + "Input"
                anchors.fill: parent
                anchors.leftMargin: Theme.px(16)
                anchors.rightMargin: Theme.px(16)
                verticalAlignment: TextInput.AlignVCenter
                color: Theme.text
                selectionColor: Theme.accent
                selectedTextColor: Theme.accentInk
                font.family: Theme.font
                font.pixelSize: Theme.px(17)
                echoMode: f.password ? TextInput.Password : TextInput.Normal
                passwordCharacter: "•"
                focus: true
                clip: true
                activeFocusOnTab: true
                Accessible.role: Accessible.EditableText
                Accessible.name: f.label
                Accessible.passwordEdit: f.password
                onTextEdited: f.edited(text)
                cursorDelegate: Rectangle {
                    width: Math.max(1, Theme.px(2)); color: Theme.accent
                    visible: input.activeFocus
                }
            }
            Text {
                anchors.fill: input
                verticalAlignment: Text.AlignVCenter
                text: f.placeholder
                color: Theme.placeholder
                font: input.font
                visible: input.text === "" && !input.preeditText
            }
            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.IBeamCursor
                acceptedButtons: Qt.NoButton
            }
        }
    }
}
