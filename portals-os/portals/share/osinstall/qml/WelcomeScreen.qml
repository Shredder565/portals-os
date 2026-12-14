import QtQuick

Page {
    id: s
    objectName: "welcomeScreen"
    firstFocus: installBtn

    Column {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: -Theme.px(36)
        width: Theme.px(760)

        Item {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(132); height: width
            Image {   // soft glow ring, slowly turning
                id: ring
                anchors.fill: parent
                anchors.margins: -Theme.px(14) - Theme.px(8)
                source: "image://fx/ring"
                sourceSize: Qt.size(width, height)
                smooth: true
                RotationAnimator on rotation {
                    from: 0; to: 360; duration: 6000
                    loops: Animation.Infinite
                    running: Theme.motion && s.visible
                }
            }
            Image {
                anchors.fill: parent
                source: "icons/logo.svg"
                sourceSize: Qt.size(width, height)
                Accessible.role: Accessible.Graphic
                Accessible.name: "Portals logo"
            }
        }
        Item { width: 1; height: Theme.px(30) }   // 36 in the design; Qt sets the line lower
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: "Welcome to Portals"
            color: Theme.text
            font.family: Theme.font
            font.pixelSize: Theme.px(56)
            font.weight: Font.Bold
            font.letterSpacing: -0.035 * Theme.px(56)
            lineHeightMode: Text.FixedHeight
            lineHeight: Theme.px(56 * 1.05)
            Accessible.role: Accessible.Heading
        }
        Item { width: 1; height: Theme.px(18) }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Theme.px(520)
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            lineHeightMode: Text.FixedHeight
            lineHeight: Theme.px(19 * 1.5)
            text: "A fresh start for this PC. Setup takes about ten minutes, and you can try Portals before changing anything."
            color: Theme.text2
            font.family: Theme.font
            font.pixelSize: Theme.px(19)
        }
        Item { width: 1; height: Theme.px(35) }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: Theme.px(12)
            Btn {
                id: installBtn
                objectName: "installButton"
                text: "Install Portals"
                h: 52; padX: 28; shadow: true
                onClicked: installer.goNext()
            }
            Btn {
                objectName: "tryButton"
                text: "Try without installing"
                kind: "outline"; h: 52; padX: 24
                onClicked: installer.quit()
            }
        }
        Item { width: 1; height: Theme.px(28) }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            Text {
                text: installer.languageName + " · "
                color: Theme.muted
                font.family: Theme.font
                font.pixelSize: Theme.px(14)
            }
            Link {
                objectName: "languageLink"
                text: "Change language"
                font.pixelSize: Theme.px(14)
                onClicked: win.openPicker("language")
            }
        }
    }
}
