/*
    Keyboard layout switcher for the Portals lock screen (as upstream's footer
    button in LockScreenUi.qml). Loaded through a Loader so that a missing
    org.kde.plasma.workspace.components module only hides this button.

    SPDX-License-Identifier: GPL-2.0-or-later
*/
import QtQuick

import org.kde.plasma.workspace.components 2.0 as PW

IconButton {
    id: keyboardButton
    objectName: "layoutButton"

    readonly property bool shown: keyboardLayoutSwitcher.hasMultipleKeyboardLayouts

    label: {
        const names = keyboardLayoutSwitcher.layoutNames;
        const n = names && names.shortName ? String(names.shortName) : "";
        return n !== "" ? n.toUpperCase() : "?";
    }
    tip: {
        const names = keyboardLayoutSwitcher.layoutNames;
        return names && names.longName ? String(names.longName)
                                       : i18nd("plasma_shell_org.kde.plasma.desktop", "Switch layout");
    }

    PW.KeyboardLayoutSwitcher {
        id: keyboardLayoutSwitcher
        anchors.fill: parent
        acceptedButtons: Qt.NoButton
    }

    onClicked: keyboardLayoutSwitcher.keyboardLayout.switchToNextLayout()
}
