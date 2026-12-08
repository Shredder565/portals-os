// MOCK of Kicker.AppsModel / AbstractModel: a ListModel with trigger().
import QtQuick

ListModel {
    id: model
    property string description: ""
    property var favoritesModel: null
    property var triggerLog: []
    signal triggered(int row, string actionId)

    function trigger(row, actionId, argument) {
        const item = get(row);
        console.log("[mock] trigger", description || "AppsModel", row, item ? item.display : "?", actionId);
        triggerLog.push({ row: row, actionId: actionId, display: item ? item.display : "" });
        triggered(row, actionId);
        return actionId === "";
    }
    function modelForRow(row) { return null; }
    function labelForRow(row) { return get(row) ? get(row).display : ""; }
    function refresh() {}
}
