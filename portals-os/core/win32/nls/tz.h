/*
 * tz.h - time zones under their Windows names, for the kernel (kernel/time_sys.c) and for programs (user/tz.c). The data is
 * tzdata.inc, made from the IANA time zone database by tools/gen_tz.py: for every zone the rules of each year.
 */
#ifndef PORTALS_NLS_TZ_H
#define PORTALS_NLS_TZ_H

typedef struct { u8 month, wday, week; s16 minute; } tz_rule;         /* the week-th wday (5: the last) of month, minutes of the day; month 0: none */
typedef struct { u16 year; s16 bias, dst; tz_rule day, std; } tz_run; /* from this year on: UTC = local + bias; daylight saving adds dst minutes from `day` to `std` */
typedef struct { const char *key, *label, *iana; u16 first, count; } tz_zone;
#include "tzdata.inc"
#define TZ_ZONES ((int)(sizeof tz_zones / sizeof tz_zones[0]))

typedef struct { u16 year, month, wday, day, hour, minute, second, ms; } tz_systime;
typedef struct { s32 bias; wchar std_name[32]; tz_systime std_date; s32 std_bias; wchar day_name[32]; tz_systime day_date; s32 day_bias; } tz_info;      /* TIME_ZONE_INFORMATION */
typedef struct { tz_info i; wchar key[128]; u8 no_dst, pad[3]; } tz_dyn;                                                                               /* DYNAMIC_TIME_ZONE_INFORMATION */
_Static_assert(sizeof(tz_info) == 172 && sizeof(tz_dyn) == 432, "Windows' layout");

/* system call NLS_TIME_SYS (op, a, b) */
#define NLS_TIME_SYS 0x1E20
enum { NT_TZ_GET,          /* (tz_dyn *) -> 0: the machine's time zone, rules of this year */
       NT_TZ_SET,          /* (const tz_dyn *): with a key that is known, or rules of its own; SeTimeZonePrivilege */
       NT_RTC,             /* (0 ask, 1 the board's clock has local time, 2 it has UTC): -> 1 local, 2 UTC; to change it: SeSystemtimePrivilege */
       NT_NTP_STATUS,      /* (nt_ntp *) */
       NT_NTP_ENABLE,      /* (0 / 1): SeSystemtimePrivilege */
       NT_NTP_NOW };       /* synchronise soon: SeSystemtimePrivilege */
typedef struct { u32 enabled, state; s64 last_sync, last_offset_us; u64 count; char server[64]; } nt_ntp;     /* state: 0 off, 1 no network, 2 waiting, 3 synchronised, 4 the last try failed */

static inline int tz_leap(int y) { return (y % 4 == 0 && y % 100) || y % 400 == 0; }
static inline s64 tz_days(int y, int m, int d)                       /* since 1 January 1601 */
{
    y -= m <= 2;
    s64 era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 584694 + 0;
}
static inline int tz_year_of(s64 ft)                                 /* FILETIME units -> its year */
{
    s64 z = ft / 864000000000ll + 584694, era = z / 146097, doe = z - era * 146097;
    s64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    return (int)(yoe + era * 400 + (doy >= 306));
}
/* a rule in a year, as local FILETIME units */
static inline s64 tz_when(const tz_systime *r, int year)
{
    static const u8 len[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int m = r->month ? r->month : 1, day = r->day;
    if (!r->year) {                                                  /* the day-th wday of the month */
        s64 first = tz_days(year, m, 1);
        int wd = (int)((first + 1) % 7), last = len[m - 1] + (m == 2 && tz_leap(year));       /* 1 January 1601 was a Monday */
        day = 1 + (r->wday - wd + 7) % 7 + 7 * ((r->day ? r->day : 1) - 1);
        while (day > last) day -= 7;
    }
    return ((((tz_days(year, m, day) * 24 + r->hour) * 60 + r->minute) * 60 + r->second) * 1000 + r->ms) * 10000;
}
#define TZ_MIN 600000000ll
/* the offset (UTC - local, minutes) that a zone has at a time; *id: 0 no daylight saving, 1 standard, 2 daylight time.
 * local: t is local time (a time that occurs twice: daylight time, like Windows; one that is left out: daylight time) */
static inline s32 tz_bias_at(const tz_info *z, s64 t, int local, int *id)
{
    if (!z->std_date.month || !z->day_date.month) { if (id) *id = 0; return z->bias; }
    s32 sb = z->bias + z->std_bias, db = z->bias + z->day_bias;
    s64 l = local ? t : t - sb * TZ_MIN;
    int y = tz_year_of(l);
    s64 on = tz_when(&z->day_date, y), off = tz_when(&z->std_date, y);
    int in;
    if (local) in = on < off ? l >= on && l < off : l >= on || l < off;
    else {
        on += sb * TZ_MIN; off += db * TZ_MIN;
        in = on < off ? t >= on && t < off : t >= on || t < off;
    }
    if (id) *id = in ? 2 : 1;
    return in ? db : sb;
}

static inline int tz_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static inline int tz_find(const wchar *key)                          /* index of a zone, -1 */
{
    for (int i = 0; i < TZ_ZONES; i++) {
        const char *k = tz_zones[i].key;
        int n = 0;
        while (k[n] && tz_lower(key[n]) == tz_lower((u8)k[n])) n++;
        if (!k[n] && !key[n]) return i;
    }
    return -1;
}
static inline void tz_text(wchar *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = (u8)s[i]; for (; i < max; i++) d[i] = 0; }
static inline void tz_rule_out(const tz_rule *r, tz_systime *o)
{
    memset(o, 0, sizeof *o);
    if (!r->month) return;
    o->month = r->month; o->wday = r->wday; o->day = r->week; o->hour = (u16)(r->minute / 60); o->minute = (u16)(r->minute % 60);
}
static inline void tz_daylight_name(const char *key, char *o, size_t n)      /* "X Standard Time" -> "X Daylight Time" */
{
    size_t k = 0;
    for (; key[k] && k < n - 1; k++) o[k] = key[k];
    o[k] = 0;
    if (k > 14 && !memcmp(o + k - 13, "Standard Time", 13)) memcpy(o + k - 13, "Daylight Time", 13);
}
static inline void tz_fill(int zone, int year, tz_info *o)
{
    const tz_zone *z = &tz_zones[zone];
    const tz_run *r = &tz_runs[z->first];
    for (int i = 1; i < z->count && tz_runs[z->first + i].year <= year; i++) r = &tz_runs[z->first + i];
    char d[64];
    memset(o, 0, sizeof *o);
    tz_daylight_name(z->key, d, sizeof d);
    int utc = !strcmp(z->key, "UTC");
    tz_text(o->std_name, utc ? "Coordinated Universal Time" : z->key, 32); tz_text(o->day_name, utc ? "Coordinated Universal Time" : d, 32);
    o->bias = r->bias;
    if (r->day.month) { o->day_bias = -r->dst; tz_rule_out(&r->day, &o->day_date); tz_rule_out(&r->std, &o->std_date); }
}
/* of a zone at a time, with the rules of the right year */
static inline s32 tz_zone_bias_at(int zone, s64 t, int local, int *id)
{
    tz_info i;
    int y = tz_year_of(t);
    tz_fill(zone, y, &i);
    if (!local) { int ly = tz_year_of(t - i.bias * TZ_MIN); if (ly != y) tz_fill(zone, ly, &i); }
    return tz_bias_at(&i, t, local, id);
}
#endif
