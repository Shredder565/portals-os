/*
    Clock backend: the time (Plasma5Support "time" engine, as Plasma 6.3's
    digital-clock main.qml) and the notification history / Do-not-disturb
    state (org.kde.notificationmanager, set up like Plasma 6.3's
    applets/notifications main.qml and global/Globals.qml).

    Plasma's own notifications applet keeps showing the popups; this only
    lists and clears the history. No Plasmoid.* in here, so
    tests/clock/render.py can load it with mock modules.

    SPDX-License-Identifier: GPL-2.0-or-later
*/

import QtQuick
import org.kde.plasma.plasma5support as P5Support
import org.kde.notificationmanager as NotificationManager

Item {
    id: backend

    property bool showSeconds: false
    // the flyout is open: tick every second for the big clock
    property bool expanded: false

    //BEGIN time
    P5Support.DataSource {
        id: timeSource
        engine: "time"
        connectedSources: ["Local"]
        interval: backend.showSeconds || backend.expanded ? 1000 : 60000
        intervalAlignment: backend.showSeconds || backend.expanded ? P5Support.Types.NoAlignment : P5Support.Types.AlignToMinute
    }

    readonly property date currentDateTime: {
        const data = timeSource.data["Local"];
        return data && data["DateTime"] ? data["DateTime"] : new Date();
    }
    //END

    //BEGIN notifications
    readonly property NotificationManager.Settings notificationSettings: NotificationManager.Settings {}

    // same configuration as the notifications applet's historyModel
    readonly property NotificationManager.Notifications historyModel: NotificationManager.Notifications {
        showExpired: true
        showDismissed: true
        showJobs: backend.notificationSettings.jobsInNotifications
        sortMode: NotificationManager.Notifications.SortByDate
        groupMode: NotificationManager.Notifications.GroupApplicationsFlat
        groupLimit: 0
        expandUnread: true
        blacklistedDesktopEntries: backend.notificationSettings.historyBlacklistedApplications
        blacklistedNotifyRcNames: backend.notificationSettings.historyBlacklistedServices
        urgencies: {
            let urgencies = NotificationManager.Notifications.CriticalUrgency
                          | NotificationManager.Notifications.NormalUrgency;
            if (backend.notificationSettings.lowPriorityHistory) {
                urgencies |= NotificationManager.Notifications.LowUrgency;
            }
            return urgencies;
        }
    }

    readonly property bool serverValid: NotificationManager.Server.valid
    readonly property int count: historyModel.count
    readonly property int unreadCount: Math.min(99, historyModel.unreadNotificationsCount)

    // Windows-style "Clear all": the expired history (exactly what the
    // notifications applet's "Clear All Notifications" action does) plus
    // whatever is still closable.
    function clearAll(): void {
        historyModel.clear(NotificationManager.Notifications.ClearExpired);
        // Backwards, closing group rows (which closes their children, see
        // Notifications::close) and standalone rows, so removals never
        // shift rows still to be visited.
        for (let row = historyModel.count - 1; row >= 0; --row) {
            const idx = historyModel.index(row, 0);
            if (historyModel.data(idx, NotificationManager.Notifications.IsInGroupRole)) {
                continue;
            }
            if (historyModel.data(idx, NotificationManager.Notifications.IsGroupRole)
                    || historyModel.data(idx, NotificationManager.Notifications.ClosableRole)) {
                historyModel.close(idx);
            }
        }
    }

    function closeNotification(row: int): void {
        historyModel.close(historyModel.index(row, 0));
    }

    function activateNotification(row: int): void {
        const idx = historyModel.index(row, 0);
        if (historyModel.data(idx, NotificationManager.Notifications.HasDefaultActionRole)) {
            historyModel.invokeDefaultAction(idx);
        }
    }

    function markAllRead(): void {
        // as the notifications applet does when its popup closes
        historyModel.lastRead = undefined; // reset to now
    }
    //END

    //BEGIN Do not disturb (Globals.qml)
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

    onCurrentDateTimeChanged: dndClock = Date.now()

    function setDnd(enable: bool): void {
        if (enable) {
            const date = new Date();
            date.setFullYear(date.getFullYear() + 1);
            notificationSettings.notificationsInhibitedUntil = date;
            notificationSettings.save();
        } else {
            notificationSettings.notificationsInhibitedUntil = undefined;
            notificationSettings.revokeApplicationInhibitions();
            notificationSettings.screensMirrored = false;
            notificationSettings.save();
        }
        dndClock = Date.now();
    }
    //END
}
