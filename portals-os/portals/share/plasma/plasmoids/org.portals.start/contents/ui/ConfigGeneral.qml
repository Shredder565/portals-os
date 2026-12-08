import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.kcmutils as KCM

KCM.SimpleKCM {
    id: page

    property alias cfg_icon: iconField.text
    property string cfg_iconDefault

    Kirigami.FormLayout {
        RowLayout {
            Kirigami.FormData.label: i18n("Start button icon:")

            Kirigami.Icon {
                Layout.preferredWidth: Kirigami.Units.iconSizes.medium
                Layout.preferredHeight: Kirigami.Units.iconSizes.medium
                source: iconField.text.startsWith("/") ? "file://" + iconField.text : iconField.text
                fallback: "start-here-kde-symbolic"
            }
            QQC2.TextField {
                id: iconField
                Layout.minimumWidth: Kirigami.Units.gridUnit * 16
                placeholderText: i18n("Icon name or /path/to/image.svg")
            }
            QQC2.Button {
                icon.name: "edit-undo"
                text: i18n("Default")
                enabled: page.cfg_iconDefault !== "" && iconField.text !== page.cfg_iconDefault
                onClicked: iconField.text = page.cfg_iconDefault
            }
        }
    }
}
