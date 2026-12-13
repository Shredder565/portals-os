// MOCK of Kirigami.Heading: a Label whose size follows `level`.
import QtQuick
import QtQuick.Controls.Basic as C

C.Label {
    property int level: 1
    color: Theme.textColor
    font.pointSize: Theme.defaultFont.pointSize * (level <= 1 ? 1.35 : level === 2 ? 1.2 : level === 3 ? 1.15 : 1.0)
}
