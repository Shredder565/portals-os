// MOCK of the Plasmoid attached object, as a singleton: enough for
// "Plasmoid.configuration.x" reads/writes and Plasmoid.formFactor/location.
// (The applets only use it imperatively, never as "Plasmoid.foo: value".)
// `configuration` is the QQmlPropertyMap `mockConfig` from render.py,
// pre-filled from contents/config/main.xml defaults.
pragma Singleton
import QtQuick

QtObject {
    property int formFactor: 2      // PlasmaCore.Types.Horizontal
    property int location: 4        // PlasmaCore.Types.BottomEdge
    property int immutability: 1    // Mutable
    property string title: ""
    property string id: "1"
    property bool activationTogglesExpanded: false
    property var configuration: mockConfig
}
