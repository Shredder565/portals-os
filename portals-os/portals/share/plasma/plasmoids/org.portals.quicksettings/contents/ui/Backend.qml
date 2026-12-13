/*
    Quick Settings backend: the same upstream QML models Plasma 6.3's own
    tray applets use, wrapped in one object with a small, flat API for the
    views (PanelButton.qml, QuickSettingsView.qml).

      Network    plasma-nm  applet/contents/ui/main.qml, Toolbar.qml,
                            ConnectionItem.qml   (org.kde.plasma.networkmanagement)
               or portals-netd, when it runs: `portals net status --json
               --wait-change` (a long poll), `portals net wifi ...`
      Volume     plasma-pa  applet/contents/ui/main.qml, ListItemBase.qml
                            (org.kde.plasma.private.volume)
      Battery    powerdevil applets/batterymonitor main.qml
                            (org.kde.plasma.private.battery BatteryControlModel,
                             org.kde.plasma.private.batterymonitor PowerProfilesControl)
      Brightness powerdevil applets/brightness main.qml, PopupDialog.qml
                 + Night Light (org.kde.plasma.private.brightnesscontrolplugin)
      Bluetooth  bluedevil  src/applet/package/contents/ui/main.qml (org.kde.bluezqt)
      DND        plasma-workspace applets/notifications global/Globals.qml
                            (org.kde.notificationmanager)

    No Plasmoid.* in here, so tests/quicksettings/render.py can load it with
    mock modules.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick

import org.kde.plasma.networkmanagement as PlasmaNM
import org.kde.plasma.private.volume as Vol
import org.kde.plasma.private.battery as Battery
import org.kde.plasma.private.batterymonitor as BatteryMonitor
import org.kde.plasma.private.brightnesscontrolplugin as Brightness
import org.kde.bluezqt as BluezQt
import org.kde.notificationmanager as NotificationManager
import org.kde.plasma.plasma5support as P5Support

Item {
    id: backend

    // The flyout is open (OSDs stay silent, Wi-Fi scanning may run).
    property bool expanded: false
    // The Wi-Fi list page is showing: scan periodically like plasma-nm does.
    property bool scanning: false
    property string settingsCommand: "portals settings"

    // objects the views use directly
    readonly property var networkModel: netd ? netdNetworks : appletProxyModel
    readonly property alias sinkFilterModel: paSinkFilterModel
    readonly property alias volumeConfig: globalConfig

    //BEGIN Network (plasma-nm)
    PlasmaNM.Handler {
        id: nmHandler
    }
    PlasmaNM.EnabledConnections {
        id: enabledConnections
    }
    PlasmaNM.AvailableDevices {
        id: availableDevices
    }
    PlasmaNM.NetworkStatus {
        id: networkStatus
    }
    PlasmaNM.ConnectionIcon {
        id: connectionIconProvider
        connectivity: networkStatus.connectivity
    }
    PlasmaNM.NetworkModel {
        id: connectionModel
    }
    // Sorted / filtered list exactly as the Networks applet shows it.
    PlasmaNM.AppletProxyModel {
        id: appletProxyModel
        sourceModel: connectionModel
    }

    readonly property bool airplaneModeAvailable: netd ? netdWifiLink !== null : (availableDevices.modemDeviceAvailable || availableDevices.wirelessDeviceAvailable)
    readonly property bool airplaneMode: netd ? netdStatus.airplane === true : PlasmaNM.Configuration.airplaneModeEnabled
    readonly property bool wifiAvailable: netd ? netdWifiLink !== null : availableDevices.wirelessDeviceAvailable
    // The Wi-Fi switch is usable (same condition as plasma-nm's Toolbar).
    readonly property bool wifiSwitchable: netd ? (netdStatus.wifi_hw === true && !airplaneMode) : (enabledConnections.wirelessHwEnabled && !airplaneMode)
    readonly property bool wifiEnabled: netd ? netdStatus.wifi_on === true : (enabledConnections.wirelessEnabled && enabledConnections.wirelessHwEnabled)
    // Panel icon: plasma-nm uses connectionIcon + "-symbolic" when in a panel.
    readonly property string networkIcon: {
        const name = netd ? netdIcon() : connectionIconProvider.connectionIcon;
        if (!name) {
            return "network-unavailable-symbolic";
        }
        return name.endsWith("-symbolic") ? name : name + "-symbolic";
    }
    readonly property string networkStatusText: netd ? netdStatusText() : networkStatus.activeConnections
    // Name of the connected Wi-Fi network ("" if none), from the list model.
    property string activeWifiName: ""

    function setWifiEnabled(enable: bool): void {
        if (netd) {
            run("portals net wifi " + (enable ? "on" : "off"));
            return;
        }
        nmHandler.enableWireless(enable);
    }

    function setAirplaneMode(enable: bool): void {
        if (netd) {
            run("portals net airplane " + (enable ? "on" : "off"));
            return;
        }
        // as plasma-nm's Toolbar.qml / planeAction
        nmHandler.enableAirplaneMode(enable);
        PlasmaNM.Configuration.airplaneModeEnabled = enable;
    }

    function requestScan(): void {
        if (netd) {
            netdScan(true);
            return;
        }
        nmHandler.requestScan();
    }

    // ConnectionItem.qml changeState(), minus the inline expanded details.
    // Returns true when the caller has to ask for a password first.
    function needsPassword(item: var): bool {
        if (netd) {
            return false;   // `portals net wifi connect --ask-password` asks in its own window
        }
        const staticPassword = item.SecurityType === PlasmaNM.Enums.StaticWep
            || item.SecurityType === PlasmaNM.Enums.WpaPsk
            || item.SecurityType === PlasmaNM.Enums.Wpa2Psk
            || item.SecurityType === PlasmaNM.Enums.SAE;
        return !item.Uuid && item.Type === PlasmaNM.Enums.Wireless && staticPassword;
    }

    function isWireless(type: int): bool {
        return type === PlasmaNM.Enums.Wireless;
    }

    function isConnected(item: var): bool {
        return item.ConnectionState === PlasmaNM.Enums.Activated
            || item.ConnectionState === PlasmaNM.Enums.Activating;
    }

    function connectNetwork(item: var, password: string): void {
        if (netd) {
            // never a password on a command line: the CLI asks for one if needed
            run("portals net wifi connect " + shellQuote(item.ConnectionPath) + " --ask-password");
            return;
        }
        if (item.Uuid) {
            nmHandler.activateConnection(item.ConnectionPath, item.DevicePath, item.SpecificPath);
        } else if (password && password.length > 0) {
            nmHandler.addAndActivateConnection(item.DevicePath, item.SpecificPath, password);
        } else {
            nmHandler.addAndActivateConnection(item.DevicePath, item.SpecificPath);
        }
    }

    function disconnectNetwork(item: var): void {
        if (netd) {
            run("portals net wifi disconnect");
            return;
        }
        nmHandler.deactivateConnection(item.ConnectionPath, item.DevicePath);
    }

    // Keep activeWifiName up to date from the model rows.
    Instantiator {
        id: activeWifiWatcher
        model: appletProxyModel
        delegate: QtObject {
            required property var model
            readonly property string name: model.ItemUniqueName
            readonly property bool activeWifi: model.ConnectionState === PlasmaNM.Enums.Activated
                && model.Type === PlasmaNM.Enums.Wireless
            onActiveWifiChanged: backend.updateActiveWifi()
            onNameChanged: backend.updateActiveWifi()
        }
        onObjectAdded: backend.updateActiveWifi()
        onObjectRemoved: backend.updateActiveWifi()
    }

    function updateActiveWifi(): void {
        if (netd) {
            activeWifiName = netdWifiLink && netdWifiLink.wifi && netdWifiLink.state === "connected" ? netdWifiLink.wifi.ssid : "";
            return;
        }
        let name = "";
        for (let i = 0; i < activeWifiWatcher.count; ++i) {
            const o = activeWifiWatcher.objectAt(i);
            if (o && o.activeWifi) {
                name = o.name;
                break;
            }
        }
        activeWifiName = name;
    }

    Timer {
        // plasma-nm main.qml scanTimer
        interval: 10200
        repeat: true
        triggeredOnStart: true
        running: backend.expanded && backend.scanning && !backend.airplaneMode && backend.wifiEnabled
        onTriggered: backend.requestScan()
    }

    // portals-netd: used instead of plasma-nm while its socket answers.
    property bool netd: false
    property var netdStatus: ({})
    property string netdDigest: ""
    property int netdRuns: 0
    readonly property var netdWifiLink: {
        const links = netdStatus.links || [];
        for (let i = 0; i < links.length; ++i) {
            if (links[i].type === "wifi") {
                return links[i];
            }
        }
        return null;
    }
    ListModel {
        id: netdNetworks
    }

    function shellQuote(text: string): string {
        return "'" + String(text).replace(/'/g, "'\\''") + "'";
    }

    function netdIcon(): string {
        if (netdStatus.airplane) {
            return "network-flightmode-on";
        }
        const links = netdStatus.links || [];
        for (let i = 0; i < links.length; ++i) {
            const l = links[i];
            if (l.state !== "connected" && l.state !== "limited") {
                continue;
            }
            if (l.type === "ethernet") {
                return l.state === "limited" ? "network-wired-activated-limited" : "network-wired-activated";
            }
            const s = l.wifi ? l.wifi.signal : 0;
            const lvl = s >= 75 ? "100" : s >= 50 ? "75" : s >= 25 ? "50" : "25";
            return "network-wireless-" + lvl;
        }
        if (netdStatus.state === "connecting") {
            return "network-wireless-acquiring";
        }
        return "network-wireless-disconnected";
    }

    function netdStatusText(): string {
        const links = netdStatus.links || [];
        for (let i = 0; i < links.length; ++i) {
            const l = links[i];
            if (l.state === "connected" || l.state === "limited") {
                const name = l.type === "wifi" && l.wifi ? l.wifi.ssid : i18n("Ethernet");
                return l.state === "limited" ? i18n("%1: No internet", name) : i18n("%1: Connected", name);
            }
        }
        return netdStatus.state === "connecting" ? i18n("Connecting…") : "";
    }

    function netdPoll(wait: bool): void {
        // a different command text each time (the engine runs each source once)
        netdRuns += 1;
        netdSource.connectSource("portals net status --json"
            + (wait ? " --wait-change 25 --known " + (netdDigest || "none") : "")
            + " #" + netdRuns);
    }

    function netdScan(rescan: bool): void {
        netdRuns += 1;
        netdSource.connectSource("portals net wifi list --json" + (rescan ? " --rescan" : "") + " #" + netdRuns);
    }

    function netdFill(nets: var): void {
        netdNetworks.clear();
        const connecting = netdWifiLink && netdWifiLink.wifi ? netdWifiLink.wifi.connecting : "";
        for (let i = 0; i < nets.length; ++i) {
            const n = nets[i];
            if (n.security.indexOf("802.1X") >= 0 || n.security === "WEP") {
                continue;   // not supported yet: the full Settings page explains why
            }
            const s = n.signal;
            netdNetworks.append({
                ItemUniqueName: n.ssid,
                ConnectionIcon: "network-wireless-" + (s >= 75 ? "100" : s >= 50 ? "75" : s >= 25 ? "50" : "25") + (n.security ? "-locked" : ""),
                ConnectionState: n.in_use ? 2 : (n.ssid === connecting ? 1 : 0),
                Type: PlasmaNM.Enums.Wireless,
                Uuid: n.saved ? n.ssid : "",
                SecurityType: n.security ? 1 : 0,
                ConnectionPath: n.ssid,
                DevicePath: "",
                SpecificPath: ""
            });
        }
    }

    P5Support.DataSource {
        id: netdSource
        engine: "executable"
        connectedSources: []
        onNewData: (sourceName, data) => {
            disconnectSource(sourceName);
            let value = null;
            try {
                value = JSON.parse(data["stdout"] || "");
            } catch (e) {
                value = null;
            }
            if (sourceName.indexOf("portals net wifi list") === 0) {
                if (Array.isArray(value)) {
                    backend.netdFill(value);
                }
                return;
            }
            if (value && value.running) {
                const wasNetd = backend.netd;
                backend.netdStatus = value;
                backend.netdDigest = value.digest || "";
                backend.netd = true;
                backend.updateActiveWifi();
                if (!wasNetd || backend.scanning) {
                    backend.netdScan(false);
                }
                backend.netdPoll(true);       // wait for the next change
            } else {
                backend.netd = false;
                backend.updateActiveWifi();
                netdRetry.restart();          // portals-netd not running: look again later
            }
        }
    }
    Timer {
        id: netdRetry
        interval: 30000
        onTriggered: backend.netdPoll(false)
    }
    Component.onCompleted: netdPoll(false)
    //END

    //BEGIN Volume (plasma-pa)
    Vol.GlobalConfig {
        id: globalConfig
    }
    Vol.SinkModel {
        id: sinkModel
    }
    // active, non-virtual output devices (main.qml paSinkFilterModel)
    Vol.PulseObjectFilterModel {
        id: paSinkFilterModel
        filterOutInactiveDevices: true
        filterVirtualDevices: true
        sourceModel: sinkModel
    }
    Vol.VolumeFeedback {
        id: volumeFeedback
    }

    readonly property var sink: Vol.PreferredDevice.sink
    // DEFAULT_SINK_NAME in module-always-sink.c
    readonly property bool hasSink: sink !== null && sink !== undefined && sink.name !== "auto_null"
    readonly property int volumePercent: hasSink ? Math.round(sink.volume / Vol.PulseAudio.NormalVolume * 100.0) : 0
    readonly property bool muted: hasSink ? sink.muted : true
    readonly property string volumeIcon: Vol.AudioIcon.forVolume(volumePercent, muted, "")
    readonly property string sinkName: hasSink ? (sink.description || sink.name || "") : ""

    function setVolumePercent(percent: real): void {
        if (!hasSink) {
            return;
        }
        // ListItemBase.qml setVolumeByPercent()
        const target = Math.max(0, Math.min(100, Math.round(percent)));
        sink.volume = Math.round(Vol.PulseAudio.NormalVolume * (target / 100));
        if (target > 0 && sink.muted) {
            sink.muted = false;
        }
    }

    function playVolumeFeedback(): void {
        if (hasSink && globalConfig.audioFeedback) {
            volumeFeedback.play(sink.index);
        }
    }

    function toggleMute(): void {
        if (hasSink) {
            sink.muted = !sink.muted;
        }
    }

    // ListItemBase.qml: "model.PulseObject.default = true"
    function setDefaultSink(pulseObject: var): void {
        if (pulseObject) {
            pulseObject.default = true;
        }
    }
    //END

    //BEGIN Battery and power profiles (powerdevil batterymonitor)
    Battery.BatteryControlModel {
        id: batteryControl
    }
    BatteryMonitor.PowerProfilesControl {
        id: powerProfilesControl
        isSilent: backend.expanded
    }

    readonly property bool hasBattery: batteryControl.hasInternalBatteries
    readonly property int batteryPercent: batteryControl.percent
    readonly property bool pluggedIn: batteryControl.pluggedIn
    // Solid::Battery::ChargeState: 0 NoCharge, 1 Charging, 2 Discharging, 3 FullyCharged
    readonly property bool charging: pluggedIn && batteryControl.state === 1
    readonly property bool fullyCharged: pluggedIn && batteryControl.state === 3
    readonly property real remainingMsec: batteryControl.smoothedRemainingMsec
    // workspace/components BatteryIcon.qml fillElement()
    readonly property string batteryIcon: {
        if (!batteryControl.hasCumulative) {
            return "battery-missing";
        }
        const p = batteryPercent;
        const steps = [[95, "100"], [85, "090"], [75, "080"], [65, "070"], [55, "060"],
                       [45, "050"], [35, "040"], [25, "030"], [15, "020"], [6, "010"]];
        let level = "000";
        for (const [min, name] of steps) {
            if (p >= min) {
                level = name;
                break;
            }
        }
        return "battery-" + level + (pluggedIn ? "-charging" : "");
    }

    readonly property bool powerProfilesAvailable: powerProfilesControl.isPowerProfileDaemonInstalled
        && powerProfilesControl.profiles.length > 0
    readonly property var powerProfiles: powerProfilesControl.profiles
    readonly property string activePowerProfile: powerProfilesControl.activeProfile

    function setPowerProfile(profile: string): void {
        // batterymonitor main.qml onActivateProfileRequested
        powerProfilesControl.isSilent = expanded;
        if (profile === powerProfilesControl.activeProfile) {
            return;
        }
        powerProfilesControl.setProfile(profile);
    }
    //END

    //BEGIN Brightness and Night Light (powerdevil brightness)
    Brightness.ScreenBrightnessControl {
        id: screenBrightnessControl
        isSilent: backend.expanded
    }
    Brightness.NightLightControl {
        id: nightLightControl
    }

    readonly property bool brightnessAvailable: screenBrightnessControl.isBrightnessAvailable
    // ScreenBrightnessDisplayModel: displayName, label, isInternal, brightness, maxBrightness
    readonly property var brightnessDisplays: screenBrightnessControl.displays

    function setBrightness(displayName: string, value: int): void {
        screenBrightnessControl.setBrightness(displayName, value);
    }

    readonly property bool nightLightAvailable: nightLightControl.available
    readonly property bool nightLightConfigured: nightLightControl.enabled
    readonly property bool nightLightOn: nightLightControl.enabled && nightLightControl.running

    function toggleNightLight(): void {
        if (nightLightControl.enabled) {
            nightLightControl.toggleInhibition();
        } else {
            // Not set up yet: open its settings page instead.
            run("portals settings display");
        }
    }
    //END

    //BEGIN Bluetooth (bluedevil)
    readonly property bool bluetoothAvailable: BluezQt.Manager.bluetoothBlocked || BluezQt.Manager.adapters.length > 0
    readonly property bool bluetoothOn: BluezQt.Manager.bluetoothOperational
    readonly property string bluetoothStatusText: {
        const devices = BluezQt.Manager.connectedDevices;
        if (!bluetoothOn || devices.length === 0) {
            return "";
        }
        return devices.length === 1 ? devices[0].name : i18n("%1 devices", devices.length);
    }

    function setBluetoothEnabled(enable: bool): void {
        // bluedevil main.qml setBluetoothEnabled()
        BluezQt.Manager.bluetoothBlocked = !enable;
        BluezQt.Manager.adapters.forEach(adapter => {
            adapter.powered = enable;
        });
    }
    //END

    //BEGIN Do not disturb (notifications applet Globals.qml)
    NotificationManager.Settings {
        id: notificationSettings
    }

    readonly property bool dndAvailable: NotificationManager.Server.valid
    property real dndClock: Date.now()
    readonly property bool dndOn: {
        if (!NotificationManager.Server.valid) {
            return false;
        }
        let inhibited = false;
        const until = notificationSettings.notificationsInhibitedUntil;
        if (until && !isNaN(until.getTime())) {
            inhibited |= (dndClock < until.getTime());
        }
        if (notificationSettings.notificationsInhibitedByApplication) {
            inhibited |= true;
        }
        if (notificationSettings.inhibitNotificationsWhenScreensMirrored) {
            inhibited |= notificationSettings.screensMirrored;
        }
        return !!inhibited;
    }

    Timer {
        // re-evaluate "inhibited until" while the flyout is open
        interval: 30000
        repeat: true
        running: backend.expanded
        onTriggered: backend.dndClock = Date.now()
    }

    function setDnd(enable: bool): void {
        if (enable) {
            // FullRepresentation.qml dndCheck: "until turned off" == one year
            const date = new Date();
            date.setFullYear(date.getFullYear() + 1);
            notificationSettings.notificationsInhibitedUntil = date;
            notificationSettings.save();
        } else {
            // Globals.qml revokeInhibitions()
            notificationSettings.notificationsInhibitedUntil = undefined;
            notificationSettings.revokeApplicationInhibitions();
            notificationSettings.screensMirrored = false;
            notificationSettings.save();
        }
        dndClock = Date.now();
    }
    //END

    //BEGIN Commands
    P5Support.DataSource {
        id: executable
        engine: "executable"
        connectedSources: []
        onNewData: (sourceName, data) => disconnectSource(sourceName)
    }

    function run(command: string): void {
        executable.connectSource(command);
    }

    function openSettings(): void {
        run(settingsCommand);
    }
    //END
}
