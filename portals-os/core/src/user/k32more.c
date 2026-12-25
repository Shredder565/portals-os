/*
 * k32more.c - more of kernel32: dates and times as text, MS-DOS times,
 * locale enumeration, modules of a process (psapi), processor information,
 * error reporting flags, volumes, snapshots of the own process, PathCch, and
 * a small dbghelp (symbols are not read: names are "not found").
 */
#include "user.h"
#include "files.h"
#include "kio.h"

typedef int BOOL;
typedef u32 DWORD;
typedef void *HANDLE;
#define E_PARAM 87
#define E_SMALL 122
#define E_NOTSUP 50
static BOOL fail(DWORD e) { TEB_LAST_ERROR(teb()) = e; return 0; }
static void *k32(const char *name) { return find_export(find_dll("kernel32.dll"), name); }
static void put8(wchar *d, const char *s) { while ((*d++ = (u8)*s++)) { } }

typedef struct { u16 y, mo, wd, d, h, mi, s, ms; } SYSTIME;

/* ==== dates and times as text ============================================== */
static const char *const mon[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const day[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static int picture(const wchar *p, const SYSTIME *t, wchar *out, int max, int date)
{
    int n = 0;
#define PUT(c) do { if (n < max) out[n] = (wchar)(c); n++; } while (0)
    while (*p) {
        wchar c = *p;
        if (c == '\'') {                       /* quoted text; '' is one quote */
            p++;
            if (*p == '\'') { PUT('\''); p++; continue; }
            while (*p) { if (*p == '\'') { if (p[1] == '\'') p++; else break; } PUT(*p); p++; }
            if (*p) p++;
            continue;
        }
        int k = 1;
        while (p[k] == c) k++;
        char b[40];
        b[0] = 0;
        int known = 1;
        if (date) switch (c) {
            case 'd': if (k <= 2) fmt_snprintf(b, sizeof b, k == 2 ? "%02d" : "%d", t->d); else fmt_snprintf(b, sizeof b, k == 3 ? "%.3s" : "%s", day[t->wd % 7]); break;
            case 'M': if (k <= 2) fmt_snprintf(b, sizeof b, k == 2 ? "%02d" : "%d", t->mo); else fmt_snprintf(b, sizeof b, k == 3 ? "%.3s" : "%s", mon[(t->mo + 11) % 12]); break;
            case 'y': if (k == 1) fmt_snprintf(b, sizeof b, "%d", t->y % 100); else if (k == 2) fmt_snprintf(b, sizeof b, "%02d", t->y % 100); else fmt_snprintf(b, sizeof b, "%04d", t->y); break;
            case 'g': if (k == 2) put8((wchar *)(void *)b, ""), fmt_snprintf(b, sizeof b, "A.D."); break;
            default: known = 0;
        } else switch (c) {
            case 'h': fmt_snprintf(b, sizeof b, k > 1 ? "%02d" : "%d", t->h % 12 ? t->h % 12 : 12); break;
            case 'H': fmt_snprintf(b, sizeof b, k > 1 ? "%02d" : "%d", t->h); break;
            case 'm': fmt_snprintf(b, sizeof b, k > 1 ? "%02d" : "%d", t->mi); break;
            case 's': fmt_snprintf(b, sizeof b, k > 1 ? "%02d" : "%d", t->s); break;
            case 't': fmt_snprintf(b, sizeof b, k > 1 ? "%s" : "%.1s", t->h < 12 ? "AM" : "PM"); break;
            default: known = 0;
        }
        if (!known) { PUT(c); p++; continue; }
        for (const char *q = b; *q; q++) PUT(*q);
        p += k;
    }
    PUT(0);
#undef PUT
    return n;
}
static int fmt_dt(DWORD flags, const SYSTIME *t, const wchar *pic, wchar *out, int n, int date)
{
    SYSTIME now;
    if (n < 0 || (n && !out)) return fail(E_PARAM);
    if (!t) { ((void (WINAPI *)(SYSTIME *))k32("GetLocalTime"))(&now); t = &now; }
    else if (date ? t->mo < 1 || t->mo > 12 || t->d < 1 || t->d > 31 : t->h > 23 || t->mi > 59 || t->s > 59) return fail(E_PARAM);
    if (date) {                                /* the day of the week comes from the date */
        SYSTIME u = *t;
        u64 ft;
        u.h = u.mi = u.s = u.ms = 0;
        if (!((BOOL (WINAPI *)(const SYSTIME *, u64 *))k32("SystemTimeToFileTime"))(&u, &ft)) return 0;
        ((BOOL (WINAPI *)(const u64 *, SYSTIME *))k32("FileTimeToSystemTime"))(&ft, &u);
        now = u;
        t = &now;
    }
    wchar def[40];
    if (!pic) {
        put8(def, date ? flags & 2 ? "dddd, MMMM d, yyyy" : flags & 8 ? "MMMM yyyy" : "M/d/yyyy"
                       : flags & 8 ? flags & 3 ? "HH:mm" : "HH:mm:ss" : flags & 1 ? "h tt" : flags & 2 ? "h:mm tt" : "h:mm:ss tt");
        pic = def;
    }
    int need = picture(pic, t, out, n, date);
    if (n && need > n) return fail(E_SMALL);
    return need;
}
static int WINAPI GetDateFormatW(u32 lc, DWORD f, const SYSTIME *t, const wchar *p, wchar *o, int n) { (void)lc; return fmt_dt(f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatW(u32 lc, DWORD f, const SYSTIME *t, const wchar *p, wchar *o, int n) { (void)lc; return fmt_dt(f, t, p, o, n, 0); }
static int WINAPI GetDateFormatEx(const wchar *lc, DWORD f, const SYSTIME *t, const wchar *p, wchar *o, int n, const wchar *cal) { (void)lc; (void)cal; return fmt_dt(f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatEx(const wchar *lc, DWORD f, const SYSTIME *t, const wchar *p, wchar *o, int n) { (void)lc; return fmt_dt(f, t, p, o, n, 0); }
static int fmt_dt_a(DWORD f, const SYSTIME *t, const char *p, char *o, int n, int date)
{
    wchar wp[128], w[256];
    if (p) wp[utf8_to_utf16(p, strlen(p), wp, 127)] = 0;
    int k = fmt_dt(f, t, p ? wp : NULL, w, 256, date);
    if (!k) return 0;
    int l = (int)utf16_to_utf8(w, (size_t)k - 1, NULL, 0) + 1;
    if (!n) return l;
    if (l > n) return fail(E_SMALL);
    utf16_to_utf8(w, (size_t)k - 1, o, (size_t)n);
    o[l - 1] = 0;
    return l;
}
static int WINAPI GetDateFormatA(u32 lc, DWORD f, const SYSTIME *t, const char *p, char *o, int n) { (void)lc; return fmt_dt_a(f, t, p, o, n, 1); }
static int WINAPI GetTimeFormatA(u32 lc, DWORD f, const SYSTIME *t, const char *p, char *o, int n) { (void)lc; return fmt_dt_a(f, t, p, o, n, 0); }

static BOOL WINAPI FileTimeToDosDateTime(const u64 *ft, u16 *d, u16 *t)
{
    SYSTIME s;
    u64 v = *ft + 19999999;                    /* rounded up to 2 seconds */
    if (!((BOOL (WINAPI *)(const u64 *, SYSTIME *))k32("FileTimeToSystemTime"))(&v, &s)) return 0;
    if (s.y < 1980 || s.y > 2107) return fail(E_PARAM);
    *d = (u16)((s.y - 1980) << 9 | s.mo << 5 | s.d);
    *t = (u16)(s.h << 11 | s.mi << 5 | s.s / 2);
    return 1;
}
static BOOL WINAPI DosDateTimeToFileTime(u16 d, u16 t, u64 *ft)
{
    SYSTIME s = { (u16)(1980 + (d >> 9)), (u16)((d >> 5) & 15), 0, (u16)(d & 31), (u16)(t >> 11), (u16)((t >> 5) & 63), (u16)((t & 31) * 2), 0 };
    return ((BOOL (WINAPI *)(const SYSTIME *, u64 *))k32("SystemTimeToFileTime"))(&s, ft);
}
static BOOL WINAPI GetTimeZoneInformationForYear(u16 year, void *dtz, void *tz)
{
    (void)year; (void)dtz;
    ((DWORD (WINAPI *)(void *))k32("GetTimeZoneInformation"))(tz);
    return 1;
}
static BOOL WINAPI SystemTimeToTzSpecificLocalTimeEx(const void *dtz, const SYSTIME *a, SYSTIME *b) { return ((BOOL (WINAPI *)(const void *, const SYSTIME *, SYSTIME *))k32("SystemTimeToTzSpecificLocalTime"))(dtz, a, b); }
static BOOL WINAPI TzSpecificLocalTimeToSystemTimeEx(const void *dtz, const SYSTIME *a, SYSTIME *b) { return ((BOOL (WINAPI *)(const void *, const SYSTIME *, SYSTIME *))k32("TzSpecificLocalTimeToSystemTime"))(dtz, a, b); }
static BOOL WINAPI GetSystemTimeAdjustment(DWORD *adj, DWORD *inc, BOOL *off) { if (adj) *adj = 156250; if (inc) *inc = 156250; if (off) *off = 1; return 1; }
static BOOL WINAPI SetSystemTimeAdjustment(DWORD adj, BOOL off) { (void)adj; if (off) return 1; return fail(1314); }

/* ==== locales: there is one, en-US ========================================== */
static BOOL WINAPI EnumSystemLocalesW(BOOL (WINAPI *cb)(wchar *), DWORD flags) { wchar s[12]; (void)flags; if (!cb) return fail(E_PARAM); put8(s, "00000409"); cb(s); return 1; }
static BOOL WINAPI EnumSystemLocalesA(BOOL (WINAPI *cb)(char *), DWORD flags) { char s[12]; (void)flags; if (!cb) return fail(E_PARAM); strcpy(s, "00000409"); cb(s); return 1; }
static BOOL WINAPI EnumSystemLocalesEx(BOOL (WINAPI *cb)(wchar *, DWORD, s64), DWORD flags, s64 lp, void *r)
{
    (void)flags; (void)r;
    wchar s[12];
    if (!cb) return fail(E_PARAM);
    put8(s, "");
    if (!cb(s, 1, lp)) return 1;
    put8(s, "en-US");
    cb(s, 1 | 0x20, lp);
    return 1;
}
static int WINAPI ResolveLocaleName(const wchar *in, wchar *out, int n)
{
    (void)in;
    if (n && n < 6) return fail(E_SMALL);
    if (n) put8(out, "en-US");
    return 6;
}
static int WINAPI GetUserGeoID(DWORD cls) { return cls == 16 ? 244 : -1; }      /* United States */
static int WINAPI GetGeoInfoW(int id, DWORD type, wchar *out, int n, u16 lang)
{
    (void)lang;
    const char *s = id != 244 ? NULL : type == 1 ? "244" : type == 2 ? "38.0" : type == 3 ? "-98.5" : type == 4 ? "US" : type == 5 ? "USA" : type == 8 ? "United States" : type == 9 ? "United States" : NULL;
    if (!s) return fail(E_PARAM);
    int l = (int)strlen(s) + 1;
    if (!n) return l;
    if (n < l) return fail(E_SMALL);
    put8(out, s);
    return l;
}
/* a plain number ("-1234.5") with thousands separators and two decimals */
static int WINAPI GetNumberFormatEx(const wchar *lc, DWORD fl, const wchar *v, const void *f, wchar *out, int n)
{
    (void)lc; (void)fl;
    int dec = 2;
    if (f) dec = (int)*(const u32 *)f;
    if (!v || dec < 0 || dec > 9) return fail(E_PARAM);
    char b[160];
    int k = 0, neg = *v == '-', len = 0;
    if (neg) v++;
    while (v[len] >= '0' && v[len] <= '9') len++;
    if (len > 60 || (v[len] && v[len] != '.')) return fail(E_PARAM);
    char dig[80];                              /* the integer part and dec digits, rounded */
    int nd = 0;
    dig[nd++] = '0';
    for (int i = 0; i < len; i++) dig[nd++] = (char)v[i];
    const wchar *fr = v[len] == '.' ? v + len + 1 : v + len;
    for (int i = 0; i < dec; i++) dig[nd++] = *fr ? (char)*fr++ : '0';
    if (*fr >= '5') for (int i = nd - 1; i >= 0; i--) { if (dig[i] == '9') dig[i] = '0'; else { dig[i]++; break; } }
    int ip = nd - dec, st = 0;
    while (st < ip - 1 && dig[st] == '0') st++;
    if (neg) b[k++] = '-';
    for (int i = st; i < ip; i++) { b[k++] = dig[i]; if ((ip - i - 1) % 3 == 0 && i + 1 < ip) b[k++] = ','; }
    if (dec) { b[k++] = '.'; for (int i = ip; i < nd; i++) b[k++] = dig[i]; }
    b[k++] = 0;
    if (!n) return k;
    if (n < k) return fail(E_SMALL);
    put8(out, b);
    return k;
}
static int WINAPI GetNumberFormatW(u32 lc, DWORD fl, const wchar *v, const void *f, wchar *out, int n) { (void)lc; return GetNumberFormatEx(NULL, fl, v, f, out, n); }
static int WINAPI GetCurrencyFormatEx(const wchar *lc, DWORD fl, const wchar *v, const void *f, wchar *out, int n)
{
    wchar b[160];
    int k = GetNumberFormatEx(lc, fl, v, f, b + 1, 159);
    if (!k) return 0;
    if (b[1] == '-') { b[0] = '-'; b[1] = '$'; } else b[0] = '$';
    if (!n) return k + 1;
    if (n < k + 1) return fail(E_SMALL);
    memcpy(out, b, (size_t)(k + 1) * 2);
    return k + 1;
}
static int WINAPI GetCurrencyFormatW(u32 lc, DWORD fl, const wchar *v, const void *f, wchar *out, int n) { (void)lc; return GetCurrencyFormatEx(NULL, fl, v, f, out, n); }

/* ==== modules of a process (the list in its PEB) ============================ */
typedef struct { u64 base; u32 size; u64 entry; wchar path[261]; } modinfo;
static int is_self(HANDLE p) { return p == (HANDLE)~0ull || (u32)sys_get_id((u64)p) == cur->pid; }
static BOOL peek(HANDLE p, u64 at, void *b, u64 n)
{
    if (is_self(p)) { memcpy(b, (void *)at, n); return 1; }
    u64 got = 0;
    return ((BOOL (WINAPI *)(HANDLE, u64, void *, u64, u64 *))k32("ReadProcessMemory"))(p, at, b, n, &got) && got == n;
}
static int mod_nth(HANDLE p, int idx, u64 want, modinfo *m)        /* the idx-th, or the one at base want */
{
    u64 peb = (u64)cur->peb, ldr, head, e;
    if (!is_self(p)) {
        u64 pbi[6];
        typedef u32 (WINAPI *qip_fn)(HANDLE, u32, void *, u32, u32 *);
        qip_fn q = (qip_fn)find_export(find_dll("ntdll.dll"), "NtQueryInformationProcess");
        if (!q || q(p, 0, pbi, 48, NULL)) return 0;
        peb = pbi[1];
    }
    if (!peek(p, peb + 0x18, &ldr, 8) || !ldr) return 0;
    head = ldr + 0x10;                         /* InLoadOrderModuleList */
    if (!peek(p, head, &e, 8)) return 0;
    for (int i = 0; e != head && i < 1024; i++) {
        u64 v[12];                             /* LDR_DATA_TABLE_ENTRY up to FullDllName */
        if (!peek(p, e, v, 0x58)) return 0;
        if (want ? v[6] == want : i == idx) {
            m->base = v[6]; m->entry = v[7]; m->size = (u32)v[8];
            u16 l = (u16)v[9];
            if (l > 520) l = 520;
            if (!peek(p, v[10], m->path, l)) l = 0;
            m->path[l / 2] = 0;
            return 1;
        }
        e = v[0];
    }
    return 0;
}
static BOOL WINAPI K32EnumProcessModules(HANDLE p, u64 *out, DWORD cb, DWORD *need)
{
    modinfo m;
    int i = 0;
    for (; mod_nth(p, i, 0, &m); i++) if ((DWORD)(i + 1) * 8 <= cb) out[i] = m.base;
    if (!i) return fail(6);
    if (need) *need = (DWORD)i * 8;
    return 1;
}
static BOOL WINAPI K32EnumProcessModulesEx(HANDLE p, u64 *out, DWORD cb, DWORD *need, DWORD f) { (void)f; return K32EnumProcessModules(p, out, cb, need); }
static BOOL mod_get(HANDLE p, u64 mod, modinfo *m) { return mod_nth(p, 0, mod, m) ? 1 : fail(6); }
static BOOL WINAPI K32GetModuleInformation(HANDLE p, u64 mod, void *out, DWORD cb)
{
    modinfo m;
    if (cb < 24) return fail(E_SMALL);
    if (!mod_get(p, mod, &m)) return 0;
    *(u64 *)out = m.base; *(u64 *)((u8 *)out + 8) = m.size; *(u64 *)((u8 *)out + 16) = m.entry;
    return 1;
}
static DWORD by_image(HANDLE p, u64 mod, wchar *out, DWORD n, int base);
static DWORD mod_name(HANDLE p, u64 mod, wchar *out, DWORD n, int base)
{
    modinfo m;
    if (!n || !out) return fail(E_PARAM);
    if (!mod_nth(p, 0, mod, &m)) { DWORD k = by_image(p, mod, out, n, base); return k ? k : (DWORD)fail(6); }
    const wchar *s = m.path;
    if (base) for (const wchar *q = m.path; *q; q++) if (*q == '\\') s = q + 1;
    DWORD k = 0;
    for (; s[k] && k < n - 1; k++) out[k] = s[k];
    out[k] = 0;
    return k;
}
static DWORD mod_name_a(HANDLE p, u64 mod, char *out, DWORD n, int base)
{
    wchar w[261];
    if (!n || !out) return fail(E_PARAM);
    DWORD k = mod_name(p, mod, w, 261, base);
    if (!k) return 0;
    k = (DWORD)utf16_to_utf8(w, k, out, n - 1);
    out[k] = 0;
    return k;
}
/* another process whose memory we may not read: its program's path the other way */
static DWORD by_image(HANDLE p, u64 mod, wchar *out, DWORD n, int base)
{
    DWORD k = is_self(p) || mod ? 0 : ((DWORD (WINAPI *)(HANDLE, wchar *, DWORD))k32("K32GetProcessImageFileNameW"))(p, out, n), s = 0;
    if (base) { for (DWORD i = 0; i < k; i++) if (out[i] == '\\') s = i + 1; k -= s; memmove(out, out + s, (k + 1) * 2); }
    return k;
}
static DWORD WINAPI K32GetModuleBaseNameW(HANDLE p, u64 mod, wchar *out, DWORD n) { return mod_name(p, mod, out, n, 1); }
static DWORD WINAPI K32GetModuleFileNameExW(HANDLE p, u64 mod, wchar *out, DWORD n) { return mod_name(p, mod, out, n, 0); }
static DWORD WINAPI K32GetModuleBaseNameA(HANDLE p, u64 mod, char *out, DWORD n) { return mod_name_a(p, mod, out, n, 1); }
static DWORD WINAPI K32GetModuleFileNameExA(HANDLE p, u64 mod, char *out, DWORD n) { return mod_name_a(p, mod, out, n, 0); }
static BOOL WINAPI K32EmptyWorkingSet(HANDLE p) { (void)p; return 1; }

/* ==== processors ============================================================ */
static BOOL WINAPI GetLogicalProcessorInformationEx(DWORD rel, u8 *out, DWORD *len)
{
    DWORD n = (DWORD)sys_proc_info(0), need = 0;
    u64 all = n >= 64 ? ~0ull : (1ull << n) - 1;
    u32 a, b, c, d, line = 64;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if ((b >> 8) & 255) line = ((b >> 8) & 255) * 8;
    if (!len || (rel > 7 && rel != 0xFFFF)) return fail(E_PARAM);
    for (int pass = 0; pass < 2; pass++) {
        DWORD at = 0;
        if (rel == 0 || rel == 0xFFFF) for (DWORD i = 0; i < n; i++, at += 48) if (pass) {
            memset(out + at, 0, 48);
            *(u32 *)(out + at + 4) = 48; *(u16 *)(out + at + 30) = 1; *(u64 *)(out + at + 32) = 1ull << i;     /* PROCESSOR_RELATIONSHIP */
        }
        if (rel == 1 || rel == 0xFFFF) { if (pass) { memset(out + at, 0, 48); *(u32 *)(out + at) = 1; *(u32 *)(out + at + 4) = 48; *(u16 *)(out + at + 30) = 1; *(u64 *)(out + at + 32) = all; } at += 48; }     /* NUMA node 0 */
        if (rel == 2 || rel == 0xFFFF) for (u32 i = 0; ; i++) {                                               /* caches: CPUID leaf 4 */
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
            if (a < 4) break;
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(4), "c"(i));
            u32 ty = a & 31, lv = (a >> 5) & 7;
            if (!ty || i > 8) break;
            for (DWORD k = 0; k < (lv >= 3 ? 1 : n); k++, at += 56) if (pass) {
                memset(out + at, 0, 56);
                *(u32 *)(out + at) = 2; *(u32 *)(out + at + 4) = 56;
                out[at + 8] = (u8)lv; out[at + 9] = (u8)((b >> 22) + 1); *(u16 *)(out + at + 10) = (u16)line;
                *(u32 *)(out + at + 12) = ((b >> 22) + 1) * (((b >> 12) & 1023) + 1) * ((b & 4095) + 1) * (c + 1);
                *(u32 *)(out + at + 16) = ty == 1 ? 2 : ty == 2 ? 1 : 0;                                      /* CacheData, CacheInstruction, CacheUnified */
                *(u16 *)(out + at + 38) = 1; *(u64 *)(out + at + 40) = lv >= 3 ? all : 1ull << k;
            }
        }
        if (rel == 3 || rel == 0xFFFF) { if (pass) { memset(out + at, 0, 48); *(u32 *)(out + at) = 3; *(u32 *)(out + at + 4) = 48; *(u16 *)(out + at + 30) = 1; *(u64 *)(out + at + 32) = all; } at += 48; }
        if (rel == 4 || rel == 0xFFFF) {                                                                     /* one group */
            if (pass) { memset(out + at, 0, 80); *(u32 *)(out + at) = 4; *(u32 *)(out + at + 4) = 80; *(u16 *)(out + at + 8) = *(u16 *)(out + at + 10) = 1;
                        out[at + 32] = out[at + 33] = (u8)n; *(u64 *)(out + at + 72) = all; }
            at += 80;
        }
        need = at;
        if (!pass && (!out || *len < need)) { *len = need; return fail(E_SMALL); }
    }
    *len = need;
    return 1;
}
static void WINAPI FlushProcessWriteBuffers(void)          /* every CPU that runs one of our threads takes an interrupt: a protection change does that */
{
    static ulock_t l;
    static void *page;
    u32 old;
    ulock(&l);
    if (!page) page = (void *)sys_vm_alloc(0, 4096, 0x3000, 4);
    if (page) { *(volatile u8 *)page = 1; sys_vm_protect((u64)page, 4096, 1, &old); sys_vm_protect((u64)page, 4096, 4, &old); }
    uunlock(&l);
}

/* ==== error reporting ======================================================= */
static DWORD wer_flags;
static s32 WINAPI WerGetFlags(HANDLE p, DWORD *f) { (void)p; if (!f) return (s32)0x80070057; *f = wer_flags; return 0; }
static s32 WINAPI WerSetFlags(DWORD f) { wer_flags = f; return 0; }
static s32 WINAPI WerRegisterMemoryBlock(void *p, DWORD n) { (void)p; (void)n; return 0; }
static s32 WINAPI WerUnregisterMemoryBlock(void *p) { (void)p; return 0; }
static s32 WINAPI WerRegisterRuntimeExceptionModule(const wchar *d, void *c) { (void)d; (void)c; return 0; }
static s32 WINAPI WerUnregisterRuntimeExceptionModule(const wchar *d, void *c) { (void)d; (void)c; return 0; }
static void WINAPI DebugBreak(void) { __asm__ volatile("int3"); }
static BOOL WINAPI DebugBreakProcess(HANDLE p) { (void)p; return fail(E_NOTSUP); }
static void WINAPI FatalExit(int c) { proc_exit(c); }

/* ==== odds and ends ========================================================= */
static HANDLE WINAPI CreateRemoteThreadEx(HANDLE p, void *sa, u64 stack, void *fn, void *arg, DWORD fl, void *attr, DWORD *tid)
{
    (void)attr;
    if (!is_self(p)) { fail(E_NOTSUP); return NULL; }      /* only in the own process */
    return ((HANDLE (WINAPI *)(void *, u64, void *, void *, DWORD, DWORD *))k32("CreateThread"))(sa, stack, fn, arg, fl, tid);
}
static HANDLE WINAPI CreateRemoteThread(HANDLE p, void *sa, u64 stack, void *fn, void *arg, DWORD fl, DWORD *tid) { return CreateRemoteThreadEx(p, sa, stack, fn, arg, fl, NULL, tid); }
static BOOL WINAPI CreateDirectoryExW(const wchar *tmpl, const wchar *name, void *sa) { (void)tmpl; return k32f_CreateDirectoryW(name, sa); }
static BOOL WINAPI CreateDirectoryExA(const char *tmpl, const char *name, void *sa) { (void)tmpl; return k32f_CreateDirectoryA(name, sa); }
static HANDLE WINAPI ReOpenFile(HANDLE h, DWORD acc, DWORD share, DWORD fl)
{
    wchar p[1024];
    DWORD n = ((DWORD (WINAPI *)(HANDLE, wchar *, DWORD, DWORD))k32("GetFinalPathNameByHandleW"))(h, p, 1024, 0);
    if (!n || n >= 1024) return (HANDLE)~0ull;
    return k32f_CreateFileW(p, acc, share, NULL, 3, fl, NULL);
}
static BOOL WINAPI DefineDosDeviceW(DWORD f, const wchar *d, const wchar *t) { (void)f; (void)d; (void)t; return fail(5); }
static BOOL WINAPI SetVolumeLabelW(const wchar *r, const wchar *l) { (void)r; (void)l; return fail(E_NOTSUP); }
static BOOL WINAPI GetCommState(HANDLE h, void *dcb) { (void)h; (void)dcb; return fail(1); }          /* no serial ports for programs */
static BOOL WINAPI SetCommState(HANDLE h, void *dcb) { (void)h; (void)dcb; return fail(1); }
static BOOL WINAPI GetCommTimeouts(HANDLE h, void *t) { (void)h; (void)t; return fail(1); }
static BOOL WINAPI SetCommTimeouts(HANDLE h, void *t) { (void)h; (void)t; return fail(1); }
static BOOL WINAPI no_comm(void) { return fail(1); }
static DWORD WINAPI GetLogicalDriveStringsA(DWORD n, char *o)
{
    wchar w[110];
    DWORD k = ((DWORD (WINAPI *)(DWORD, wchar *))k32("GetLogicalDriveStringsW"))(110, w);
    if (!o || n < k + 1) return k + 1;
    for (DWORD i = 0; i <= k; i++) o[i] = (char)w[i];
    return k;
}
static u32 WINAPI SetHandleCount(u32 n) { return n; }
static BOOL WINAPI GetProcessIoCounters(HANDLE p, u64 *c) { (void)p; if (!c) return fail(E_PARAM); memset(c, 0, 48); return 1; }     /* not counted yet */
static void *WINAPI VirtualAllocExNuma(HANDLE p, void *a, u64 n, DWORD t, DWORD pr, DWORD node) { (void)node; return ((void *(WINAPI *)(HANDLE, void *, u64, DWORD, DWORD))k32("VirtualAllocEx"))(p, a, n, t, pr); }
static BOOL WINAPI GetNamedPipeHandleStateA(HANDLE h, DWORD *st, DWORD *inst, DWORD *mc, DWORD *to, char *user, DWORD un)
{
    if (user) return fail(E_NOTSUP);
    return ((BOOL (WINAPI *)(HANDLE, DWORD *, DWORD *, DWORD *, DWORD *, wchar *, DWORD))k32("GetNamedPipeHandleStateW"))(h, st, inst, mc, to, NULL, un);
}
/* CONSOLE_SCREEN_BUFFER_INFOEX: the plain one and the palette */
static BOOL WINAPI GetConsoleScreenBufferInfoEx(HANDLE h, u8 *o)
{
    static const u32 pal[16] = { 0x0C0C0C, 0xDA3700, 0x0EA113, 0xDD963A, 0x1F0FC5, 0x981788, 0x009CC1, 0xCCCCCC, 0x767676, 0xFF783B, 0x0CC616, 0xD6D661, 0x5648E7, 0x9E00B4, 0xA5F1F9, 0xF2F2F2 };
    if (!o || *(u32 *)o != 96) return fail(E_PARAM);
    if (!((BOOL (WINAPI *)(HANDLE, void *))k32("GetConsoleScreenBufferInfo"))(h, o + 4)) return 0;
    *(u16 *)(o + 26) = 7; *(u32 *)(o + 28) = 0;
    memcpy(o + 32, pal, 64);
    return 1;
}
/* volumes: the drives, by their \\?\Volume{...}\ names */
typedef struct { u32 sig, next; } volfind;
static BOOL vol_next(volfind *f, wchar *out, DWORD n)
{
    typedef BOOL (WINAPI *vn_fn)(const wchar *, wchar *, DWORD);
    DWORD drives = ((DWORD (WINAPI *)(void))k32("GetLogicalDrives"))();
    while (f->next < 26) {
        wchar root[4] = { (wchar)('A' + f->next), ':', '\\', 0 };
        if (drives >> f->next++ & 1 && ((vn_fn)k32("GetVolumeNameForVolumeMountPointW"))(root, out, n)) return 1;
    }
    return fail(18);
}
static HANDLE WINAPI FindFirstVolumeW(wchar *out, DWORD n)
{
    volfind *f = proc_alloc(sizeof *f);
    if (!f) { fail(8); return (HANDLE)~0ull; }
    f->sig = 0x4C4F5646; f->next = 0;
    if (vol_next(f, out, n)) return f;
    proc_free(f);
    return (HANDLE)~0ull;
}
static BOOL WINAPI FindNextVolumeW(volfind *f, wchar *out, DWORD n) { return f && f->sig == 0x4C4F5646 ? vol_next(f, out, n) : fail(6); }
static BOOL WINAPI FindVolumeClose(volfind *f) { if (!f || f->sig != 0x4C4F5646) return fail(6); f->sig = 0; proc_free(f); return 1; }

/* process snapshots (PssCaptureSnapshot): not supported, and said so */
static DWORD WINAPI PssCaptureSnapshot(HANDLE p, DWORD f, DWORD c, HANDLE *o) { (void)p; (void)f; (void)c; if (o) *o = NULL; return E_NOTSUP; }
static DWORD WINAPI PssFreeSnapshot(HANDLE p, HANDLE s) { (void)p; (void)s; return 6; }
static DWORD WINAPI PssQuerySnapshot(HANDLE s, DWORD c, void *b, DWORD n) { (void)s; (void)c; (void)b; (void)n; return 6; }

/* ==== PathCch ================================================================ */
#define HR(e) ((s32)(0x80070000u | (e)))
static u64 root_len(const wchar *p)
{
    if (p[0] == '\\' && p[1] == '\\') {
        if ((p[2] == '?' || p[2] == '.') && p[3] == '\\') {
            if (p[4] && p[5] == ':') return p[6] == '\\' ? 7 : 6;
            u64 i = 4;
            while (p[i] && p[i] != '\\') i++;
            return p[i] ? i + 1 : i;
        }
        u64 i = 2;
        for (int k = 0; k < 2; k++) { while (p[i] && p[i] != '\\') i++; if (p[i] && !k) i++; }
        return p[i] ? i + 1 : i;
    }
    if (p[0] && p[1] == ':') return p[2] == '\\' ? 3 : 2;
    return p[0] == '\\' ? 1 : 0;
}
static s32 WINAPI PathCchSkipRoot(const wchar *p, const wchar **end) { u64 n = p ? root_len(p) : 0; if (!n || !end) return HR(E_PARAM); *end = p + n; return 0; }
static s32 WINAPI PathCchCanonicalizeEx(wchar *out, u64 n, const wchar *in, DWORD fl)
{
    (void)fl;
    if (!out || !n || !in) return HR(E_PARAM);
    u64 r = root_len(in), k = 0;
    if (r >= n) return HR(E_SMALL);
    memcpy(out, in, r * 2);
    k = r;
    const wchar *p = in + r;
    while (*p) {
        const wchar *e = p;
        while (*e && *e != '\\') e++;
        u64 l = (u64)(e - p);
        if (l == 1 && p[0] == '.') { }
        else if (l == 2 && p[0] == '.' && p[1] == '.') { if (k > r) { k--; while (k > r && out[k - 1] != '\\') k--; if (k > r && !*e) k--; } }
        else {
            if (k + l + (*e != 0) >= n) return HR(E_SMALL);
            memmove(out + k, p, l * 2);
            k += l;
            if (*e) out[k++] = '\\';
        }
        p = *e ? e + 1 : e;
    }
    if (!k) out[k++] = '\\';
    out[k] = 0;
    return 0;
}
static s32 WINAPI PathCchCanonicalize(wchar *out, u64 n, const wchar *in) { return PathCchCanonicalizeEx(out, n, in, 0); }
static s32 WINAPI PathCchCombineEx(wchar *out, u64 n, const wchar *a, const wchar *b, DWORD fl)
{
    if (!out || !n || (!a && !b)) return HR(E_PARAM);
    u64 la = a ? wcslen(a) : 0, lb = b ? wcslen(b) : 0, rb = b ? root_len(b) : 0;
    wchar *t = proc_alloc((la + lb + 3) * 2);
    if (!t) return (s32)0x8007000E;
    u64 k = 0;
    if (rb == 1 && la) k = root_len(a) > 2 ? root_len(a) - 1 : root_len(a);     /* "\x": from the root of a */
    else if (!rb) { k = la; }
    if (k) memcpy(t, a, k * 2);
    if (k && lb && !rb && t[k - 1] != '\\') t[k++] = '\\';
    if (lb) memcpy(t + k, b, lb * 2);
    t[k + lb] = 0;
    s32 r = PathCchCanonicalizeEx(out, n, t, fl);
    proc_free(t);
    return r;
}
static s32 WINAPI PathCchCombine(wchar *out, u64 n, const wchar *a, const wchar *b) { return PathCchCombineEx(out, n, a, b, 0); }
static s32 WINAPI PathCchRemoveFileSpec(wchar *p, u64 n)
{
    (void)n;
    if (!p) return HR(E_PARAM);
    u64 r = root_len(p), l = wcslen(p), k = l;
    while (k > r && p[k - 1] != '\\') k--;
    if (k > r) k--;
    p[k] = 0;
    return k == l ? 1 : 0;
}
static s32 WINAPI PathCchAddBackslash(wchar *p, u64 n)
{
    u64 l = p ? wcslen(p) : 0;
    if (!p) return HR(E_PARAM);
    if (l && p[l - 1] == '\\') return 1;
    if (l + 2 > n) return HR(E_SMALL);
    p[l] = '\\'; p[l + 1] = 0;
    return 0;
}

/* ==== dbghelp ================================================================
 * Stack walks work (the unwind tables are all they need); there is no reader for
 * symbol files, so names and lines are "not found". */
static DWORD sym_opt;
static wchar sym_path[261];
static BOOL WINAPI SymInitialize(HANDLE p, const void *path, BOOL inv) { (void)p; (void)path; (void)inv; return 1; }
static BOOL WINAPI SymCleanup(HANDLE p) { (void)p; return 1; }
static DWORD WINAPI SymSetOptions(DWORD o) { return sym_opt = o; }
static DWORD WINAPI SymGetOptions(void) { return sym_opt; }
static BOOL WINAPI SymSetSearchPathW(HANDLE p, const wchar *s) { (void)p; u32 i = 0; if (s) for (; s[i] && i < 260; i++) sym_path[i] = s[i]; sym_path[i] = 0; return 1; }
static BOOL WINAPI SymGetSearchPathW(HANDLE p, wchar *o, DWORD n) { (void)p; if (!o || wcslen(sym_path) >= n) return fail(E_SMALL); memcpy(o, sym_path, (wcslen(sym_path) + 1) * 2); return 1; }
static BOOL WINAPI SymNotFound(void) { return fail(487); }                                           /* ERROR_INVALID_ADDRESS, as without symbols */
static BOOL WINAPI SymRefreshModuleList(HANDLE p) { (void)p; return 1; }
static u64 WINAPI SymGetModuleBase64(HANDLE p, u64 a)
{
    modinfo m;
    for (int i = 0; mod_nth(p, i, 0, &m); i++) if (a >= m.base && a < m.base + m.size) return m.base;
    return 0;
}
static u64 WINAPI SymLoadModuleExW(HANDLE p, HANDLE f, const wchar *img, const wchar *mod, u64 base, DWORD n, void *d, DWORD fl) { (void)p; (void)f; (void)img; (void)mod; (void)n; (void)d; (void)fl; return base; }
static void *lookup_fe(u64 pc, u64 *base) { typedef void *(WINAPI *lf_fn)(u64, u64 *, void *); return ((lf_fn)find_export(find_dll("ntdll.dll"), "RtlLookupFunctionEntry"))(pc, base, NULL); }
static void *WINAPI SymFunctionTableAccess64(HANDLE p, u64 a) { u64 b; (void)p; return lookup_fe(a, &b); }
typedef struct { u64 off; u16 seg; u32 mode; } ADDR64_;
typedef struct { ADDR64_ pc, ret, frame, stack, bstore; void *fte; u64 params[4]; BOOL far_, virt; u64 res[3]; } SFRAME;
static BOOL WINAPI StackWalk64(DWORD mach, HANDLE p, HANDLE t, SFRAME *f, CONTEXT_ *c, void *rd, void *fta, void *gmb, void *tr)
{
    (void)t; (void)rd; (void)fta; (void)gmb; (void)tr;
    if (mach != 0x8664 || !is_self(p) || !f || !c) return fail(E_PARAM);
    if (f->virt) {                             /* not the first call: one frame up */
        u64 base, est;
        void *hd, *fe = lookup_fe(c->Rip, &base);
        typedef void *(WINAPI *vu_fn)(u32, u64, u64, void *, CONTEXT_ *, void **, u64 *, void *);
        if (c->Rsp < *(u64 *)(teb() + 0x1478) || c->Rsp + 8 > *(u64 *)(teb() + 8)) return 0;
        if (fe) ((vu_fn)find_export(find_dll("ntdll.dll"), "RtlVirtualUnwind"))(0, base, c->Rip, fe, c, &hd, &est, NULL);
        else { c->Rip = *(u64 *)c->Rsp; c->Rsp += 8; }
    }
    if (!c->Rip) return 0;
    f->virt = 1;
    f->pc.off = c->Rip; f->stack.off = c->Rsp; f->frame.off = c->Rbp;
    f->pc.mode = f->stack.mode = f->frame.mode = 3;
    f->ret.off = 0;
    return 1;
}
static BOOL WINAPI MiniDumpWriteDump(HANDLE p, DWORD pid, HANDLE f, DWORD t, void *a, void *b, void *c) { (void)p; (void)pid; (void)f; (void)t; (void)a; (void)b; (void)c; return fail(E_NOTSUP); }
static DWORD WINAPI UnDecorateSymbolName(const char *s, char *o, DWORD n, DWORD fl) { (void)fl; if (!s || !o || !n) return fail(E_PARAM); DWORD k = 0; for (; s[k] && k + 1 < n; k++) o[k] = s[k]; o[k] = 0; return k; }
static void *WINAPI ImageNtHeader(u8 *b) { return b && *(u16 *)b == 0x5A4D ? b + *(u32 *)(b + 0x3C) : NULL; }

#define E(f) { #f, (void *)f }
static const export_t k32more_exports[] = {
    E(GetDateFormatW), E(GetDateFormatA), E(GetDateFormatEx), E(GetTimeFormatW), E(GetTimeFormatA), E(GetTimeFormatEx),
    E(FileTimeToDosDateTime), E(DosDateTimeToFileTime), E(GetTimeZoneInformationForYear), E(SystemTimeToTzSpecificLocalTimeEx),
    E(TzSpecificLocalTimeToSystemTimeEx), E(GetSystemTimeAdjustment), E(SetSystemTimeAdjustment),
    E(EnumSystemLocalesW), E(EnumSystemLocalesA), E(EnumSystemLocalesEx), E(ResolveLocaleName), E(GetUserGeoID), E(GetGeoInfoW),
    E(GetNumberFormatEx), E(GetNumberFormatW), E(GetCurrencyFormatEx), E(GetCurrencyFormatW),
    E(K32EnumProcessModules), E(K32EnumProcessModulesEx), E(K32GetModuleInformation), E(K32GetModuleBaseNameW), E(K32GetModuleBaseNameA),
    E(K32GetModuleFileNameExW), E(K32GetModuleFileNameExA), E(K32EmptyWorkingSet), E(GetLogicalProcessorInformationEx), E(FlushProcessWriteBuffers),
    E(WerGetFlags), E(WerSetFlags), E(WerRegisterMemoryBlock), E(WerUnregisterMemoryBlock), E(WerRegisterRuntimeExceptionModule),
    E(WerUnregisterRuntimeExceptionModule), E(DebugBreak), E(DebugBreakProcess), E(FatalExit), E(CreateRemoteThread), E(CreateRemoteThreadEx),
    E(CreateDirectoryExW), E(CreateDirectoryExA), E(ReOpenFile), E(DefineDosDeviceW), E(SetVolumeLabelW), E(GetCommState), E(SetCommState),
    E(GetCommTimeouts), E(SetCommTimeouts), E(GetLogicalDriveStringsA), { "BuildCommDCBW", (void *)no_comm }, { "BuildCommDCBA", (void *)no_comm },
    { "ClearCommError", (void *)no_comm }, { "EscapeCommFunction", (void *)no_comm }, { "GetCommModemStatus", (void *)no_comm }, { "PurgeComm", (void *)no_comm },
    { "SetupComm", (void *)no_comm }, { "SetCommMask", (void *)no_comm }, { "GetCommMask", (void *)no_comm }, { "WaitCommEvent", (void *)no_comm },
    E(SetHandleCount), E(GetProcessIoCounters), E(VirtualAllocExNuma), E(GetNamedPipeHandleStateA),
    E(GetConsoleScreenBufferInfoEx), E(FindFirstVolumeW), E(FindNextVolumeW), E(FindVolumeClose), E(PssCaptureSnapshot), E(PssFreeSnapshot),
    E(PssQuerySnapshot), E(PathCchSkipRoot), E(PathCchCanonicalize), E(PathCchCanonicalizeEx), E(PathCchCombine), E(PathCchCombineEx),
    E(PathCchRemoveFileSpec), E(PathCchAddBackslash),
    { NULL, NULL }
};
USER_DLL(k32more, "kernel32.dll", k32more_exports);
static const export_t psapi_exports2[] = {
    { "EnumProcessModules", (void *)K32EnumProcessModules }, { "EnumProcessModulesEx", (void *)K32EnumProcessModulesEx },
    { "GetModuleInformation", (void *)K32GetModuleInformation }, { "GetModuleBaseNameW", (void *)K32GetModuleBaseNameW },
    { "GetModuleBaseNameA", (void *)K32GetModuleBaseNameA }, { "GetModuleFileNameExW", (void *)K32GetModuleFileNameExW },
    { "GetModuleFileNameExA", (void *)K32GetModuleFileNameExA }, { "EmptyWorkingSet", (void *)K32EmptyWorkingSet },
    { NULL, NULL }
};
USER_DLL(psapi2, "psapi.dll", psapi_exports2);
static const export_t dbghelp_exports[] = {
    { "SymInitialize", (void *)SymInitialize }, { "SymInitializeW", (void *)SymInitialize }, E(SymCleanup), E(SymSetOptions), E(SymGetOptions),
    E(SymSetSearchPathW), E(SymGetSearchPathW), { "SymFromAddr", (void *)SymNotFound }, { "SymFromAddrW", (void *)SymNotFound },
    { "SymFromInlineContextW", (void *)SymNotFound }, { "SymAddrIncludeInlineTrace", (void *)SymNotFound }, { "SymQueryInlineTrace", (void *)SymNotFound },
    { "SymGetSymFromAddr64", (void *)SymNotFound }, { "SymGetLineFromAddr64", (void *)SymNotFound }, { "SymGetLineFromAddrW64", (void *)SymNotFound },
    { "SymGetLineFromInlineContextW", (void *)SymNotFound }, { "SymGetModuleInfo64", (void *)SymNotFound }, { "SymGetModuleInfoW64", (void *)SymNotFound },
    E(SymRefreshModuleList), E(SymGetModuleBase64), E(SymLoadModuleExW), E(SymFunctionTableAccess64), E(StackWalk64), E(MiniDumpWriteDump),
    E(UnDecorateSymbolName), E(ImageNtHeader),
    { NULL, NULL }
};
USER_DLL(dbghelp, "dbghelp.dll", dbghelp_exports);
