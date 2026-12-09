// MOCK of PlasmaExtras.Representation: a Page; `collapseMarginsHint` is
// read by the PlasmoidItem mock's popup (no padding when true), which is
// what the real one achieves with negative paddings.
import QtQuick
import QtQuick.Controls.Basic as C

C.Page {
    property bool collapseMarginsHint: false
    padding: 0
    background: null
}
