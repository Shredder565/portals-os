import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.kcmutils as KCM

KCM.SimpleKCM {
    property alias cfg_showOnlyCurrentDesktop: currentDesktop.checked
    property alias cfg_showOnlyCurrentActivity: currentActivity.checked
    property alias cfg_showOnlyCurrentScreen: currentScreen.checked

    Kirigami.FormLayout {
        QQC2.CheckBox {
            id: currentDesktop
            Kirigami.FormData.label: i18n("Show only windows:")
            text: i18n("From current desktop")
        }
        QQC2.CheckBox {
            id: currentActivity
            text: i18n("From current activity")
        }
        QQC2.CheckBox {
            id: currentScreen
            text: i18n("From current screen")
        }
    }
}
