// MOCK of Kicker.RootModel: row 0 = favorites placeholder, row 1 = All Applications.
import QtQuick
import "FakeApps.js" as Fake

QtObject {
    id: root
    property bool autoPopulate: true
    property var appletInterface: null
    property int appNameFormat: 0
    property bool flat: true
    property bool sorted: true
    property bool showSeparators: false
    property bool showTopLevelItems: true
    property bool showAllApps: true
    property bool showAllAppsCategorized: false
    property bool showRecentApps: false
    property bool showRecentDocs: false
    property bool showPowerSession: false
    property bool showFavoritesPlaceholder: true
    property string description: ""
    property int count: 2
    signal refreshed()

    property FavoritesModel favoritesModel: FavoritesModel {}
    property FavoritesModel systemFavoritesModel: FavoritesModel {}
    property AppsModel placeholder: AppsModel { description: "KICKER_FAVORITES_MODEL" }
    property AppsModel allModel: AppsModel {
        description: "KICKER_ALL_MODEL"
        Component.onCompleted: { for (const e of Fake.all()) append(e); }
    }

    function modelForRow(row) { return row === 0 ? placeholder : (row === 1 ? allModel : null); }
    function labelForRow(row) { return row === 0 ? "Favorites" : (row === 1 ? "All Applications" : ""); }
    function trigger(row, actionId, argument) { return false; }
    function refresh() { console.log("[mock] rootModel.refresh()"); refreshed(); }
}
