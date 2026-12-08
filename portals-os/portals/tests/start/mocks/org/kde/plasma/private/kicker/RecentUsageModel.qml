// MOCK of Kicker.RecentUsageModel.
import QtQuick

AppsModel {
    description: "Recent"
    property int ordering: 0
    property int shownItems: 0
    Component.onCompleted: {
        const docs = [
            ["Budget 2026.ods", "x-office-spreadsheet", "Yesterday at 18:02"],
            ["Trip to Lisbon.odt", "x-office-document", "Monday"],
            ["IMG_2041.jpg", "image-x-generic", "2 days ago"],
            ["Portals notes.md", "text-x-generic", "Last week"],
            ["invoice-0423.pdf", "application-pdf", "Last week"],
            ["Autumn wallpaper.png", "image-x-generic", "Nov 30"]
        ];
        for (const d of docs)
            append({ display: d[0], decoration: d[1], description: d[2], favoriteId: "", group: "",
                     url: "file:///home/user/" + d[0], hasActionList: false, actionList: [] });
    }
}
