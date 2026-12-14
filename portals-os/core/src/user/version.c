/*
 * version.c - version.dll (part of portals.dll): the VERSIONINFO resource
 * of a program or DLL file.
 *
 *   GetFileVersionInfoSize(Ex)A/W, GetFileVersionInfo(Ex)A/W  copy the
 *       RT_VERSION resource (the file is mapped as a data file through the
 *       loader, or the already loaded module is used);
 *   VerQueryValueA/W  walk the VS_VERSIONINFO tree: "\" (VS_FIXEDFILEINFO),
 *       "\VarFileInfo\Translation", "\StringFileInfo\040904B0\ProductName"...
 *
 * The block keeps the UTF-16 resource as Windows does; the size we report
 * is twice the resource plus a little, and VerQueryValueA converts strings
 * to UTF-8 (the ANSI code page) into that second half.
 */
#include "user.h"

typedef int BOOL;
#define TRUE 1
#define FALSE 0
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_RESOURCE_DATA_NOT_FOUND 1812
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_INVALID_PARAMETER 87

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
void *WINAPI LoadLibraryExW(const wchar *name, void *file, u32 flags);
BOOL WINAPI FreeLibrary(void *h);

static wchar *dup_w(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    wchar *w = proc_alloc(2 * n + 2);
    if (w) { size_t k = utf8_to_utf16(s, n, w, n); w[k] = 0; }
    return w;
}

/* the RT_VERSION resource of a file: copied into *out (proc_alloc'd) */
static const void *version_res(const wchar *path, u32 *size, void **mod)
{
    if (!path || !*path) { set_err(ERROR_INVALID_PARAMETER); return NULL; }
    void *m = LoadLibraryExW(path, NULL, 0x22);               /* AS_DATAFILE | AS_IMAGE_RESOURCE */
    if (!m) { set_err(ERROR_FILE_NOT_FOUND); return NULL; }
    const void *r = rsrc_find(m, (const wchar *)16, (const wchar *)1, 0, size);
    if (!r) { FreeLibrary(m); set_err(ERROR_RESOURCE_TYPE_NOT_FOUND); return NULL; }
    *mod = m;
    return r;
}

static u32 WINAPI GetFileVersionInfoSizeW(const wchar *path, u32 *handle)
{
    u32 size;
    void *m;
    if (handle) *handle = 0;
    if (!version_res(path, &size, &m)) return 0;
    FreeLibrary(m);
    return size * 2 + 16;
}
static u32 WINAPI GetFileVersionInfoSizeA(const char *path, u32 *handle)
{
    wchar *w = dup_w(path);
    u32 r = GetFileVersionInfoSizeW(w, handle);
    if (w) proc_free(w);
    return r;
}
static u32 WINAPI GetFileVersionInfoSizeExW(u32 flags, const wchar *path, u32 *handle) { (void)flags; return GetFileVersionInfoSizeW(path, handle); }
static u32 WINAPI GetFileVersionInfoSizeExA(u32 flags, const char *path, u32 *handle) { (void)flags; return GetFileVersionInfoSizeA(path, handle); }

static BOOL WINAPI GetFileVersionInfoW(const wchar *path, u32 handle, u32 len, void *data)
{
    (void)handle;
    u32 size;
    void *m;
    if (!data) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    const void *r = version_res(path, &size, &m);
    if (!r) return FALSE;
    u32 n = size < len ? size : len;
    memcpy(data, r, n);
    if (len > n) memset((u8 *)data + n, 0, len - n);       /* the second half: room for VerQueryValueA */
    FreeLibrary(m);
    if (n >= 2 && *(u16 *)data > n) *(u16 *)data = (u16)n;   /* cut short: say so in the root length */
    return TRUE;
}
static BOOL WINAPI GetFileVersionInfoA(const char *path, u32 handle, u32 len, void *data)
{
    wchar *w = dup_w(path);
    BOOL r = GetFileVersionInfoW(w, handle, len, data);
    if (w) proc_free(w);
    return r;
}
static BOOL WINAPI GetFileVersionInfoExW(u32 f, const wchar *p, u32 h, u32 len, void *d) { (void)f; return GetFileVersionInfoW(p, h, len, d); }
static BOOL WINAPI GetFileVersionInfoExA(u32 f, const char *p, u32 h, u32 len, void *d) { (void)f; return GetFileVersionInfoA(p, h, len, d); }

/* a VS_VERSIONINFO node: wLength, wValueLength, wType, szKey, padding, value, padding, children */
typedef struct { const u8 *p; u16 len, vlen, type; const wchar *key; const u8 *value; u32 vbytes; const u8 *kids, *end; } node;
static u32 al4(u32 v) { return (v + 3) & ~3u; }
static int node_at(const u8 *base, const u8 *p, const u8 *limit, node *n)
{
    if (p + 6 > limit) return 0;
    n->p = p;
    n->len = *(const u16 *)p; n->vlen = *(const u16 *)(p + 2); n->type = *(const u16 *)(p + 4);
    if (n->len < 6 || p + n->len > limit) return 0;
    n->key = (const wchar *)(p + 6);
    u32 k = 0;
    while (p + 6 + 2 * k + 2 <= p + n->len && n->key[k]) k++;
    u32 voff = al4((u32)(p - base) + 6 + 2 * (k + 1)) - (u32)(p - base);
    n->vbytes = n->type == 1 ? 2u * n->vlen : n->vlen;
    if (voff + n->vbytes > n->len) n->vbytes = voff <= n->len ? n->len - voff : 0;
    n->value = p + voff;
    u32 koff = al4((u32)(p - base) + voff + n->vbytes) - (u32)(p - base);
    n->kids = p + (koff < n->len ? koff : n->len);
    n->end = p + n->len;
    return 1;
}
static int key_eq(const wchar *k, const wchar *s, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        wchar a = k[i], b = s[i];
        if (a >= 'a' && a <= 'z') a = (wchar)(a - 32);
        if (b >= 'a' && b <= 'z') b = (wchar)(b - 32);
        if (a != b) return 0;
    }
    return k[n] == 0;
}
static BOOL query(const void *block, const wchar *sub, node *out)
{
    const u8 *base = block;
    node n;
    if (!block || !node_at(base, base, base + *(const u16 *)base, &n)) return FALSE;
    while (sub && *sub) {
        while (*sub == '\\') sub++;
        if (!*sub) break;
        u32 cl = 0;
        while (sub[cl] && sub[cl] != '\\') cl++;
        node c;
        int found = 0;
        for (const u8 *p = n.kids; p < n.end && node_at(base, p, n.end, &c); p = base + al4((u32)(c.end - base))) {
            if (key_eq(c.key, sub, cl)) { found = 1; break; }
        }
        if (!found) return FALSE;
        n = c;
        sub += cl;
    }
    *out = n;
    return TRUE;
}
static BOOL WINAPI VerQueryValueW(const void *block, const wchar *sub, void **buf, u32 *len)
{
    node n;
    if (!buf || !query(block, sub, &n)) { if (len) *len = 0; set_err(ERROR_RESOURCE_TYPE_NOT_FOUND); return FALSE; }
    *buf = (void *)n.value;
    if (len) *len = n.type == 1 ? n.vlen : n.vbytes;
    return n.vbytes > 0 || n.type == 1;
}
static BOOL WINAPI VerQueryValueA(const void *block, const char *sub, void **buf, u32 *len)
{
    wchar *w = dup_w(sub ? sub : "\\");
    node n;
    BOOL ok = w && buf && query(block, w, &n);
    if (w) proc_free(w);
    if (!ok) { if (len) *len = 0; set_err(ERROR_RESOURCE_TYPE_NOT_FOUND); return FALSE; }
    if (n.type != 1) { *buf = (void *)n.value; if (len) *len = n.vbytes; return TRUE; }
    /* a string: UTF-8 copy in the block's second half (first 4 bytes there: bytes used) */
    u8 *b = (u8 *)block;
    u32 total = *(u16 *)b, half = al4(total);
    u32 *used = (u32 *)(b + half);
    u32 chars = n.vlen;
    const wchar *s = (const wchar *)n.value;
    while (chars && !s[chars - 1]) chars--;
    char *dst = (char *)(b + half + 4 + *used);
    u32 room = total + 16 > 4 + *used ? total + 12 - *used : 0;
    if (room < 3 * chars + 1) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    size_t k = utf16_to_utf8(s, chars, dst, 3 * chars);
    dst[k] = 0;
    *used += (u32)k + 1;
    *buf = dst;
    if (len) *len = (u32)k + 1;
    return TRUE;
}

#define E(n) { #n, (void *)n }
static const export_t version_exports[] = {
    E(GetFileVersionInfoA), E(GetFileVersionInfoExA), E(GetFileVersionInfoExW), E(GetFileVersionInfoSizeA),
    E(GetFileVersionInfoSizeExA), E(GetFileVersionInfoSizeExW), E(GetFileVersionInfoSizeW), E(GetFileVersionInfoW),
    E(VerQueryValueA), E(VerQueryValueW),
    { NULL, NULL }
};
USER_DLL(version, "version.dll", version_exports);
