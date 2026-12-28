/* tzone.c - time zones with daylight saving: the kernel32 functions, the C runtime and the registry agree, and agree with
 * what the IANA database says (the expected numbers were computed with Python's zoneinfo). Sets the machine's zone. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <time.h>
#include <stdlib.h>
#include "t.h"
#ifdef NO_IMPLIB                                         /* mingw-w64's i386 import library has not got it */
static DWORD WINAPI enum_dtz(DWORD i, DYNAMIC_TIME_ZONE_INFORMATION *d)
{
    return ((DWORD (WINAPI *)(DWORD, DYNAMIC_TIME_ZONE_INFORMATION *))GetProcAddress(GetModuleHandleA("advapi32.dll"), "EnumDynamicTimeZoneInformation"))(i, d);
}
#define EnumDynamicTimeZoneInformation enum_dtz
#endif

static const struct { const wchar_t *zone; long long utc; int offset, dst; } at[] = {     /* UTC seconds -> minutes east of UTC */
    { L"W. Europe Standard Time", 1774745999, 60, 0 }, { L"W. Europe Standard Time", 1774746000, 120, 1 },       /* 2026-03-29 01:00 UTC */
    { L"W. Europe Standard Time", 1792889999, 120, 1 }, { L"W. Europe Standard Time", 1792890000, 60, 0 },       /* 2026-10-25 01:00 UTC */
    { L"Eastern Standard Time", 1772953199, -300, 0 }, { L"Eastern Standard Time", 1772953200, -240, 1 },        /* 2026-03-08 07:00 UTC */
    { L"Eastern Standard Time", 1143957600, -300, 0 }, { L"Eastern Standard Time", 1143961200, -240, 1 },        /* 2006-04-02: the rules before 2007 */
    { L"AUS Eastern Standard Time", 1767225600, 660, 1 }, { L"AUS Eastern Standard Time", 1782864000, 600, 0 },  /* the southern half */
    { L"India Standard Time", 1767225600, 330, 0 }, { L"Nepal Standard Time", 1767225600, 345, 0 },
    { L"Russian Standard Time", 1288000000, 240, 1 }, { L"Russian Standard Time", 1330000000, 240, 0 }, { L"Russian Standard Time", 1420070400, 180, 0 },
    { L"Lord Howe Standard Time", 1767225600, 660, 1 }, { L"Lord Howe Standard Time", 1782864000, 630, 0 },      /* half an hour of daylight saving */
    { L"Tokyo Standard Time", 1782864000, 540, 0 }, { L"UTC", 1782864000, 0, 0 },
};
static int find(const wchar_t *key, DYNAMIC_TIME_ZONE_INFORMATION *d)
{
    for (DWORD i = 0; EnumDynamicTimeZoneInformation(i, d) == ERROR_SUCCESS; i++) if (!wcscmp(d->TimeZoneKeyName, key)) return 1;
    return 0;
}
static ULONGLONG ft(long long s) { return (ULONGLONG)(s + 11644473600LL) * 10000000; }

int main(void)
{
    DYNAMIC_TIME_ZONE_INFORMATION was, d, now;
    TIME_ZONE_INFORMATION t, y;
    GetDynamicTimeZoneInformation(&was);
    int n = 0;
    while (EnumDynamicTimeZoneInformation((DWORD)n, &d) == ERROR_SUCCESS) n++;
    CHECK(n > 130);
    for (int i = 0; i < (int)(sizeof at / sizeof at[0]); i++) {
        if (!find(at[i].zone, &d)) { printf("  no zone %ls\n", at[i].zone); CHECK(0); continue; }
        ULONGLONG u = ft(at[i].utc), l;
        SYSTEMTIME su, sl, back;
        FileTimeToSystemTime((FILETIME *)&u, &su);
        CHECK(SystemTimeToTzSpecificLocalTimeEx(&d, &su, &sl));
        SystemTimeToFileTime(&sl, (FILETIME *)&l);
        int got = (int)((LONGLONG)(l - u) / 600000000);
        if (got != at[i].offset) printf("  %ls at %lld: %d, not %d\n", at[i].zone, at[i].utc, got, at[i].offset);
        CHECK(got == at[i].offset);
        CHECK(TzSpecificLocalTimeToSystemTimeEx(&d, &sl, &back) && (!memcmp(&su, &back, sizeof su) || at[i].utc == 1792890000));       /* (that one occurs twice) */
        /* the whole machine, and the C runtime */
        CHECK(SetDynamicTimeZoneInformation(&d));
        _tzset();
        time_t c = at[i].utc, r;
        struct tm *m = localtime(&c), k = *m;
        CHECK(m->tm_hour == sl.wHour && m->tm_min == sl.wMinute && m->tm_mday == sl.wDay && m->tm_isdst == at[i].dst);
        r = mktime(&k);
        if (r != c) printf("  mktime %ls: %lld, not %lld\n", at[i].zone, (long long)r, (long long)c);
        CHECK(r == c);
        char z[80];
        strftime(z, sizeof z, "%z", m);
        CHECK(atoi(z) == at[i].offset / 60 * 100 + at[i].offset % 60);
    }
    /* a time that is left out, one that occurs twice, and tm_isdst given */
    find(L"W. Europe Standard Time", &d);
    SetDynamicTimeZoneInformation(&d);
    _tzset();
    struct tm g = { .tm_year = 126, .tm_mon = 2, .tm_mday = 29, .tm_hour = 2, .tm_min = 30, .tm_isdst = -1 };
    CHECK(mktime(&g) == 1774744200 && g.tm_hour == 1);
    struct tm w = { .tm_year = 126, .tm_mon = 9, .tm_mday = 25, .tm_hour = 2, .tm_min = 30, .tm_isdst = 1 }, w0 = w;
    w0.tm_isdst = 0;
    CHECK(mktime(&w) == 1792888200 && mktime(&w0) == 1792891800);
    CHECK(!strcmp(_tzname[0], "W. Europe Standard Time") && !strcmp(_tzname[1], "W. Europe Daylight Time") && _timezone == -3600 && _daylight == 1);
    /* TIME_ZONE_INFORMATION: names, rules, the year's own rules */
    DWORD id = GetTimeZoneInformation(&t);
    SYSTEMTIME lt, ut;
    GetSystemTime(&ut); GetLocalTime(&lt);
    CHECK((id == 1 || id == 2) && t.Bias == -60 && t.DaylightBias == -60 && t.StandardDate.wMonth == 10 && t.StandardDate.wDay == 5 && t.StandardDate.wHour == 3 && t.DaylightDate.wMonth == 3 && t.DaylightDate.wHour == 2);
    CHECK((lt.wHour + 24 - ut.wHour) % 24 == (id == 2 ? 2 : 1) || (lt.wHour + 25 - ut.wHour) % 24 == (id == 2 ? 2 : 1));
    find(L"Eastern Standard Time", &d);
    CHECK(GetTimeZoneInformationForYear(2006, &d, &y) && y.DaylightDate.wMonth == 4 && y.StandardDate.wMonth == 10);
    CHECK(GetTimeZoneInformationForYear(2020, &d, &y) && y.DaylightDate.wMonth == 3 && y.DaylightDate.wDay == 2 && y.StandardDate.wMonth == 11 && y.StandardDate.wDay == 1);
    /* the registry, as programs read it (.NET, Go, Java) */
    BYTE tzi[64];
    WCHAR s[128];
    DWORD cb = sizeof tzi, first = 0;
#define ZK L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones\\W. Europe Standard Time"
    CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, ZK, L"TZI", RRF_RT_REG_BINARY, NULL, tzi, &cb) && cb == 44 && *(LONG *)tzi == -60 && *(LONG *)(tzi + 8) == -60);
    cb = sizeof s;
    CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, ZK, L"Dlt", RRF_RT_REG_SZ, NULL, s, &cb) && !wcscmp(s, L"W. Europe Daylight Time"));
    cb = 4;
    CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones\\Eastern Standard Time\\Dynamic DST", L"FirstEntry", RRF_RT_REG_DWORD, NULL, &first, &cb) && first == 2000);
    cb = sizeof s;
    CHECK(!RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation", L"TimeZoneKeyName", RRF_RT_REG_SZ, NULL, s, &cb) && !wcscmp(s, L"W. Europe Standard Time"));
    /* a program's own rules, and daylight saving switched off */
    ZeroMemory(&t, sizeof t);
    t.Bias = 90; wcscpy(t.StandardName, L"Mine");
    CHECK(SetTimeZoneInformation(&t) && GetTimeZoneInformation(&y) == TIME_ZONE_ID_UNKNOWN && y.Bias == 90 && !wcscmp(y.StandardName, L"Mine"));
    find(L"W. Europe Standard Time", &d);
    d.DynamicDaylightTimeDisabled = TRUE;
    CHECK(SetDynamicTimeZoneInformation(&d) && GetDynamicTimeZoneInformation(&now) == TIME_ZONE_ID_UNKNOWN && now.DynamicDaylightTimeDisabled && now.Bias == -60);
    t.Bias = 5000;
    CHECK(!SetTimeZoneInformation(&t));
    /* TZ in the environment */
    _putenv("TZ=EST5EDT");
    _tzset();
    time_t c = 1782864000;
    CHECK(localtime(&c)->tm_hour == 20 && _timezone == 18000 && !strcmp(_tzname[1], "EDT"));
    SetDynamicTimeZoneInformation(&was);
    DONE("tzone");
}
