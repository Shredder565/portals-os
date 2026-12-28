/*
 * tz.c - kernel32's time zone functions. The machine's zone comes from the kernel (kernel/time_sys.c), the rules of the
 * other zones and years from ../tz.h. A NULL zone, and a DYNAMIC_TIME_ZONE_INFORMATION whose key is known, means the rules
 * of the year in question; a TIME_ZONE_INFORMATION means its own rules in every year. Local times that occur twice are
 * taken as daylight time, as Windows does it.
 * Also for the C runtime (src/user/ucrt.c: localtime, mktime): tz_bias_utc, tz_bias_local, tz_names.
 */
#include "../../../src/user/user.h"
#include "../tz.h"

typedef int BOOL;
typedef u32 DWORD;
USER_SYSCALL(nls_time, 0x1E20);
_Static_assert(NLS_TIME_SYS == 0x1E20, "time system call number");
void ft_to_st(u64 ft, tz_systime *st);                               /* k32x.c */
BOOL WINAPI SystemTimeToFileTime(const tz_systime *st, u64 *ft);
static BOOL fail(DWORD e) { TEB_LAST_ERROR(teb()) = e; return 0; }

/* the machine's zone, asked for again when its offset in KUSER_SHARED_DATA changed or after a second */
static struct { tz_dyn d; int zone; s64 bias; u32 at; } mine;
static ulock_t lk;
static s64 page_bias(void)
{
    const volatile u32 *k = (const volatile u32 *)0x7FFE0020;
    for (;;) { u32 hi = k[1], lo = k[0]; if (hi == k[2]) return (s64)((u64)hi << 32 | lo); }
}
static int my_zone(tz_dyn *out, int fresh)                           /* -> index of the zone if its rules change with the years, -1 */
{
    ulock(&lk);
    u32 now = (u32)tick_ms();
    s64 b = page_bias();
    if (fresh || !mine.at || now - mine.at > 1000 || b != mine.bias) {
        KCALL(nls_time, NT_TZ_GET, KA(&mine.d), 0);
        mine.zone = mine.d.key[0] && !mine.d.no_dst ? tz_find(mine.d.key) : -1;
        mine.bias = b; mine.at = now ? now : 1;
    }
    if (out) *out = mine.d;
    int z = mine.zone;
    uunlock(&lk);
    return z;
}
s32 tz_bias_utc(s64 ft, int *id) { tz_dyn d; int z = my_zone(&d, 0); return z >= 0 ? tz_zone_bias_at(z, ft, 0, id) : tz_bias_at(&d.i, ft, 0, id); }
s32 tz_bias_local(s64 ft, int *id) { tz_dyn d; int z = my_zone(&d, 0); return z >= 0 ? tz_zone_bias_at(z, ft, 1, id) : tz_bias_at(&d.i, ft, 1, id); }
/* for mktime: the offset at a local time, and what standard and daylight time are in that year */
s32 tz_local_choices(s64 ft, s32 *std, s32 *day, int *id)
{
    tz_dyn d;
    int z = my_zone(&d, 0);
    if (z >= 0) tz_fill(z, tz_year_of(ft), &d.i);
    *std = d.i.bias + d.i.std_bias;
    *day = d.i.day_date.month ? d.i.bias + d.i.day_bias : *std - 60;
    return tz_bias_at(&d.i, ft, 1, id);
}
u64 tz_local_to_utc(u64 ft) { return (u64)((s64)ft + tz_bias_local((s64)ft, NULL) * TZ_MIN); }
void tz_names(s32 *bias, s32 *dst, char std[64], char day[64])       /* of the current year; UTF-8 */
{
    tz_dyn d;
    my_zone(&d, 1);
    *bias = d.i.bias + d.i.std_bias; *dst = d.i.std_date.month ? d.i.day_bias - d.i.std_bias : 0;
    std[utf16_to_utf8(d.i.std_name, wcslen(d.i.std_name), std, 63)] = 0;
    day[utf16_to_utf8(d.i.day_name, wcslen(d.i.day_name), day, 63)] = 0;
}

static DWORD WINAPI GetDynamicTimeZoneInformation(tz_dyn *o)
{
    if (!o) { fail(87); return 0xFFFFFFFF; }
    int id;
    my_zone(o, 1);
    tz_bias_at(&o->i, (s64)filetime_now(), 0, &id);
    return (DWORD)id;
}
static DWORD WINAPI GetTimeZoneInformation(tz_info *o)
{
    tz_dyn d;
    if (!o) { fail(87); return 0xFFFFFFFF; }
    DWORD id = GetDynamicTimeZoneInformation(&d);
    *o = d.i;
    return id;
}
static BOOL set_zone(const tz_dyn *d) { u64 e = KCALL(nls_time, NT_TZ_SET, KA(d), 0); mine.at = 0; return e ? fail((DWORD)e) : 1; }
static BOOL WINAPI SetDynamicTimeZoneInformation(const tz_dyn *d) { return d ? set_zone(d) : fail(87); }
static BOOL WINAPI SetTimeZoneInformation(const tz_info *t)
{
    if (!t) return fail(87);
    tz_dyn d;
    memset(&d, 0, sizeof d);
    d.i = *t;
    /* one of ours, unchanged? Then with the rules of all years */
    int z = tz_find(t->std_name);
    if (z >= 0) {
        tz_info i;
        tz_fill(z, tz_year_of((s64)filetime_now()), &i);
        if (i.bias == t->bias && (!t->day_date.month || (!memcmp(&i.day_date, &t->day_date, 16) && !memcmp(&i.std_date, &t->std_date, 16) && i.day_bias == t->day_bias)) &&
            (t->day_date.month || !i.day_date.month)) tz_text(d.key, tz_zones[z].key, 128);
    }
    return set_zone(&d);
}
static DWORD WINAPI EnumDynamicTimeZoneInformation(DWORD i, tz_dyn *o)
{
    if (!o) return 87;
    if (i >= (DWORD)TZ_ZONES) return 259;
    memset(o, 0, sizeof *o);
    tz_fill((int)i, tz_year_of((s64)filetime_now()), &o->i);
    tz_text(o->key, tz_zones[i].key, 128);
    return 0;
}
static DWORD WINAPI GetDynamicTimeZoneInformationEffectiveYears(const tz_dyn *d, DWORD *first, DWORD *last)
{
    int z = d ? tz_find(d->key) : -1;
    if (!d || !first || !last) return 87;
    if (z < 0 || tz_zones[z].count < 2) return 2;                    /* ERROR_FILE_NOT_FOUND: the same rules always */
    *first = 2000; *last = 2030;
    return 0;
}
/* the zone a caller means: rules for the year of a local or UTC time */
static int zone_of(const tz_dyn *d, tz_info *i)                      /* index, or -1 and *i */
{
    tz_dyn m;
    if (!d) { int z = my_zone(&m, 0); *i = m.i; return z; }
    *i = d->i;
    return d->key[0] && !d->no_dst ? tz_find(d->key) : -1;
}
static BOOL WINAPI GetTimeZoneInformationForYear(u16 year, const tz_dyn *d, tz_info *o)
{
    if (!o || year < 1601 || year > 30827) return fail(87);
    int z = zone_of(d, o);
    if (z >= 0) tz_fill(z, year, o);
    return 1;
}
static BOOL shift(int z, const tz_info *i, const tz_systime *in, tz_systime *out, int from_local)
{
    u64 ft;
    if (!in || !out) return fail(87);
    if (!SystemTimeToFileTime(in, &ft)) return 0;
    s32 b = z >= 0 ? tz_zone_bias_at(z, (s64)ft, from_local, NULL) : tz_bias_at(i, (s64)ft, from_local, NULL);
    s64 r = (s64)ft + (from_local ? b : -b) * TZ_MIN;
    if (r < 0) return fail(87);
    ft_to_st((u64)r, out);
    return 1;
}
static BOOL WINAPI SystemTimeToTzSpecificLocalTimeEx(const tz_dyn *d, const tz_systime *u, tz_systime *l) { tz_info i; int z = zone_of(d, &i); return shift(z, &i, u, l, 0); }
static BOOL WINAPI TzSpecificLocalTimeToSystemTimeEx(const tz_dyn *d, const tz_systime *l, tz_systime *u) { tz_info i; int z = zone_of(d, &i); return shift(z, &i, l, u, 1); }
static BOOL WINAPI SystemTimeToTzSpecificLocalTime(const tz_info *t, const tz_systime *u, tz_systime *l) { return t ? shift(-1, t, u, l, 0) : SystemTimeToTzSpecificLocalTimeEx(NULL, u, l); }
static BOOL WINAPI TzSpecificLocalTimeToSystemTime(const tz_info *t, const tz_systime *l, tz_systime *u) { return t ? shift(-1, t, l, u, 1) : TzSpecificLocalTimeToSystemTimeEx(NULL, l, u); }

/* ---- for Settings and the first-start screen: the zones with their labels, and the clock's settings ---- */
static int WINAPI PortalsTimeZone(int i, const char **key, const char **label, const char **iana)     /* how many there are */
{
    if (i >= 0 && i < TZ_ZONES) { if (key) *key = tz_zones[i].key; if (label) *label = tz_zones[i].label; if (iana) *iana = tz_zones[i].iana; }
    return TZ_ZONES;
}
static u64 WINAPI PortalsClock(u32 op, u64 a) { return op >= NT_RTC && op <= NT_NTP_NOW ? KCALL(nls_time, op, a, 0) : 87; }     /* ../tz.h NT_* */

#define E(f) { #f, (void *)f }
static const export_t tz_exports[] = {
    E(GetTimeZoneInformation), E(SetTimeZoneInformation), E(GetDynamicTimeZoneInformation), E(SetDynamicTimeZoneInformation), E(EnumDynamicTimeZoneInformation),
    E(GetDynamicTimeZoneInformationEffectiveYears), E(GetTimeZoneInformationForYear), E(SystemTimeToTzSpecificLocalTime), E(TzSpecificLocalTimeToSystemTime),
    E(SystemTimeToTzSpecificLocalTimeEx), E(TzSpecificLocalTimeToSystemTimeEx), E(PortalsTimeZone), E(PortalsClock),
    { NULL, NULL }
};
USER_DLL(tz, "kernel32.dll", tz_exports);
static const export_t tz_advapi[] = { E(EnumDynamicTimeZoneInformation), E(GetDynamicTimeZoneInformationEffectiveYears), { NULL, NULL } };
USER_DLL(tz_adv, "advapi32.dll", tz_advapi);
