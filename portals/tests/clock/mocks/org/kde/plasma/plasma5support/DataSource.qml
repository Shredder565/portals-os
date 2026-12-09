// MOCK of Plasma5Support.DataSource for the "time" and "executable"
// engines. time: data["Local"]["DateTime"] follows `mockClock.now` (a Python
// QObject from render.py). executable: connectSource(cmd) is logged to
// `mockLog` (no command is run) and answered with newData().
import QtQuick

QtObject {
    id: source
    property string engine: ""
    property var connectedSources: []
    property int interval: 0
    property int intervalAlignment: 0
    readonly property var sources: connectedSources
    readonly property bool valid: true
    readonly property var data: {
        if (engine === "time") {
            return { "Local": { "DateTime": mockClock.now, "Timezone": "Europe/Berlin", "Offset": 3600 } };
        }
        return {};
    }

    signal newData(string sourceName, var data)
    signal sourceAdded(string source)
    signal sourceRemoved(string source)
    signal sourceConnected(string source)
    signal sourceDisconnected(string source)

    function connectSource(name) {
        if (connectedSources.indexOf(name) >= 0) return;
        connectedSources = connectedSources.concat([name]);
        mockLog.add(engine, name);
        if (engine === "executable") {
            newData(name, { "exit code": 0, "exit status": 0, "stdout": "", "stderr": "" });
        }
    }
    function disconnectSource(name) {
        connectedSources = connectedSources.filter(s => s !== name);
    }
}
