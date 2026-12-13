/*
 * fsutil.c - names and times shared by the file systems: UTF-8/UTF-16,
 * Windows-style case-insensitive compare, DOS <-> FILETIME.
 */
#include "fs.h"

u32 utf8_next(const char **s)
{
    const u8 *p = (const u8 *)*s;
    u32 c = *p++;
    if (!c) return 0;
    int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (more) c &= 0x3F >> more;
    while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
    *s = (const char *)p;
    return c;
}

int utf8_put(u32 c, char *o)
{
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) { o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | ((c >> 6) & 0x3F)); o[2] = (char)(0x80 | (c & 0x3F)); return 3; }
    o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((c >> 6) & 0x3F)); o[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

int utf16_to_utf8z(const wchar *s, int n, char *out, int size)
{
    int o = 0;
    for (int i = 0; i < n; i++) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        char tmp[4];
        int k = utf8_put(c, tmp);
        if (o + k >= size) break;
        memcpy(out + o, tmp, (size_t)k);
        o += k;
    }
    out[o] = 0;
    return o;
}

int utf8_to_utf16z(const char *s, wchar *out, int max)
{
    int n = 0;
    for (u32 c; (c = utf8_next(&s)); ) {
        if (n + (c >= 0x10000 ? 2 : 1) > max) return -1;
        if (c >= 0x10000) { c -= 0x10000; out[n++] = (wchar)(0xD800 + (c >> 10)); out[n++] = (wchar)(0xDC00 + (c & 0x3FF)); }
        else out[n++] = (wchar)c;
    }
    if (n < max) out[n] = 0;
    return n;
}

/* Upper case like Windows for the common alphabets (Latin, Greek, Cyrillic). */
u32 fs_upcase(u32 c)
{
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c < 0xE0) return c;
    if (c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (c >= 0x100 && c <= 0x17F) {                   /* Latin Extended-A: pairs */
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c : c - 1;
        if (c == 0x131 || c == 0x138 || c == 0x149 || c == 0x17F) return c;
        return (c & 1) ? c - 1 : c;
    }
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;   /* Greek */
    if (c >= 0x430 && c <= 0x44F) return c - 32;                 /* Cyrillic */
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}

int fs_name_eq(const char *a, const char *b)
{
    for (;;) {
        u32 x = utf8_next(&a), y = utf8_next(&b);
        if (fs_upcase(x) != fs_upcase(y)) return 0;
        if (!x) return 1;
    }
}

/* ---- times. DOS: local time, 2 s steps, 1980-2107. We treat it as UTC. --- */
#define DAYS_1601_TO_1970 134774ull
#define TICKS_PER_DAY     864000000000ull

static long long days_from_civil(int y, int m, int d)       /* days since 1970-01-01 */
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static void civil_from_days(long long z, int *y, int *m, int *d)
{
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

u64 dos_to_filetime(u16 date, u16 time, u8 tenths)
{
    if (!date) return 0;
    int y = 1980 + (date >> 9), m = (date >> 5) & 15, d = date & 31;
    if (m < 1 || m > 12 || d < 1) return 0;
    u64 days = (u64)(days_from_civil(y, m, d) + (long long)DAYS_1601_TO_1970);
    u64 secs = (u64)(time >> 11) * 3600 + ((time >> 5) & 63) * 60 + (time & 31) * 2;
    return days * TICKS_PER_DAY + secs * 10000000ull + (u64)tenths * 100000ull;
}

void filetime_to_dos(u64 ft, u16 *date, u16 *time, u8 *tenths)
{
    long long days = (long long)(ft / TICKS_PER_DAY) - (long long)DAYS_1601_TO_1970;
    u64 rest = ft % TICKS_PER_DAY, secs = rest / 10000000ull;
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    if (y < 1980) { y = 1980; m = 1; d = 1; secs = 0; rest = 0; }
    if (y > 2107) y = 2107;
    *date = (u16)((y - 1980) << 9 | m << 5 | d);
    *time = (u16)((secs / 3600) << 11 | ((secs / 60) % 60) << 5 | (secs % 60) / 2);
    if (tenths) *tenths = (u8)((secs & 1) * 100 + (rest % 10000000ull) / 100000ull);
}
