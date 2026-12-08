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
    "applications:firefox-esr.desktop",
    "applications:org.kde.konsole.desktop",
    "applications:systemsettings.desktop"
].join(","));

panel.addWidget("org.kde.plasma.panelspacer");

panel.addWidget("org.kde.plasma.systemtray");

var clock = panel.addWidget("org.kde.plasma.digitalclock");
clock.currentConfigGroup = ["Appearance"];
clock.writeConfig("showDate", true);
clock.writeConfig("dateDisplayFormat", "BelowTime");

panel.addWidget("org.kde.plasma.showdesktop");
