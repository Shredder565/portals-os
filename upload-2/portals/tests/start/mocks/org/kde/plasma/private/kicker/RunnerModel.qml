// MOCK of Kicker.RunnerModel with mergeResults: true (single matches model).
import QtQuick
import "FakeApps.js" as Fake

QtObject {
    id: runner
    property string query: ""
    property var appletInterface: null
    property bool mergeResults: true
    property var favoritesModel: null
    property var runners: []
    readonly property int count: matches.count > 0 ? 1 : 0
    signal requestUpdateQuery(string query)
    signal queryFinished()

    property RunnerMatchesModel matches: RunnerMatchesModel {}

    function modelForRow(row) { return row === 0 ? matches : null; }

    onQueryChanged: {
        matches.clear();
        const q = query.trim().toLowerCase();
        if (q === "") return;
        for (const e of Fake.all()) {
            if (e.display.toLowerCase().includes(q) || e.description.toLowerCase().includes(q)) {
                const m = Object.assign({}, e);
                m.group = "Applications";
                matches.append(m);
            }
        }
        // a few non-app results, like krunner would add
        matches.append({ display: "Settings: " + query, description: "Search System Settings", decoration: "preferences-system",
                         group: "System Settings", favoriteId: "", url: "", hasActionList: false, actionList: [] });
        matches.append({ display: query + ".txt", description: "~/Documents", decoration: "text-plain",
                         group: "Files", favoriteId: "", url: "", hasActionList: false, actionList: [] });
        queryFinished();
    }
}
