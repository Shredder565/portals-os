// Portals default layout: a Windows 11-style taskbar (Start and pinned apps
// centered, tray and clock on the right) and a desktop with no icons.

// Desktops: wallpaper only. The desktop containment itself is the plain
// "Desktop" type (set in the shell defaults by the 9050 hook), so no files or
// icons can be placed on it.
var allDesktops = desktops();
for (var i = 0; i < allDesktops.length; ++i) {
    var d = allDesktops[i];
    d.wallpaperPlugin = "org.kde.image";
    d.currentConfigGroup = ["Wallpaper", "org.kde.image", "General"];
    d.writeConfig("Image", "file:///usr/share/wallpapers/PortalsAutumn/");
}

var panel = new Panel;
panel.location = "bottom";
panel.height = Math.round(gridUnit * 2.4);
panel.lengthMode = "fill";
panel.floating = true;

// Left spacer pushes Start and the app icons to the middle.
panel.addWidget("org.kde.plasma.panelspacer");

// Portals Start menu (org.portals.start). If it ever fails to load, right-click
// the button and use "Show Alternatives" to switch back to KDE's Kickoff.
var start = panel.addWidget("org.portals.start");
start.currentConfigGroup = ["General"];
start.writeConfig("icon", "/usr/share/portals/theme/start.svg");

// Portals taskbar (org.portals.taskbar): pinned and running apps, centered.
var tasks = panel.addWidget("org.portals.taskbar");
tasks.currentConfigGroup = ["General"];
tasks.writeConfig("launchers", [
    "applications:portals-files.desktop",
    "applications:portals-dimensions.desktop",
    "applications:portals-terminal.desktop",
    "applications:portals-settings.desktop"
].join(","));

panel.addWidget("org.kde.plasma.panelspacer");

// App icons stay in KDE's tray; network, sound, battery and the clock are Portals'
// own Quick Settings and clock (with the notification center).
var tray = panel.addWidget("org.kde.plasma.systemtray");
tray.currentConfigGroup = [];
var trayC = desktopById(tray.readConfig("SystrayContainmentId"));
if (trayC) {
    var keep = ["org.kde.plasma.notifications", "org.kde.plasma.clipboard", "org.kde.plasma.devicenotifier",
                "org.kde.plasma.mediacontroller", "org.kde.plasma.cameraindicator",
                "org.kde.plasma.manage-inputmethod", "org.kde.plasma.keyboardindicator"];
    var replaced = ["org.kde.plasma.networkmanagement", "org.kde.plasma.volume", "org.kde.plasma.battery",
                    "org.kde.plasma.bluetooth", "org.kde.plasma.brightness"];
    trayC.currentConfigGroup = ["General"];
    trayC.writeConfig("extraItems", keep.join(","));
    trayC.writeConfig("knownItems", keep.concat(replaced).join(","));
    // Notifications must stay loaded (they show the popups) but hidden; so must the clipboard.
    trayC.writeConfig("hiddenItems", "org.kde.plasma.notifications,org.kde.plasma.clipboard");
}

panel.addWidget("org.portals.quicksettings");
panel.addWidget("org.portals.clock");

panel.addWidget("org.kde.plasma.showdesktop");
