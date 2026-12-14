import QtQuick

Page {
    id: s
    objectName: "installingScreen"
    firstFocus: details
    readonly property int pct: Math.floor(installer.progress * 100)

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: -Theme.px(36)
        width: Theme.px(760)

        Item {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(180); height: width
            Accessible.role: Accessible.ProgressBar
            Accessible.name: "Installing, " + s.pct + " percent"
            Canvas {
                id: ring
                objectName: "progressRing"
                anchors.fill: parent
                property real value: installer.progress
                Behavior on value { NumberAnimation { duration: Theme.motion ? 400 : 0; easing.type: Easing.OutCubic } }
                onValueChanged: requestPaint()
                onWidthChanged: requestPaint()
                onPaint: {
                    var ctx = getContext("2d")
                    ctx.reset()
                    var w = width, c = w / 2, lw = w * 8 / 180, r = w * 80 / 180
                    ctx.lineWidth = lw
                    ctx.lineCap = "round"
                    ctx.strokeStyle = Qt.rgba(1, 0.925, 0.863, 0.10)
                    ctx.beginPath(); ctx.arc(c, c, r, 0, 2 * Math.PI); ctx.stroke()
                    if (value > 0.001) {
                        ctx.strokeStyle = "#E8792B"
                        ctx.beginPath()
                        ctx.arc(c, c, r, -Math.PI / 2, -Math.PI / 2 + 2 * Math.PI * Math.min(1, value))
                        ctx.stroke()
                    }
                }
            }
            Text {
                anchors.centerIn: parent
                objectName: "percent"
                text: s.pct + "%"
                color: Theme.text
                font.family: Theme.font
                font.pixelSize: Theme.px(40)
                font.weight: Font.Bold
                font.letterSpacing: -0.03 * Theme.px(40)
            }
        }
        Item { width: 1; height: Theme.px(36) }
        Text {
            objectName: "stage"
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideRight
            text: installer.stage
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(40)
            font.weight: Font.Bold
            font.letterSpacing: -0.03 * Theme.px(40)
            lineHeightMode: Text.FixedHeight
            lineHeight: Theme.px(40 * 1.1)
            Accessible.role: Accessible.Heading
        }
        Item { width: 1; height: Theme.px(14) }
        Text {
            objectName: "eta"
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: installer.eta + " · keep your PC plugged in"
            color: Theme.text2
            font.family: Theme.font
            font.pixelSize: Theme.px(17)
        }
        Item { width: 1; height: Theme.px(32) }
        Btn {
            id: details
            objectName: "showDetails"
            anchors.horizontalCenter: parent.horizontalCenter
            text: "Show details"
            kind: "outline"; fill: "transparent"; border: Theme.line2; textColor: Theme.text2
            h: 40; padX: 16; fontSize: 14; weight: Font.Normal
            onClicked: win.openLog()
        }
    }
}
