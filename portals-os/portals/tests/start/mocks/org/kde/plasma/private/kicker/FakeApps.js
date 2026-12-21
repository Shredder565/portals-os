// Fake application catalogue for the kicker mocks.
.pragma library

var pinTM = [{ text: "Pin to Task Manager", icon: "pin", actionId: "addToTaskManager" }];

var apps = [
    ["org.kde.ark.desktop", "Ark", "ark", "Archiving Tool"],
    ["portals-files.desktop", "Files", "system-file-manager", "File Manager"],
    ["org.kde.dolphin.desktop", "Dolphin", "system-file-manager", "File Manager"],
    ["portals-terminal.desktop", "Terminal", "utilities-terminal", "Terminal"],
    ["portals-dimensions.desktop", "Dimensions", "portals-dimensions", "Web Browser"],
    ["org.kde.discover.desktop", "Discover", "plasmadiscover", "Software Center"],
    ["org.kde.elisa.desktop", "Elisa", "multimedia-audio-player", "Music Player"],
    ["firefox-esr.desktop", "Firefox ESR", "firefox-esr", "Web Browser"],
    ["org.kde.gwenview.desktop", "Gwenview", "gwenview", "Image Viewer"],
    ["org.kde.kate.desktop", "Kate", "accessories-text-editor", "Advanced Text Editor"],
    ["org.kde.kcalc.desktop", "KCalc", "accessories-calculator", "Scientific Calculator"],
    ["org.kde.konsole.desktop", "Konsole", "utilities-terminal", "Terminal"],
    ["libreoffice-calc.desktop", "LibreOffice Calc", "libreoffice-calc", "Spreadsheet"],
    ["libreoffice-writer.desktop", "LibreOffice Writer", "libreoffice-writer", "Word Processor"],
    ["org.kde.okular.desktop", "Okular", "okular", "Document Viewer"],
    ["portals-apps.desktop", "Portals Apps", "system-software-install", "Get apps for Portals"],
    ["portals-settings.desktop", "Portals Settings", "preferences-desktop", "Portals personalization"],
    ["org.kde.spectacle.desktop", "Spectacle", "applets-screenshooter", "Screenshot Capture Utility"],
    ["systemsettings.desktop", "System Settings", "preferences-system", "Configure your system"],
    ["thunderbird.desktop", "Thunderbird", "thunderbird", "Mail Client"],
    ["vlc.desktop", "VLC media player", "vlc", "Media Player"]
];

function entry(a) {
    return {
        display: a[1], decoration: a[2], description: a[3], favoriteId: a[0],
        url: "file:///usr/share/applications/" + a[0], group: a[1],
        hasActionList: true, actionList: pinTM, isParent: false, hasChildren: false
    };
}

function find(id) {
    for (var i = 0; i < apps.length; ++i) if (apps[i][0] === id) return entry(apps[i]);
    return null;
}

function all() {
    var out = [];
    for (var i = 0; i < apps.length; ++i) out.push(entry(apps[i]));
    out.sort(function (x, y) { return x.display.localeCompare(y.display); });
    return out;
}
