// MOCK of PlasmaExtras.Menu (QMenuProxy, a native QMenu in Plasma).
// Same API surface used by the applet; openRelative()/open() build an
// in-window QtQuick.Controls Menu from the MenuItem children.
import QtQuick
import QtQuick.Controls.Basic as C
import org.kde.plasma.components as PlasmaComponents3

QtObject {
    id: proxy

    enum Status { Opening, Open, Closing, Closed }
    enum PopupPlacement { FloatingPopup, TopPosedLeftAlignedPopup, TopPosedRightAlignedPopup, LeftPosedTopAlignedPopup, LeftPosedBottomAlignedPopup, BottomPosedLeftAlignedPopup, BottomPosedRightAlignedPopup, RightPosedTopAlignedPopup, RightPosedBottomAlignedPopup }

    default property list<QtObject> content
    property QtObject visualParent: null
    property int placement: 1 // TopPosedLeftAlignedPopup
    property int minimumWidth: 0
    property int maximumWidth: -1
    property bool preferSeamlessEdges: false
    property int status: 3 // Closed (read-only in Plasma)

    // the rendered popup, for the test harness
    property C.Menu popupItem: null

    signal triggered(QtObject item)
    signal triggeredIndex(int index)

    function open(x, y) { _show(x, y, false); }
    function openRelative() { _show(0, 0, true); }
    function close() { if (popupItem) popupItem.close(); }
    function clearMenuItems() { content = []; }
    function addMenuItem(item) { content.push(item); }

    function _show(x, y, relative) {
        if (!visualParent) return;
        if (popupItem) popupItem.destroy();
        status = 0;
        const m = _menuComponent.createObject(visualParent, { minWidth: Math.max(proxy.minimumWidth, 200) });
        for (let i = 0; i < content.length; ++i) {
            const it = content[i];
            if (!it.visible) continue;
            if (it.separator) {
                m.addItem(_sepComponent.createObject(m.contentItem));
            } else if (it.section) {
                m.addItem(_sectionComponent.createObject(m.contentItem, { text: it.text }));
            } else {
                const mi = _itemComponent.createObject(m.contentItem, { source: it, index: i });
                m.addItem(mi);
            }
        }
        popupItem = m;
        if (relative) {
            const vp = visualParent;
            const below = placement === 5 || placement === 6;
            const left = placement === 3 || placement === 4;
            const right = placement === 7 || placement === 8;
            m.x = Qt.binding(() => left ? -m.width - 4 : (right ? vp.width + 4 : 0));
            m.y = Qt.binding(() => below ? vp.height + 4 : (left || right ? 0 : -m.height - 4));
        } else {
            m.x = x; m.y = y;
        }
        m.open();
        status = 1;
    }

    property Component _menuComponent: Component {
        PlasmaComponents3.Menu {
            property int minWidth: 200
            width: Math.max(minWidth, implicitWidth)
            margins: 4
            onClosed: {
                proxy.status = 3;
                destroy();
            }
            Component.onDestruction: if (proxy.popupItem === this) proxy.popupItem = null
        }
    }
    property Component _itemComponent: Component {
        PlasmaComponents3.MenuItem {
            property QtObject source
            property int index: -1
            text: source.text
            icon.name: typeof source.icon === "string" ? source.icon : ""
            // resolve through the harness' icon index like the Kirigami.Icon mock
            icon.source: typeof source.icon === "string" && typeof mockIconPaths !== "undefined" && mockIconPaths[source.icon]
                ? "file://" + mockIconPaths[source.icon] : ""
            enabled: source.enabled
            onTriggered: {
                source.clicked();
                proxy.triggered(source);
                proxy.triggeredIndex(index);
            }
        }
    }
    property Component _sepComponent: Component {
        PlasmaComponents3.MenuSeparator {}
    }
    property Component _sectionComponent: Component {
        Item {
            property alias text: label.text
            implicitWidth: label.implicitWidth + 24
            implicitHeight: label.implicitHeight + 14
            PlasmaComponents3.Label {
                id: label
                x: 12
                anchors.verticalCenter: parent.verticalCenter
                font.bold: true
            }
        }
    }

    Component.onDestruction: if (popupItem) popupItem.destroy()
}
