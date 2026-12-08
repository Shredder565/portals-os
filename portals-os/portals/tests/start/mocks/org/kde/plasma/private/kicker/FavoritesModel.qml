// MOCK of Kicker.KAStatsFavoritesModel.
import QtQuick
import "FakeApps.js" as Fake

AppsModel {
    id: favs
    description: "KICKER_FAVORITES_MODEL"
    property bool enabled: true
    property int maxFavorites: -1
    property var activities: undefined
    property var favorites: {
        const out = [];
        for (let i = 0; i < count; ++i) out.push(get(i).favoriteId);
        return out;
    }

    function initForClient(client) { console.log("[mock] favorites initForClient", client); }
    function portOldFavorites(ids) { for (const id of ids) addFavorite(id); }
    function isFavorite(id) {
        for (let i = 0; i < count; ++i) if (get(i).favoriteId === id) return true;
        return false;
    }
    function addFavorite(id, index) {
        if (isFavorite(id)) return;
        const e = Fake.find(id);
        if (!e) { console.log("[mock] unknown favorite", id); return; }
        if (index === undefined || index < 0 || index > count) append(e); else insert(index, e);
    }
    function removeFavorite(id) {
        for (let i = 0; i < count; ++i) if (get(i).favoriteId === id) { remove(i); return; }
    }
    function moveRow(from, to) { move(from, to, 1); }
}
