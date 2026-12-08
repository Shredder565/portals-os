// Test host: renders MenuView (the plasmoid's fullRepresentation content)
// with mock kicker/session/KUser objects. Loaded by render.py.
import QtQuick
import org.kde.kirigami as Kirigami
import org.kde.plasma.private.kicker as Kicker
import org.kde.plasma.private.sessions as Sessions
import org.kde.coreaddons as KCoreAddons
import "../../share/plasma/plasmoids/org.portals.start/contents/ui"

Rectangle {
    id: host
    width: 720
    height: 780
    gradient: Gradient {
        GradientStop { position: 0; color: "#6B3A1C" }
        GradientStop { position: 1; color: "#1E130C" }
    }

    // QtObject-typed handles for render.py (PySide cannot convert QML types)
    property QtObject menu: menuView
    property QtObject rootModelObj: rootModel
    property QtObject favoritesObj: rootModel.favoritesModel
    property QtObject sessionObj: session
    property int closeRequests: 0

    readonly property Kicker.RootModel rootModel: Kicker.RootModel {
        autoPopulate: false
        Component.onCompleted: {
            favoritesModel.initForClient("org.portals.start.favorites.instance-test");
            if (favoritesModel.count < 1) {
                favoritesModel.portOldFavorites(configFavorites);
            }
        }
    }
    readonly property Kicker.RunnerModel runnerModel: Kicker.RunnerModel {
        mergeResults: true
        favoritesModel: host.rootModel.favoritesModel
    }
    readonly property Kicker.RecentUsageModel recentModel: Kicker.RecentUsageModel {}
    readonly property Sessions.SessionManagement session: Sessions.SessionManagement {}
    readonly property KCoreAddons.KUser kuser: KCoreAddons.KUser {}

    MenuView {
        id: menuView
        anchors.centerIn: parent
        width: implicitWidth
        height: implicitHeight
        framed: true
        focus: true
        rootModel: host.rootModel
        runnerModel: host.runnerModel
        recentModel: host.recentModel
        session: host.session
        userName: host.kuser.fullName !== "" ? host.kuser.fullName : host.kuser.loginName
        avatarSource: host.kuser.faceIconUrl.toString()
        onCloseRequested: host.closeRequests++
        Component.onCompleted: host.rootModel.refresh()
    }
}
