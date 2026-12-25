/*
 * rsrc.c - resources of programs and DLLs (part of portals.dll): the
 * .rsrc section of a mapped PE image (the program, a DLL, or a file loaded
 * with LOAD_LIBRARY_AS_DATAFILE / AS_IMAGE_RESOURCE).
 *
 *   kernel32  FindResource(Ex)A/W, LoadResource, LockResource,
 *             SizeofResource, FreeResource, EnumResourceTypes/Names/
 *             Languages A/W (and the Ex forms)
 *   user32    LoadStringW/A (string tables: blocks of 16 counted strings)
 *
 * The resource directory is three levels deep - type, name, language - each
 * an IMAGE_RESOURCE_DIRECTORY followed by named entries (sorted, upper case)
 * and id entries (sorted). Names given as "#123" mean id 123. With language
 * 0 (LANG_NEUTRAL) we take neutral, then en-US, then whatever comes first,
 * like Windows' fallback for an English system.
 *
 * The user32 side of resources (icons, cursors, bitmaps, menus, dialogs)
 * lives in core/win32/gui/user/ and uses rsrc_find() (user.h).
 */
#include "user.h"

typedef int BOOL;
typedef long long LONG_PTR;
#define TRUE 1
#define FALSE 0
#define IS_INTRES(p) (((u64)(p) >> 16) == 0)
#define ERROR_RESOURCE_DATA_NOT_FOUND 1812
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
#define ERROR_RESOURCE_NAME_NOT_FOUND 1814
#define ERROR_RESOURCE_LANG_NOT_FOUND 1815
#define ERROR_INVALID_HANDLE 6

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
void *WINAPI GetModuleHandleW(const wchar *name);

typedef struct { u32 chars, stamp; u16 major, minor, n_named, n_id; } RDIR;
typedef struct { u32 name, off; } RENT;
typedef struct { u32 rva, size, codepage, reserved; } RDATA;

/* the module's base and its resource directory (NULL if it has none) */
static u8 *res_root(void *module, u8 **base, u32 *size)
{
    u8 *b = (u8 *)((u64)(module ? module : GetModuleHandleW(NULL)) & ~3ull);
    *base = b;
    if (!b || b[0] != 'M' || b[1] != 'Z') return NULL;
    u8 *nt = b + *(u32 *)(b + 0x3C);
    if (*(u32 *)nt != 0x00004550) return NULL;
    u8 *oh = nt + 24;
    u16 magic = *(u16 *)oh;
    u8 *dd = oh + (magic == 0x20B ? 112 : 96);
    u32 ndd = *(u32 *)(oh + (magic == 0x20B ? 108 : 92));
    if (ndd < 3) return NULL;
    u32 rva = *(u32 *)(dd + 16), sz = *(u32 *)(dd + 20);
    if (!rva || !sz) return NULL;
    *size = sz;
    return b + rva;
}

/* compare a resource directory string with a name (case-insensitive) */
static wchar up(wchar c) { return (c >= 'a' && c <= 'z') ? (wchar)(c - 32) : c; }
static int name_eq(const u8 *root, u32 off, const wchar *name)
{
    u16 n = *(const u16 *)(root + off);
    const wchar *s = (const wchar *)(root + off + 2);
    for (u16 i = 0; i < n; i++) if (!name[i] || up(s[i]) != up(name[i])) return 0;
    return name[n] == 0;
}
/* "#123" -> 123 */
static const wchar *norm(const wchar *name)
{
    if (!IS_INTRES(name) && name[0] == '#') {
        u64 v = 0;
        for (const wchar *p = name + 1; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u64)(*p - '0');
        return (const wchar *)v;
    }
    return name;
}

static const RENT *dir_find(const u8 *root, const RDIR *d, const wchar *name)
{
    const RENT *e = (const RENT *)(d + 1);
    name = norm(name);
    if (IS_INTRES(name)) {
        for (u32 i = d->n_named; i < (u32)d->n_named + d->n_id; i++) if (e[i].name == (u32)(u64)name) return &e[i];
    } else {
        for (u32 i = 0; i < d->n_named; i++) if ((e[i].name & 0x80000000u) && name_eq(root, e[i].name & 0x7FFFFFFF, name)) return &e[i];
    }
    return NULL;
}

u16 nls_ui_lang(void);                                     /* win32/nls/user/locale.c */
static const RDATA *find_entry(void *module, const wchar *type, const wchar *name, u16 lang, u32 *err)
{
    u8 *base; u32 size;
    u8 *root = res_root(module, &base, &size);
    *err = ERROR_RESOURCE_DATA_NOT_FOUND;
    if (!root) return NULL;
    const RENT *t = dir_find(root, (const RDIR *)root, type);
    *err = ERROR_RESOURCE_TYPE_NOT_FOUND;
    if (!t || !(t->off & 0x80000000u)) return NULL;
    const RENT *n = dir_find(root, (const RDIR *)(root + (t->off & 0x7FFFFFFF)), name);
    *err = ERROR_RESOURCE_NAME_NOT_FOUND;
    if (!n) return NULL;
    if (!(n->off & 0x80000000u)) return (const RDATA *)(root + n->off);
    const RDIR *ld = (const RDIR *)(root + (n->off & 0x7FFFFFFF));
    const RENT *le = (const RENT *)(ld + 1), *pick = NULL;
    u32 cnt = (u32)ld->n_named + ld->n_id;
    if (lang) { for (u32 i = 0; i < cnt; i++) if (le[i].name == lang) pick = &le[i]; }
    else {
        /* the user's language, that language from anywhere, neutral, English */
        u16 ui = nls_ui_lang(), pref[] = { ui, (u16)(ui & 0x3FF), 0, 0x409, 0x400, 0x800, 9 };
        for (u32 i = 0; i < cnt && !pick; i++) if (le[i].name == ui) pick = &le[i];
        for (u32 i = 0; i < cnt && !pick; i++) if (!(le[i].name & 0x80000000u) && (le[i].name & 0x3FF) == (ui & 0x3FFu)) pick = &le[i];
        for (unsigned p = 0; p < sizeof pref / sizeof pref[0] && !pick; p++)
            for (u32 i = 0; i < cnt; i++) if (le[i].name == pref[p]) { pick = &le[i]; break; }
        if (!pick && cnt) pick = &le[0];
    }
    *err = ERROR_RESOURCE_LANG_NOT_FOUND;
    if (!pick || (pick->off & 0x80000000u)) return NULL;
    return (const RDATA *)(root + pick->off);
}

const void *rsrc_find(void *module, const wchar *type, const wchar *name, u16 lang, u32 *size)
{
    u32 err;
    const RDATA *d = find_entry(module, type, name, lang, &err);
    if (!d) return NULL;
    if (size) *size = d->size;
    return (u8 *)((u64)(module ? module : GetModuleHandleW(NULL)) & ~3ull) + d->rva;
}

/* ---- kernel32 ----------------------------------------------------------------- */
static void *WINAPI FindResourceExW(void *module, const wchar *type, const wchar *name, u16 lang)
{
    u32 err;
    const RDATA *d = find_entry(module, type, name, lang, &err);
    if (!d) set_err(err);
    return (void *)d;
}
static void *WINAPI FindResourceW(void *module, const wchar *name, const wchar *type) { return FindResourceExW(module, type, name, 0); }
static wchar *a2w_res(const char *s, wchar *buf, int n)
{
    if (IS_INTRES(s)) return (wchar *)s;
    size_t k = utf8_to_utf16(s, strlen(s), buf, (size_t)n - 1);
    buf[k] = 0;
    return buf;
}
static void *WINAPI FindResourceExA(void *module, const char *type, const char *name, u16 lang)
{
    wchar t[128], n[128];
    return FindResourceExW(module, a2w_res(type, t, 128), a2w_res(name, n, 128), lang);
}
static void *WINAPI FindResourceA(void *module, const char *name, const char *type) { return FindResourceExA(module, type, name, 0); }
static void *WINAPI LoadResource(void *module, void *res)
{
    if (!res) { set_err(ERROR_INVALID_HANDLE); return NULL; }
    return (u8 *)((u64)(module ? module : GetModuleHandleW(NULL)) & ~3ull) + ((RDATA *)res)->rva;
}
static void *WINAPI LockResource(void *h) { return h; }
static u32 WINAPI SizeofResource(void *module, void *res) { (void)module; if (!res) { set_err(ERROR_INVALID_HANDLE); return 0; } return ((RDATA *)res)->size; }
static BOOL WINAPI FreeResource(void *h) { (void)h; return FALSE; }

/* enumeration: names are handed to the callback as ids or NUL-terminated copies */
typedef BOOL (WINAPI *types_fn)(void *, void *, LONG_PTR);
typedef BOOL (WINAPI *names_fn)(void *, const void *, void *, LONG_PTR);
typedef BOOL (WINAPI *langs_fn)(void *, const void *, const void *, u16, LONG_PTR);
static void *entry_name(const u8 *root, const RENT *e, int ansi, u8 *buf)
{
    if (!(e->name & 0x80000000u)) return (void *)(u64)(e->name & 0xFFFF);
    u16 n = *(const u16 *)(root + (e->name & 0x7FFFFFFF));
    const wchar *s = (const wchar *)(root + (e->name & 0x7FFFFFFF) + 2);
    if (n > 255) n = 255;
    if (ansi) { size_t k = utf16_to_utf8(s, n, (char *)buf, 765); buf[k] = 0; }
    else { memcpy(buf, s, 2u * n); ((wchar *)buf)[n] = 0; }
    return buf;
}
static const RDIR *sub_dir(const u8 *root, const RDIR *d, const void *name, int ansi)
{
    wchar w[128];
    const wchar *nm = ansi ? a2w_res(name, w, 128) : name;
    const RENT *e = dir_find(root, d, nm);
    return e && (e->off & 0x80000000u) ? (const RDIR *)(root + (e->off & 0x7FFFFFFF)) : NULL;
}
static BOOL enum_types(void *module, types_fn fn, LONG_PTR lp, int ansi)
{
    u8 *base; u32 size;
    const u8 *root = res_root(module, &base, &size);
    if (!root) { set_err(ERROR_RESOURCE_DATA_NOT_FOUND); return FALSE; }
    const RDIR *d = (const RDIR *)root;
    const RENT *e = (const RENT *)(d + 1);
    u8 buf[768];
    for (u32 i = 0; i < (u32)d->n_named + d->n_id; i++) if (!fn(module, entry_name(root, &e[i], ansi, buf), lp)) break;
    return TRUE;
}
static BOOL enum_names(void *module, const void *type, names_fn fn, LONG_PTR lp, int ansi)
{
    u8 *base; u32 size;
    const u8 *root = res_root(module, &base, &size);
    const RDIR *d = root ? sub_dir(root, (const RDIR *)root, type, ansi) : NULL;
    if (!d) { set_err(ERROR_RESOURCE_TYPE_NOT_FOUND); return FALSE; }
    const RENT *e = (const RENT *)(d + 1);
    u8 buf[768];
    for (u32 i = 0; i < (u32)d->n_named + d->n_id; i++) if (!fn(module, type, entry_name(root, &e[i], ansi, buf), lp)) break;
    return TRUE;
}
static BOOL enum_langs(void *module, const void *type, const void *name, langs_fn fn, LONG_PTR lp, int ansi)
{
    u8 *base; u32 size;
    const u8 *root = res_root(module, &base, &size);
    const RDIR *d = root ? sub_dir(root, (const RDIR *)root, type, ansi) : NULL;
    if (d) d = sub_dir(root, d, name, ansi);
    if (!d) { set_err(ERROR_RESOURCE_NAME_NOT_FOUND); return FALSE; }
    const RENT *e = (const RENT *)(d + 1);
    for (u32 i = 0; i < (u32)d->n_named + d->n_id; i++) if (!fn(module, type, name, (u16)e[i].name, lp)) break;
    return TRUE;
}
static BOOL WINAPI EnumResourceTypesW(void *m, types_fn fn, LONG_PTR lp) { return enum_types(m, fn, lp, 0); }
static BOOL WINAPI EnumResourceTypesA(void *m, types_fn fn, LONG_PTR lp) { return enum_types(m, fn, lp, 1); }
static BOOL WINAPI EnumResourceNamesW(void *m, const wchar *t, names_fn fn, LONG_PTR lp) { return enum_names(m, t, fn, lp, 0); }
static BOOL WINAPI EnumResourceNamesA(void *m, const char *t, names_fn fn, LONG_PTR lp) { return enum_names(m, t, fn, lp, 1); }
static BOOL WINAPI EnumResourceLanguagesW(void *m, const wchar *t, const wchar *n, langs_fn fn, LONG_PTR lp) { return enum_langs(m, t, n, fn, lp, 0); }
static BOOL WINAPI EnumResourceLanguagesA(void *m, const char *t, const char *n, langs_fn fn, LONG_PTR lp) { return enum_langs(m, t, n, fn, lp, 1); }
static BOOL WINAPI EnumResourceTypesExW(void *m, types_fn fn, LONG_PTR lp, u32 f, u16 l) { (void)f; (void)l; return enum_types(m, fn, lp, 0); }
static BOOL WINAPI EnumResourceNamesExW(void *m, const wchar *t, names_fn fn, LONG_PTR lp, u32 f, u16 l) { (void)f; (void)l; return enum_names(m, t, fn, lp, 0); }
static BOOL WINAPI EnumResourceLanguagesExW(void *m, const wchar *t, const wchar *n, langs_fn fn, LONG_PTR lp, u32 f, u16 l) { (void)f; (void)l; return enum_langs(m, t, n, fn, lp, 0); }

/* ---- string tables (user32 LoadString) ------------------------------------------- */
int rsrc_load_string(void *module, u32 id, wchar *buf, int n)
{
    u32 size;
    const wchar *p = rsrc_find(module, (const wchar *)6, (const wchar *)(u64)((id >> 4) + 1), 0, &size), *end;
    if (!p) { if (buf && n > 0) buf[0] = 0; set_err(ERROR_RESOURCE_NAME_NOT_FOUND); return 0; }
    end = p + size / 2;
    for (u32 i = 0; i < (id & 15) && p < end; i++) p += 1 + *p;
    if (p >= end) { if (buf && n > 0) buf[0] = 0; return 0; }
    int len = *p++;
    if (!buf) return 0;
    if (n == 0) { *(const wchar **)buf = p; return len; }      /* a read-only pointer into the resource */
    if (len > n - 1) len = n - 1;
    memcpy(buf, p, 2u * (u32)len);
    buf[len] = 0;
    return len;
}
static int WINAPI LoadStringW(void *inst, u32 id, wchar *buf, int n) { return rsrc_load_string(inst, id, buf, n); }
static int WINAPI LoadStringA(void *inst, u32 id, char *buf, int n)
{
    if (!buf || n <= 0) return 0;
    const wchar *p;
    int len = rsrc_load_string(inst, id, (wchar *)&p, 0);
    if (len <= 0) { buf[0] = 0; return 0; }
    size_t k = utf16_to_utf8(p, (size_t)len, buf, (size_t)n - 1);
    while (k && (((u8)buf[k - 1] & 0xC0) == 0x80 || (u8)buf[k - 1] >= 0xC0) && k == (size_t)n - 1) k--;   /* no half characters */
    buf[k] = 0;
    return (int)k;
}

#define E(n) { #n, (void *)n }
static const export_t rsrc_k32_exports[] = {
    E(FindResourceA), E(FindResourceExA), E(FindResourceExW), E(FindResourceW), E(LoadResource), E(LockResource),
    E(SizeofResource), E(FreeResource), E(EnumResourceTypesA), E(EnumResourceTypesW), E(EnumResourceNamesA),
    E(EnumResourceNamesW), E(EnumResourceLanguagesA), E(EnumResourceLanguagesW), E(EnumResourceTypesExW),
    E(EnumResourceNamesExW), E(EnumResourceLanguagesExW),
    { NULL, NULL }
};
USER_DLL(rsrc_k32, "kernel32.dll", rsrc_k32_exports);
static const export_t rsrc_user32_exports[] = { E(LoadStringA), E(LoadStringW), { NULL, NULL } };
USER_DLL(rsrc_user32, "user32.dll", rsrc_user32_exports);
