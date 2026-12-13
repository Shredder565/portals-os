// Portals shell stand-in for PlasmaCalendar.Calendar (plasma-workspace components/calendar/
// calendar.h): same properties / invokables; daysModel is a ListModel with
// the DaysModel roles the applet uses (dayNumber, monthNumber, yearNumber,
// isCurrent = belongs to the displayed month, containsEventItems).
import QtQuick

QtObject {
    id: cal

    property date displayedDate
    property date today
    property int days: 7
    property int weeks: 6
    property int firstDayOfWeek: Qt.locale().firstDayOfWeek
    property int types: 0
    readonly property int year: displayedDate.getFullYear()
    readonly property int month: displayedDate.getMonth() + 1
    readonly property string monthName: Qt.locale().standaloneMonthName(displayedDate.getMonth(), Locale.LongFormat)
    readonly property string errorMessage: ""
    property ListModel daysModel: ListModel {}
    // days with events (day-of-month numbers); none without a calendar backend
    property var eventDays: []

    property bool _hasDisplayed: false

    onTodayChanged: {
        if (!_hasDisplayed && !isNaN(today.getTime())) {
            _hasDisplayed = true;
            displayedDate = today;
        }
    }
    onDisplayedDateChanged: _rebuild()
    onFirstDayOfWeekChanged: _rebuild()

    function _rebuild() {
        if (isNaN(displayedDate.getTime())) return;
        const first = new Date(displayedDate.getFullYear(), displayedDate.getMonth(), 1);
        const before = (first.getDay() - firstDayOfWeek + 7) % 7;
        const start = new Date(first.getFullYear(), first.getMonth(), 1 - before);
        daysModel.clear();
        for (let i = 0; i < days * weeks; ++i) {
            const d = new Date(start.getFullYear(), start.getMonth(), start.getDate() + i);
            const current = d.getMonth() === first.getMonth();
            daysModel.append({
                dayNumber: d.getDate(), monthNumber: d.getMonth() + 1, yearNumber: d.getFullYear(),
                isCurrent: current, containsEventItems: current && eventDays.indexOf(d.getDate()) >= 0,
                containsMajorEventItems: false, containsMinorEventItems: false
            });
        }
    }

    function _shift(months) {
        const d = new Date(displayedDate.getFullYear(), displayedDate.getMonth() + months, 1);
        displayedDate = d;
    }
    function nextMonth() { _shift(1); }
    function previousMonth() { _shift(-1); }
    function nextYear() { _shift(12); }
    function previousYear() { _shift(-12); }
    function resetToToday() { displayedDate = today; }
    function goToMonth(m) { displayedDate = new Date(displayedDate.getFullYear(), m - 1, 1); }
    function goToYear(y) { displayedDate = new Date(y, displayedDate.getMonth(), 1); }
    function currentWeek() { return 0; }
    function dayName(weekday) { return Qt.locale().dayName(weekday, Locale.ShortFormat); }
}
