/*
 * filedlg.c - the common file dialogs (comdlg32.dll) inside portals.dll:
 * GetOpenFileNameW/A, GetSaveFileNameW/A, GetFileTitleW/A and
 * CommDlgExtendedError, on our own Windows 11 style dialog (also used by
 * shell32's SHBrowseForFolder and IFileDialog: portals_file_dialog):
 *
 *   address bar (type a path + Enter) and an Up button; a navigation pane
 *   (Desktop, Documents, Downloads, Pictures, Music, Videos from the
 *   registry's Shell Folders, then This PC and the drives); the folder's
 *   contents in a report list view (name, date modified, type, size; folders
 *   first), filtered by the file type box (lpstrFilter); a file name box;
 *   Open/Save and Cancel. Double-click (or Enter) opens a folder or accepts a
 *   file; typing a folder or a full path in the file name box goes there;
 *   *.ext patterns filter. Save: default extension (lpstrDefExt) and the
 *   overwrite prompt (OFN_OVERWRITEPROMPT); Open: OFN_FILEMUSTEXIST /
 *   OFN_PATHMUSTEXIST checks; OFN_ALLOWMULTISELECT returns
 *   "dir\0name\0name\0\0" (explorer style). Hooks and templates are ignored.
 * Every file system access goes through the Win32 files API (kernel32).
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"
#define PFD_IMPL 1
#include "../pfd.h"

#define OFN_READONLY 1
#define OFN_OVERWRITEPROMPT 2
#define OFN_HIDEREADONLY 4
#define OFN_NOCHANGEDIR 8
#define OFN_NOVALIDATE 0x100
#define OFN_ALLOWMULTISELECT 0x200
#define OFN_PATHMUSTEXIST 0x800
#define OFN_FILEMUSTEXIST 0x1000
#define OFN_CREATEPROMPT 0x2000
#define OFN_EXPLORER 0x80000
#define CDERR_STRUCTSIZE 1
#define FNERR_BUFFERTOOSMALL 0x3003
#define WM_NOTIFY 0x004E
#define LVN_ITEMCHANGED (-101)
#define LVN_ITEMACTIVATE (-114)
#define NM_DBLCLK (-3)
#define ID_UP 101
#define ID_ADDR 102
#define ID_NAV 103
#define ID_LIST 104
#define ID_NAME 105
#define ID_FILTER 106
#define ID_NAMELBL 107
#define ID_NEWFOLDER 108

static u32 cd_error;
int WINAPI MessageBoxW(HWND, const wchar *, const wchar *, UINT);
static void SetWindowPos_(HWND h, int x, int y, int cx, int cy);
static u32 WINAPI CommDlgExtendedError(void) { return cd_error; }

typedef struct { u32 attrs; u32 ctime[2], atime[2], mtime[2]; u32 size_hi, size_lo, r0, r1; wchar name[260]; wchar alt[14]; u8 pad[64]; } FINDDATA;   /* WIN32_FIND_DATAW */
typedef void *(WINAPI *findfirst_fn)(const wchar *, FINDDATA *);
typedef BOOL (WINAPI *findnext_fn)(void *, FINDDATA *);
typedef BOOL (WINAPI *findclose_fn)(void *);
typedef DWORD (WINAPI *getattr_fn)(const wchar *);
typedef DWORD (WINAPI *drives_fn)(void);
typedef DWORD (WINAPI *getcwd_fn)(DWORD, wchar *);
typedef BOOL (WINAPI *ft2st_fn)(const u64 *, u16 *);
typedef BOOL (WINAPI *mkdir_fn)(const wchar *, void *);
typedef HRESULT (WINAPI *folderpath_fn)(HWND, int, void *, DWORD, wchar *);
static DWORD file_attr(const wchar *p) { DLLFN(f, "kernel32.dll", "GetFileAttributesW", getattr_fn); return f ? f(p) : 0xFFFFFFFF; }
static int is_dir(const wchar *p) { DWORD a = file_attr(p); return a != 0xFFFFFFFF && (a & 0x10); }
static int exists(const wchar *p) { return file_attr(p) != 0xFFFFFFFF; }

static void wcat(wchar *d, const wchar *s, int n) { int i = wlen(d); for (; s && *s && i < n - 1; s++) d[i++] = *s; d[i] = 0; }
static void wcata(wchar *d, const char *s, int n) { int i = wlen(d); for (; *s && i < n - 1; s++) d[i++] = (wchar)*s; d[i] = 0; }
static void add_slash(wchar *p, int n) { int l = wlen(p); if (l && p[l - 1] != '\\' && l < n - 1) { p[l] = '\\'; p[l + 1] = 0; } }
/* "C:\a\b\..\c" -> "C:\a\c"; also "." components and doubled slashes */
static void normalize(wchar *p)
{
    for (wchar *q = p; *q; q++) if (*q == '/') *q = '\\';
    wchar out[520];
    int n = 0, len = wlen(p);
    int i = 0;
    if (len >= 2 && p[1] == ':') { out[n++] = (wchar)(p[0] >= 'a' && p[0] <= 'z' ? p[0] - 32 : p[0]); out[n++] = ':'; i = 2; }
    int stack[64], ns = 0;
    while (i < len) {
        while (i < len && p[i] == '\\') i++;
        if (i >= len) break;
        int s = i;
        while (i < len && p[i] != '\\') i++;
        int cl = i - s;
        if (cl == 1 && p[s] == '.') continue;
        if (cl == 2 && p[s] == '.' && p[s + 1] == '.') { if (ns) n = stack[--ns]; continue; }
        if (ns < 64) stack[ns++] = n;
        if (n < 510) out[n++] = '\\';
        for (int k = s; k < i && n < 510; k++) out[n++] = p[k];
    }
    if (n == 2 && out[1] == ':') out[n++] = '\\';
    out[n] = 0;
    wcpy(p, out, 520);
}
static int wild_match(const wchar *pat, const wchar *s)
{
    if (!*pat) return !*s;
    if (*pat == '*') { while (*pat == '*') pat++; if (!*pat) return 1; for (; *s; s++) if (wild_match(pat, s)) return 1; return wild_match(pat, s); }
    if (!*s) return 0;
    wchar a = *pat >= 'A' && *pat <= 'Z' ? (wchar)(*pat + 32) : *pat, b = *s >= 'A' && *s <= 'Z' ? (wchar)(*s + 32) : *s;
    if (*pat != '?' && a != b) return 0;
    return wild_match(pat + 1, s + 1);
}
/* a ";"-separated list of patterns ("*.txt;*.log"); "*.*" matches names without a dot too */
static int match_list(const wchar *list, const wchar *name)
{
    if (!list || !*list) return 1;
    wchar one[64];
    while (*list) {
        int k = 0;
        while (*list && *list != ';' && k < 63) one[k++] = *list++;
        one[k] = 0;
        if (*list == ';') list++;
        while (k && one[k - 1] == ' ') one[--k] = 0;
        wchar *o = one;
        while (*o == ' ') o++;
        if (!wicmp(o, (const wchar *)L"*.*") || !wicmp(o, (const wchar *)L"*") || wild_match(o, name)) return 1;
    }
    return 0;
}

/* ==== the dialog ============================================================================ */
typedef struct { wchar name[260]; int dir, drive; u64 size, mtime; } entry;
typedef struct {
    pfd_params *p;
    HWND h, up, addr, nav, list, name, filter, ok, cancel, namelbl;
    wchar cur[520];                        /* "" = This PC */
    entry *e; int ne, cap;
    wchar filt_pat[16][128]; int nfilt;
    wchar nav_path[16][260]; int nnav;
    int done, result;
    void *il;
    int cw, ch;
} fdlg;

typedef void *(WINAPI *ilcreate_fn)(int, int, UINT, int, int);
typedef int (WINAPI *iladd_fn)(void *, HBITMAP, HBITMAP);
typedef HBITMAP (WINAPI *cds_fn)(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD);
typedef BOOL (WINAPI *delobj_fn)(HGDIOBJ);
/* 16x16 icons drawn here: 0 folder, 1 file, 2 drive */
static void *make_icons(void)
{
    DLLFN(ilc, "comctl32.dll", "ImageList_Create", ilcreate_fn);
    DLLFN(ila, "comctl32.dll", "ImageList_Add", iladd_fn);
    DLLFN(cds, "gdi32.dll", "CreateDIBSection", cds_fn);
    DLLFN(del, "gdi32.dll", "DeleteObject", delobj_fn);
    if (!ilc || !ila || !cds) return NULL;
    void *il = ilc(16, 16, 0x20, 3, 1);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = 40; bi.bmiHeader.biWidth = 48; bi.bmiHeader.biHeight = -16; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    u32 *px = NULL;
    HBITMAP bm = cds(NULL, &bi, 0, (void **)&px, NULL, 0);
    if (!bm || !px) return il;
    memset(px, 0, 48 * 16 * 4);
#define P(x, y, c) px[(y) * 48 + (x)] = 0xFF000000u | (c)
    for (int y = 3; y < 14; y++) for (int x = 1; x < 15; x++) P(x, y, y < 5 ? 0xE0A93A : 0xF2C55C);        /* folder */
    for (int x = 1; x < 7; x++) { P(x, 2, 0xE0A93A); }
    for (int x = 1; x < 15; x++) { P(x, 13, 0xC98F25); }
    for (int y = 1; y < 15; y++) for (int x = 19; x < 29; x++) P(x, y, (x == 19 || x == 28 || y == 1 || y == 14) ? 0x8F8277 : 0xFFFFFF);   /* file */
    for (int k = 0; k < 4; k++) for (int j = 0; j <= k; j++) P(28 - 3 + k, 1 + j, 0xD3C7BA);
    for (int y = 5; y < 12; y += 2) for (int x = 21; x < 27; x++) P(x, y, 0xC8BCB0);
    for (int y = 4; y < 13; y++) for (int x = 33; x < 47; x++) P(x, y, (y == 4 || y == 12 || x == 33 || x == 46) ? 0x6B5D52 : 0xD9D2CB);   /* drive */
    for (int x = 35; x < 45; x++) P(x, 10, 0x8F8277);
    P(43, 7, 0x3BB03B); P(44, 7, 0x3BB03B);
#undef P
    if (ila) ila(il, bm, NULL);
    if (del) del(bm);
    return il;
}

static int cmp_entry(const entry *a, const entry *b)
{
    if (a->drive != b->drive) return b->drive - a->drive;
    if (a->dir != b->dir) return b->dir - a->dir;
    return wicmp(a->name, b->name);
}
static void fmt_date(u64 ft, wchar *out, int n)
{
    u16 st[8];
    DLLFN(f, "kernel32.dll", "FileTimeToSystemTime", ft2st_fn);
    out[0] = 0;
    if (!f || !ft || !f(&ft, st)) return;
    char a[40];
    int h = st[4] % 12 ? st[4] % 12 : 12;
    fmt_snprintf(a, sizeof a, "%u/%u/%u %d:%02u %s", st[1], st[3], st[0], h, st[5], st[4] < 12 ? "AM" : "PM");
    a2w(a, out, n);
}
static void fmt_size(u64 s, wchar *out, int n)
{
    char a[32];
    if (s < 1024) fmt_snprintf(a, sizeof a, "%u bytes", (unsigned)s);
    else if (s < 1024ull * 1024) fmt_snprintf(a, sizeof a, "%u KB", (unsigned)((s + 1023) / 1024));
    else fmt_snprintf(a, sizeof a, "%u MB", (unsigned)((s + 1048575) / 1048576));
    a2w(a, out, n);
}
typedef struct { HICON hIcon; int iIcon; DWORD dwAttributes; wchar szDisplayName[260]; wchar szTypeName[80]; } SHFILEINFOW_;
typedef ULONG_PTR (WINAPI *fileinfo_fn)(const wchar *, DWORD, SHFILEINFOW_ *, UINT, UINT);
static void type_of(const wchar *name, int dir, wchar *out, int n)
{
    if (dir) { wcpy(out, (const wchar *)L"File folder", n); return; }
    DLLFN(gfi, "shell32.dll", "SHGetFileInfoW", fileinfo_fn);             /* the file type's name from HKCR ("Text Document") */
    SHFILEINFOW_ fi;
    if (gfi && gfi(name, 0x80, &fi, sizeof fi, 0x400 | 0x10) && fi.szTypeName[0]) { wcpy(out, fi.szTypeName, n); return; }
    const wchar *dot = NULL;
    for (const wchar *q = name; *q; q++) if (*q == '.') dot = q;
    if (!dot || !dot[1]) { wcpy(out, (const wchar *)L"File", n); return; }
    out[0] = 0;
    int k = 0;
    for (const wchar *q = dot + 1; *q && k < n - 8; q++) out[k++] = (*q >= 'a' && *q <= 'z') ? (wchar)(*q - 32) : *q;
    out[k] = 0;
    wcata(out, " File", n);
}

/* list views: LVM_* (W) */
typedef struct { UINT mask; int iItem, iSubItem; UINT state, stateMask; void *pszText; int cchTextMax, iImage; LPARAM lParam; int iIndent; int pad[8]; } LVITEMW_;
typedef struct { UINT mask; int fmt, cx; void *pszText; int cchTextMax, iSubItem, iImage, iOrder; } LVCOLUMNW_;
static void lv_add(HWND lv, int i, const wchar *name, int image, LPARAM lp)
{
    LVITEMW_ it;
    memset(&it, 0, sizeof it);
    it.mask = 1 | 2 | 4; it.iItem = i; it.pszText = (void *)name; it.iImage = image; it.lParam = lp;
    send_msg(lv, 0x104D, 0, (LPARAM)&it);
}
static void lv_sub(HWND lv, int i, int s, const wchar *t)
{
    LVITEMW_ it;
    memset(&it, 0, sizeof it);
    it.iSubItem = s; it.pszText = (void *)t;
    send_msg(lv, 0x1074, (WPARAM)i, (LPARAM)&it);
}

static void log_positions(fdlg *d)
{
    RECT lr;
    SYS(NtGetRect, d->list, 1, &lr);
    int n = d->ne < 12 ? d->ne : 12;
    for (int i = 0; i < n; i++) {
        RECT r;
        r.left = 0;
        if (!send_msg(d->list, 0x100E, (WPARAM)i, (LPARAM)&r)) continue;                /* LVM_GETITEMRECT */
        if (r.bottom > lr.bottom - lr.top) break;
        char a[200];
        w2a(d->e[i].name, a, sizeof a);
        gui_log("[gui] file dialog item %s at %d,%d\n", a, lr.left + 1 + 60, lr.top + 1 + (r.top + r.bottom) / 2);
    }
}

static void fill_list(fdlg *d)
{
    send_msg(d->list, 0x1009, 0, 0);                                                    /* LVM_DELETEALLITEMS */
    d->ne = 0;
    const wchar *pat = d->nfilt ? d->filt_pat[(int)send_msg(d->filter, 0x147, 0, 0) >= 0 ? (int)send_msg(d->filter, 0x147, 0, 0) : 0] : NULL;
    if (!d->cur[0]) {                                                                    /* This PC: the drives */
        DLLFN(gd, "kernel32.dll", "GetLogicalDrives", drives_fn);
        DWORD m = gd ? gd() : 4;
        for (int i = 0; i < 26; i++) if (m & (1u << i)) {
            if (d->ne == d->cap) { int nc = d->cap ? d->cap * 2 : 64; entry *ne = proc_alloc((size_t)nc * sizeof *ne); if (!ne) break; if (d->e) { memcpy(ne, d->e, (size_t)d->ne * sizeof *ne); proc_free(d->e); } d->e = ne; d->cap = nc; }
            entry *e = &d->e[d->ne++];
            memset(e, 0, sizeof *e);
            e->name[0] = (wchar)('A' + i); e->name[1] = ':'; e->name[2] = 0; e->dir = 1; e->drive = 1;
        }
    } else {
        wchar q[540];
        wcpy(q, d->cur, 520);
        add_slash(q, 540);
        wcata(q, "*", 540);
        DLLFN(ff, "kernel32.dll", "FindFirstFileW", findfirst_fn);
        DLLFN(fn, "kernel32.dll", "FindNextFileW", findnext_fn);
        DLLFN(fc, "kernel32.dll", "FindClose", findclose_fn);
        FINDDATA fd;
        void *hf = ff ? ff(q, &fd) : (void *)-1;
        if (hf != (void *)-1 && hf) {
            do {
                if (fd.name[0] == '.' && (!fd.name[1] || (fd.name[1] == '.' && !fd.name[2]))) continue;
                int dir = (fd.attrs & 0x10) != 0;
                if (!dir && d->p->folders) continue;
                if (!dir && !match_list(pat, fd.name)) continue;
                if ((fd.attrs & 6) && !(d->p->flags & 0x10000000)) continue;      /* hidden / system */
                if (d->ne == d->cap) { int nc = d->cap ? d->cap * 2 : 64; entry *ne = proc_alloc((size_t)nc * sizeof *ne); if (!ne) break; if (d->e) { memcpy(ne, d->e, (size_t)d->ne * sizeof *ne); proc_free(d->e); } d->e = ne; d->cap = nc; }
                entry *e = &d->e[d->ne++];
                memset(e, 0, sizeof *e);
                wcpy(e->name, fd.name, 260);
                e->dir = dir; e->size = ((u64)fd.size_hi << 32) | fd.size_lo; e->mtime = fd.mtime[0] | (u64)fd.mtime[1] << 32;
            } while (fn && fn(hf, &fd));
            if (fc) fc(hf);
        }
    }
    for (int i = 1; i < d->ne; i++) { entry t = d->e[i]; int j = i - 1; while (j >= 0 && cmp_entry(&d->e[j], &t) > 0) { d->e[j + 1] = d->e[j]; j--; } d->e[j + 1] = t; }
    for (int i = 0; i < d->ne; i++) {
        entry *e = &d->e[i];
        wchar disp[280];
        if (e->drive) { wcpy(disp, (const wchar *)L"Local Disk (", 280); wcat(disp, e->name, 280); wcata(disp, ")", 280); }
        else wcpy(disp, e->name, 280);
        lv_add(d->list, i, disp, e->drive ? 2 : e->dir ? 0 : 1, i);
        wchar t[64];
        if (!e->drive) { fmt_date(e->mtime, t, 64); lv_sub(d->list, i, 1, t); }
        type_of(e->name, e->dir, t, 64);
        if (e->drive) wcpy(t, (const wchar *)L"Local Disk", 64);
        lv_sub(d->list, i, 2, t);
        if (!e->dir) { fmt_size(e->size, t, 64); lv_sub(d->list, i, 3, t); }
    }
    char a[300];
    w2a(d->cur[0] ? d->cur : (const wchar *)L"This PC", a, sizeof a);
    gui_log("[gui] file dialog folder %s: %d items\n", a, d->ne);
    log_positions(d);
}

static void go(fdlg *d, const wchar *path)
{
    wchar p[520];
    wcpy(p, path ? path : (const wchar *)L"", 520);
    if (p[0]) {
        normalize(p);
        if (!is_dir(p)) { MessageBoxW(d->h, (const wchar *)L"That folder cannot be found.", d->p->title ? d->p->title : (const wchar *)L"Portals", 0x30); return; }
    }
    wcpy(d->cur, p, 520);
    send_msg(d->addr, WM_SETTEXT, 0, (LPARAM)(p[0] ? p : (const wchar *)L"This PC"));
    EnableWindow(d->up, p[0] != 0);
    fill_list(d);
}
static void go_up(fdlg *d)
{
    if (!d->cur[0]) return;
    int l = wlen(d->cur);
    if (l <= 3) { go(d, (const wchar *)L""); return; }
    wchar p[520];
    wcpy(p, d->cur, 520);
    while (l > 0 && p[l - 1] != '\\') l--;
    p[l > 3 ? l - 1 : l] = 0;
    go(d, p);
}

/* the selection -> the file name box */
static void sel_to_name(fdlg *d)
{
    wchar buf[1024];
    buf[0] = 0;
    int i = -1, n = 0;
    while ((i = (int)send_msg(d->list, 0x100C, (WPARAM)i, 2)) >= 0) {             /* LVM_GETNEXTITEM, LVNI_SELECTED */
        if (i >= d->ne || d->e[i].dir) continue;
        if (d->p->multi) { if (n) wcata(buf, " ", 1024); wcata(buf, "\"", 1024); wcat(buf, d->e[i].name, 1024); wcata(buf, "\"", 1024); }
        else wcpy(buf, d->e[i].name, 1024);
        n++;
    }
    if (d->p->multi && n == 1) { wcpy(buf, d->e[(int)send_msg(d->list, 0x100C, (WPARAM)-1, 2)].name, 1024); }
    if (n || d->p->folders) send_msg(d->name, WM_SETTEXT, 0, (LPARAM)buf);
}

static int finish(fdlg *d, const wchar *full)
{
    pfd_params *p = d->p;
    int n = wlen(full);
    if (n + 2 > p->result_cch) { p->result_cch = n + 2; d->result = -1; d->done = 1; return 1; }
    wcpy(p->result, full, p->result_cch);
    p->result[n + 1] = 0;
    int base = n;
    while (base > 0 && full[base - 1] != '\\') base--;
    p->name_offset = base;
    int dot = 0;
    for (int k = base; k < n; k++) if (full[k] == '.') dot = k + 1;
    p->ext_offset = dot ? dot : n;
    d->result = 1; d->done = 1;
    return 1;
}

/* OK: the file name box decides */
static void on_ok(fdlg *d)
{
    pfd_params *p = d->p;
    wchar t[1024];
    t[0] = 0;
    send_msg(d->name, WM_GETTEXT, 1024, (LPARAM)t);
    int tl = wlen(t);
    while (tl && t[tl - 1] == ' ') t[--tl] = 0;
    if (p->folders) {                                               /* a folder: the typed one, the selected one or the current one */
        wchar f[520];
        int sel = (int)send_msg(d->list, 0x100C, (WPARAM)-1, 2);
        if (t[0]) { if (t[1] == ':' || t[0] == '\\') wcpy(f, t, 520); else { wcpy(f, d->cur, 520); add_slash(f, 520); wcat(f, t, 520); } }
        else if (sel >= 0 && sel < d->ne && d->e[sel].dir) { wcpy(f, d->cur, 520); if (f[0]) add_slash(f, 520); wcat(f, d->e[sel].name, 520); }
        else wcpy(f, d->cur, 520);
        normalize(f);
        if (!f[0] || !is_dir(f)) { MessageBoxW(d->h, (const wchar *)L"Choose a folder.", p->title ? p->title : (const wchar *)L"Browse", 0x30); return; }
        finish(d, f);
        return;
    }
    if (!t[0]) {                                                    /* nothing typed: a selected folder opens */
        int sel = (int)send_msg(d->list, 0x100C, (WPARAM)-1, 2);
        if (sel >= 0 && sel < d->ne && d->e[sel].dir) {
            wchar f[520];
            if (d->e[sel].drive) { wcpy(f, d->e[sel].name, 520); add_slash(f, 520); }
            else { wcpy(f, d->cur, 520); add_slash(f, 520); wcat(f, d->e[sel].name, 520); }
            go(d, f);
        }
        return;
    }
    if (p->multi && t[0] == '"') {                                  /* "a" "b" "c" */
        wchar *res = p->result;
        int k = 0, cap = p->result_cch;
        const wchar *q = t;
        int count = 0;
        wchar names[16][260];
        while (*q && count < 16) {
            while (*q == ' ') q++;
            if (*q != '"') break;
            q++;
            int j = 0;
            while (*q && *q != '"' && j < 259) names[count][j++] = *q++;
            names[count][j] = 0;
            if (*q == '"') q++;
            count++;
        }
        if (count == 1) { wchar f[520]; wcpy(f, d->cur, 520); add_slash(f, 520); wcat(f, names[0], 520); finish(d, f); return; }
        int need = wlen(d->cur) + 2;
        for (int i = 0; i < count; i++) need += wlen(names[i]) + 1;
        if (need > cap) { p->result_cch = need; d->result = -1; d->done = 1; return; }
        wcpy(res, d->cur, cap); k = wlen(res) + 1;
        p->name_offset = k;
        for (int i = 0; i < count; i++) { wcpy(res + k, names[i], cap - k); k += wlen(names[i]) + 1; }
        res[k] = 0;
        p->ext_offset = 0;
        d->result = 1; d->done = 1;
        return;
    }
    /* a pattern: filter by it */
    for (int k = 0; t[k]; k++) if (t[k] == '*' || t[k] == '?') {
        if (d->nfilt < 16) { wcpy(d->filt_pat[d->nfilt], t, 128); send_msg(d->filter, 0x143, 0, (LPARAM)t); send_msg(d->filter, 0x14E, (WPARAM)d->nfilt, 0); d->nfilt++; }
        fill_list(d);
        send_msg(d->name, WM_SETTEXT, 0, (LPARAM)L"");
        return;
    }
    wchar f[600];
    if ((t[0] && t[1] == ':') || (t[0] == '\\' && t[1] == '\\')) wcpy(f, t, 520);
    else if (t[0] == '\\') { f[0] = d->cur[0] ? d->cur[0] : 'C'; f[1] = ':'; f[2] = 0; wcat(f, t, 520); }
    else { if (!d->cur[0]) { MessageBoxW(d->h, (const wchar *)L"Choose a folder on a drive first.", p->title ? p->title : (const wchar *)L"Portals", 0x30); return; } wcpy(f, d->cur, 520); add_slash(f, 520); wcat(f, t, 520); }
    normalize(f);
    if (is_dir(f)) { go(d, f); send_msg(d->name, WM_SETTEXT, 0, (LPARAM)L""); return; }
    /* the default extension */
    int base = wlen(f);
    while (base > 0 && f[base - 1] != '\\') base--;
    int has_dot = 0;
    for (int k = base; f[k]; k++) if (f[k] == '.') has_dot = 1;
    if (!has_dot && p->def_ext && *p->def_ext && !exists(f)) {
        const wchar *e = p->def_ext;
        if (*e == '.') e++;
        wcata(f, ".", 600); wcat(f, e, 600);
    }
    wchar dir[520];
    wcpy(dir, f, 520);
    dir[base > 3 ? base - 1 : base] = 0;
    if (((p->flags & OFN_PATHMUSTEXIST) || p->save) && !is_dir(dir)) {
        MessageBoxW(d->h, (const wchar *)L"The path does not exist.\nCheck the path and try again.", p->title ? p->title : (const wchar *)L"Portals", 0x30);
        return;
    }
    if (!p->save && (p->flags & OFN_FILEMUSTEXIST) && !exists(f)) {
        wchar m[700];
        wcpy(m, f + base, 700); wcata(m, "\nFile not found.\nCheck the file name and try again.", 700);
        MessageBoxW(d->h, m, p->title ? p->title : (const wchar *)L"Open", 0x30);
        return;
    }
    if (p->save && (p->flags & OFN_OVERWRITEPROMPT) && exists(f)) {
        wchar m[700];
        wcpy(m, f + base, 700); wcata(m, " already exists.\nDo you want to replace it?", 700);
        if (MessageBoxW(d->h, m, (const wchar *)L"Confirm Save As", 0x34) != 6) return;          /* MB_YESNO | MB_ICONWARNING */
    }
    if (!p->save && (p->flags & OFN_CREATEPROMPT) && !exists(f)) {
        wchar m[700];
        wcpy(m, f + base, 700); wcata(m, " does not exist.\nDo you want to create it?", 700);
        if (MessageBoxW(d->h, m, p->title ? p->title : (const wchar *)L"Open", 0x24) != 6) return;
    }
    finish(d, f);
}

static void activate(fdlg *d, int i)
{
    if (i < 0 || i >= d->ne) return;
    entry *e = &d->e[i];
    if (e->dir) {
        wchar f[520];
        if (e->drive) { wcpy(f, e->name, 520); add_slash(f, 520); }
        else { wcpy(f, d->cur, 520); add_slash(f, 520); wcat(f, e->name, 520); }
        go(d, f);
        return;
    }
    sel_to_name(d);
    on_ok(d);
}

static void layout(fdlg *d)
{
    int W = d->cw, H = d->ch;
    SetWindowPos_(d->up, 12, 12, 40, 30);
    SetWindowPos_(d->addr, 60, 12, W - 72, 30);
    SetWindowPos_(d->nav, 12, 54, 170, H - 54 - 104);
    SetWindowPos_(d->list, 192, 54, W - 204, H - 54 - 104);
    SetWindowPos_(d->namelbl, 192, H - 88, 84, 24);
    SetWindowPos_(d->name, 280, H - 92, W - 280 - 232, 30);
    SetWindowPos_(d->filter, W - 220, H - 92, 208, 200);
    SetWindowPos_(d->ok, W - 232, H - 48, 106, 32);
    SetWindowPos_(d->cancel, W - 118, H - 48, 106, 32);
}
static void SetWindowPos_(HWND h, int x, int y, int cx, int cy)
{
    SYS(NtSetWindowPos, h, 0, (u64)(u32)x | (u64)(u32)y << 32, (u64)(u32)cx | (u64)(u32)cy << 32, 4 | 0x10);
    deliver_sent();
}

static LRESULT WINAPI FileDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    fdlg *d = (fdlg *)SYS(NtGetLong, h, (u64)(s64)-21, 8);
    switch (msg) {
    case WM_ERASEBKGND: {
        RECT r;
        GetClientRect(h, &r);
        pd_fill((HDC)wp, 0, 0, r.right, r.bottom, TH_FACE);
        pd_fill((HDC)wp, 0, r.bottom - 104 + 2, r.right, r.bottom - 104 + 3, 0xE6DED6);
        return 1;
    }
    case WM_SIZE: if (d) { d->cw = (int)(lp & 0xFFFF); d->ch = (int)(lp >> 16); layout(d); InvalidateRect(h, NULL, TRUE); } return 0;
    case WM_COMMAND: {
        if (!d) return 0;
        int id = (int)(wp & 0xFFFF), code = (int)(wp >> 16);
        if (id == 1) on_ok(d);
        else if (id == 2) { d->result = 0; d->done = 1; }
        else if (id == ID_UP) go_up(d);
        else if (id == ID_NAV && code == 1) {                       /* LBN_SELCHANGE */
            int i = (int)send_msg(d->nav, 0x188, 0, 0);
            if (i >= 0 && i < d->nnav) go(d, d->nav_path[i]);
        } else if (id == ID_FILTER && code == 1) fill_list(d);      /* CBN_SELCHANGE */
        return 0;
    }
    case WM_NOTIFY: {
        typedef struct { HWND hwndFrom; UINT_PTR idFrom; UINT code; int iItem, iSubItem; UINT uNewState, uOldState, uChanged; } NMLV;
        NMLV *nm = (NMLV *)lp;
        if (!d || !nm || nm->hwndFrom != d->list) return 0;
        if ((int)nm->code == LVN_ITEMCHANGED && (nm->uNewState & 2) && !(nm->uOldState & 2)) sel_to_name(d);
        else if ((int)nm->code == LVN_ITEMACTIVATE) activate(d, nm->iItem);
        return 0;
    }
    case WM_CLOSE: if (d) { d->result = 0; d->done = 1; } return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

typedef HRESULT (WINAPI *knownpath_fn)(const GUID *, DWORD, void *, wchar **);
static int known(fdlg *d, const char *label, int csidl)
{
    DLLFN(gf, "shell32.dll", "SHGetFolderPathW", folderpath_fn);
    DLLFN(kf, "shell32.dll", "SHGetKnownFolderPath", knownpath_fn);
    wchar path[260];
    path[0] = 0;
    if (csidl < 0) {                                                /* Downloads has no CSIDL */
        static const GUID dl = { 0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B } };
        wchar *p = NULL;
        if (!kf || kf(&dl, 0, NULL, &p) != 0 || !p) return -1;
        wcpy(path, p, 260);
        CoTaskMemFree(p);
    } else if (!gf || gf(NULL, csidl, NULL, 0, path) != 0) return -1;
    if (!is_dir(path) || d->nnav >= 16) return -1;
    wchar w[64];
    a2w(label, w, 64);
    send_msg(d->nav, 0x180, 0, (LPARAM)w);
    wcpy(d->nav_path[d->nnav], path, 260);
    return d->nnav++;
}

int portals_file_dialog(pfd_params *p)
{
    if (!p || !p->result) return 0;
    proc_flush_stdout();
    ctl_register_classes();
    static int reg;
    if (!reg) {
        reg = 1;
        WNDCLASSEX_ wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc; wc.lpfnWndProc = FileDlgProc; wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512);
        wc.lpszClassName = (const wchar *)L"PortalsFileDialog";
        SYS(NtRegisterClass, &wc, 1);
    }
    fdlg d;
    memset(&d, 0, sizeof d);
    d.p = p;
    const wchar *title = p->title ? p->title : p->folders ? (const wchar *)L"Select Folder" : p->save ? (const wchar *)L"Save As" : (const wchar *)L"Open";
    int cw = 760, ch = 480, l, t, r, b;
    nc_metrics(WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME, 0, 0, &l, &t, &r, &b);
    int ww = cw + l + r, wh = ch + t + b;
    HWND ow = p->owner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, p->owner) : NULL;
    RECT wa, orc;
    SYS(NtMetrics, 1, 0, &wa);
    int wx = (wa.right - ww) / 2, wy = (wa.bottom - wh) / 2;
    if (ow && SYS(NtQuery, Q_ISVISIBLE, ow) && SYS(NtGetRect, ow, 1, &orc)) {   /* over the owner, if it fits there */
        int ox = orc.left + (orc.right - orc.left - ww) / 2, oy = orc.top + (orc.bottom - orc.top - wh) / 2;
        if (ox >= wa.left && oy >= wa.top && ox + ww <= wa.right && oy + wh <= wa.bottom) { wx = ox; wy = oy; }
    }
    if (wx + ww > wa.right) wx = wa.right - ww;
    if (wy + wh > wa.bottom) wy = wa.bottom - wh;
    if (wx < 0) wx = 0;
    if (wy < 0) wy = 0;
    d.h = CreateWindowExW(0, (const wchar *)L"PortalsFileDialog", title, WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME,
                          wx, wy, ww, wh, ow, NULL, NULL, NULL);
    if (!d.h) return 0;
    d.cw = cw; d.ch = ch;
    SYS(NtSetLong, d.h, (u64)(s64)-21, &d, 8, 1);
    HWND h = d.h;
    d.up = CreateWindowExW(0, (const wchar *)L"BUTTON", (const wchar *)L"Up", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, h, (HMENU)ID_UP, NULL, NULL);
    d.addr = CreateWindowExW(WS_EX_CLIENTEDGE, (const wchar *)L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 0x80, 0, 0, 10, 10, h, (HMENU)ID_ADDR, NULL, NULL);
    d.nav = CreateWindowExW(0, (const wchar *)L"ListBox", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 1 | WS_VSCROLL, 0, 0, 10, 10, h, (HMENU)ID_NAV, NULL, NULL);
    d.list = CreateWindowExW(WS_EX_CLIENTEDGE, (const wchar *)L"SysListView32", NULL,
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | 1 /* LVS_REPORT */ | 8 /* LVS_SHOWSELALWAYS */ | (p->multi ? 0 : 4 /* LVS_SINGLESEL */),
                             0, 0, 10, 10, h, (HMENU)ID_LIST, NULL, NULL);
    if (!d.list) { DestroyWindow(h); return 0; }
    d.namelbl = CreateWindowExW(0, (const wchar *)L"STATIC", p->folders ? (const wchar *)L"Folder:" : (const wchar *)L"File name:", WS_CHILD | WS_VISIBLE | 0x200,
                                0, 0, 10, 10, h, (HMENU)ID_NAMELBL, NULL, NULL);
    d.name = CreateWindowExW(WS_EX_CLIENTEDGE, (const wchar *)L"EDIT", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 0x80, 0, 0, 10, 10, h, (HMENU)ID_NAME, NULL, NULL);
    d.filter = CreateWindowExW(0, (const wchar *)L"ComboBox", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 3 /* CBS_DROPDOWNLIST */ | WS_VSCROLL,
                               0, 0, 10, 200, h, (HMENU)ID_FILTER, NULL, NULL);
    d.ok = CreateWindowExW(0, (const wchar *)L"BUTTON", p->ok_label ? p->ok_label : p->folders ? (const wchar *)L"Select Folder" : p->save ? (const wchar *)L"Save" : (const wchar *)L"Open",
                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | 1, 0, 0, 10, 10, h, (HMENU)1, NULL, NULL);
    d.cancel = CreateWindowExW(0, (const wchar *)L"BUTTON", (const wchar *)L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, h, (HMENU)2, NULL, NULL);
    /* list view: columns and icons */
    static const struct { const char *n; int cx; } cols[] = { { "Name", 200 }, { "Date modified", 150 }, { "Type", 110 }, { "Size", 82 } };
    for (int i = 0; i < 4; i++) {
        LVCOLUMNW_ c;
        wchar w[32];
        a2w(cols[i].n, w, 32);
        memset(&c, 0, sizeof c);
        c.mask = 1 | 2 | 4; c.cx = cols[i].cx; c.pszText = w; c.fmt = i == 3 ? 1 : 0;
        send_msg(d.list, 0x1061, (WPARAM)i, (LPARAM)&c);
    }
    send_msg(d.list, 0x1036, 0x20, 0x20);                           /* LVS_EX_FULLROWSELECT */
    d.il = make_icons();
    if (d.il) send_msg(d.list, 0x1003, 1, (LPARAM)d.il);            /* LVM_SETIMAGELIST, LVSIL_SMALL */
    /* filters */
    if (p->filters && *p->filters) {
        const wchar *f = p->filters;
        while (*f && d.nfilt < 16) {
            const wchar *pat = f + wlen(f) + 1;
            if (!*pat) break;
            send_msg(d.filter, 0x143, 0, (LPARAM)f);                  /* CB_ADDSTRING */
            wcpy(d.filt_pat[d.nfilt++], pat, 128);
            f = pat + wlen(pat) + 1;
        }
    }
    if (!d.nfilt) { send_msg(d.filter, 0x143, 0, (LPARAM)(p->folders ? L"Folders" : L"All files (*.*)")); wcpy(d.filt_pat[d.nfilt++], (const wchar *)L"*.*", 128); }
    int fi = p->filter_index > 0 && p->filter_index <= d.nfilt ? p->filter_index - 1 : 0;
    send_msg(d.filter, 0x14E, (WPARAM)fi, 0);
    if (p->folders) EnableWindow(d.filter, FALSE);
    /* navigation pane */
    known(&d, "Desktop", 0x10);
    int docs = known(&d, "Documents", 5);
    known(&d, "Downloads", -1);
    known(&d, "Pictures", 0x27); known(&d, "Music", 0xD); known(&d, "Videos", 0xE);
    send_msg(d.nav, 0x180, 0, (LPARAM)L"This PC");
    d.nav_path[d.nnav++][0] = 0;
    {
        DLLFN(gd, "kernel32.dll", "GetLogicalDrives", drives_fn);
        DWORD m = gd ? gd() : 4;
        for (int i = 0; i < 26 && d.nnav < 16; i++) if (m & (1u << i)) {
            char a[24];
            fmt_snprintf(a, sizeof a, "Local Disk (%c:)", 'A' + i);
            wchar w[24];
            a2w(a, w, 24);
            send_msg(d.nav, 0x180, 0, (LPARAM)w);
            d.nav_path[d.nnav][0] = (wchar)('A' + i); d.nav_path[d.nnav][1] = ':'; d.nav_path[d.nnav][2] = '\\'; d.nav_path[d.nnav][3] = 0;
            d.nnav++;
        }
    }
    layout(&d);
    /* the starting folder: lpstrInitialDir, the folder of an initial path, the current directory, Documents */
    wchar start[520];
    start[0] = 0;
    const wchar *iname = p->initial_name;
    if (iname && *iname) {
        int k = wlen(iname);
        while (k > 0 && iname[k - 1] != '\\') k--;
        if (k) { wcpy(start, iname, k + 1 < 520 ? k + 1 : 520); iname += k; }
    }
    if (!start[0] && p->initial_dir && *p->initial_dir) wcpy(start, p->initial_dir, 520);
    if (!start[0] || !is_dir(start)) {                         /* like Windows 10/11: Documents, else the current directory */
        if (docs >= 0) wcpy(start, d.nav_path[docs], 520);
        else { DLLFN(gc, "kernel32.dll", "GetCurrentDirectoryW", getcwd_fn); start[0] = 0; if (gc) gc(520, start); }
    }
    if (iname && *iname) send_msg(d.name, WM_SETTEXT, 0, (LPARAM)iname);
    int owner_enabled = 0;
    if (ow && SYS(NtQuery, Q_ISENABLED, ow)) { EnableWindow(ow, FALSE); owner_enabled = 1; }
    ShowWindow(h, SW_SHOW);
    go(&d, start);
    SetFocus(d.name);
    send_msg(d.name, 0x00B1, 0, (LPARAM)-1);       /* EM_SETSEL: the proposed name is selected, typing replaces it */
    {
        char ta[80];
        w2a(title, ta, sizeof ta);
        gui_log("[gui] file dialog \"%s\" open (%s)\n", ta, p->folders ? "folder" : p->save ? "save" : "open");
        RECT nr; SYS(NtGetRect, d.nav, 1, &nr);
        for (int i = 0; i < d.nnav; i++) {
            wchar w[64]; w[0] = 0;
            send_msg(d.nav, 0x189, (WPARAM)i, (LPARAM)w);
            char a[64]; int k = 0;
            for (int j = 0; w[j] && k < 63; j++) if (w[j] != ' ') a[k++] = (char)w[j];
            a[k] = 0;
            RECT ir;
            if (send_msg(d.nav, 0x198, (WPARAM)i, (LPARAM)&ir) > 0) gui_log("[gui] file dialog nav %s at %d,%d\n", a, nr.left + 1 + 40, nr.top + 1 + (ir.top + ir.bottom) / 2);
        }
        RECT er; SYS(NtGetRect, d.name, 1, &er);
        RECT okr; SYS(NtGetRect, d.ok, 1, &okr);
        gui_log("[gui] file dialog name box at %d,%d, ok at %d,%d\n", (er.left + er.right) / 2, (er.top + er.bottom) / 2, (okr.left + okr.right) / 2, (okr.top + okr.bottom) / 2);
    }

    int quit = 0, quit_code = 0;
    while (!d.done && IsWindow(h)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { quit = 1; quit_code = (int)m.wParam; break; }
        if (m.message == WM_KEYDOWN && (m.hwnd == h || SYS(NtQuery, Q_ISCHILD, h, m.hwnd))) {
            HWND f = GetFocus();
            if (m.wParam == VK_ESCAPE) { d.result = 0; d.done = 1; continue; }
            if (m.wParam == VK_RETURN) {
                if (f == d.addr) {                                     /* the address bar: go there */
                    wchar a[520]; a[0] = 0;
                    send_msg(d.addr, WM_GETTEXT, 520, (LPARAM)a);
                    if (!wicmp(a, (const wchar *)L"This PC")) go(&d, (const wchar *)L""); else go(&d, a);
                } else if (f == d.list) activate(&d, (int)send_msg(d.list, 0x100C, (WPARAM)-1, 1 | 2));
                else if (f == d.cancel) { d.result = 0; d.done = 1; }
                else if (f == d.up) go_up(&d);
                else on_ok(&d);
                continue;
            }
            if (m.wParam == VK_BACK && f != d.addr && f != d.name) { go_up(&d); continue; }
            if (m.wParam == VK_TAB) {
                HWND order[] = { d.name, d.filter, d.ok, d.cancel, d.up, d.addr, d.nav, d.list };
                int k = 8, cur2 = 0;
                for (int i = 0; i < k; i++) if (order[i] == f || (f && GetParent(f) == order[i])) cur2 = i;
                int back = (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0;
                for (int s = 1; s <= k; s++) {
                    HWND nx = order[(cur2 + (back ? k - s : s)) % k];
                    if (SYS(NtQuery, Q_ISENABLED, nx)) { SetFocus(nx); break; }
                }
                continue;
            }
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (owner_enabled && IsWindow(ow)) EnableWindow(ow, TRUE);
    p->filter_index = (int)send_msg(d.filter, 0x147, 0, 0) + 1;
    if (IsWindow(h)) { SYS(NtSetLong, h, (u64)(s64)-21, 0, 8, 1); DestroyWindow(h); }
    if (ow && IsWindow(ow)) { SYS(NtFocus, FOC_SETACTIVE, ow); deliver_sent(); }
    if (quit) SYS(NtPostMessage, 0, WM_QUIT, (u64)(s64)quit_code, 0, 2);
    proc_free(d.e);
    if (d.il) { typedef BOOL (WINAPI *ild_fn)(void *); DLLFN(ild, "comctl32.dll", "ImageList_Destroy", ild_fn); if (ild) ild(d.il); }
    char ra[300];
    w2a(d.result == 1 ? p->result : (const wchar *)L"", ra, sizeof ra);
    gui_log("[gui] file dialog closed: %s %s\n", d.result == 1 ? "OK" : d.result < 0 ? "buffer too small" : "cancelled", ra);
    return d.result;
}

/* ==== GetOpenFileName / GetSaveFileName ============================================================= */
typedef struct {
    DWORD lStructSize; HWND hwndOwner; HINSTANCE hInstance; const void *lpstrFilter; void *lpstrCustomFilter; DWORD nMaxCustFilter;
    DWORD nFilterIndex; void *lpstrFile; DWORD nMaxFile; void *lpstrFileTitle; DWORD nMaxFileTitle; const void *lpstrInitialDir;
    const void *lpstrTitle; DWORD Flags; WORD nFileOffset, nFileExtension; const void *lpstrDefExt; LPARAM lCustData;
    void *lpfnHook; const void *lpTemplateName; void *pvReserved; DWORD dwReserved, FlagsEx;
} OPENFILENAME_;

/* an A string list "a\0b\0\0" as W */
static wchar *multi_a2w(const char *s)
{
    if (!s) return NULL;
    int n = 0;
    while (s[n] || s[n + 1]) n++;
    n += 2;
    wchar *w = proc_alloc((size_t)n * 2 + 4);
    if (!w) return NULL;
    int k = 0;
    for (const char *p = s; *p; p += strlen(p) + 1) { a2w(p, w + k, n - k); k += wlen(w + k) + 1; }
    w[k] = 0;
    return w;
}

static BOOL file_dialog(OPENFILENAME_ *o, int save, int ansi)
{
    cd_error = 0;
    if (!o || o->lStructSize < 76 || !o->lpstrFile) { cd_error = CDERR_STRUCTSIZE; return FALSE; }
    pfd_params p;
    memset(&p, 0, sizeof p);
    p.owner = o->hwndOwner; p.save = save; p.flags = o->Flags;
    p.multi = !save && (o->Flags & OFN_ALLOWMULTISELECT);
    p.filter_index = (int)o->nFilterIndex;
    wchar *filters = NULL, *title = NULL, *idir = NULL, *iname = NULL, *defext = NULL;
    if (ansi) {
        filters = multi_a2w((const char *)o->lpstrFilter);
        title = o->lpstrTitle ? a2w_dup((const char *)o->lpstrTitle) : NULL;
        idir = o->lpstrInitialDir ? a2w_dup((const char *)o->lpstrInitialDir) : NULL;
        iname = a2w_dup((const char *)o->lpstrFile);
        defext = o->lpstrDefExt ? a2w_dup((const char *)o->lpstrDefExt) : NULL;
        p.filters = filters; p.title = title; p.initial_dir = idir; p.initial_name = iname; p.def_ext = defext;
    } else {
        p.filters = o->lpstrFilter; p.title = o->lpstrTitle; p.initial_dir = o->lpstrInitialDir;
        p.initial_name = (const wchar *)o->lpstrFile; p.def_ext = o->lpstrDefExt;
    }
    wchar init_copy[520];
    wcpy(init_copy, p.initial_name ? p.initial_name : (const wchar *)L"", 520);
    p.initial_name = init_copy;
    int cap = (int)o->nMaxFile * (ansi ? 1 : 1);
    wchar *res = proc_alloc((size_t)(cap > 1024 ? cap : 1024) * 2 + 4);
    p.result = res; p.result_cch = cap;
    int r = res ? portals_file_dialog(&p) : 0;
    BOOL ok = FALSE;
    if (r == 1) {
        int total = 0;
        if (p.multi) { while (res[total] || res[total + 1]) total++; total += 2; }
        else total = wlen(res) + 1;
        if (ansi) {
            char *a = (char *)o->lpstrFile;
            int k = 0;
            for (int i = 0; i < total && k < (int)o->nMaxFile - 1; ) {
                if (!res[i]) { a[k++] = 0; i++; continue; }
                char tmp[1040];
                w2a(res + i, tmp, sizeof tmp);
                int tl = (int)strlen(tmp);
                if (k + tl >= (int)o->nMaxFile) break;
                memcpy(a + k, tmp, (size_t)tl);
                k += tl;
                i += wlen(res + i);
            }
            a[k < (int)o->nMaxFile ? k : (int)o->nMaxFile - 1] = 0;
        } else memcpy(o->lpstrFile, res, (size_t)total * 2);
        o->nFileOffset = (WORD)p.name_offset; o->nFileExtension = (WORD)p.ext_offset;
        o->nFilterIndex = (DWORD)p.filter_index;
        if (o->lpstrFileTitle && o->nMaxFileTitle) {
            if (ansi) w2a(res + p.name_offset, (char *)o->lpstrFileTitle, (int)o->nMaxFileTitle);
            else wcpy((wchar *)o->lpstrFileTitle, res + p.name_offset, (int)o->nMaxFileTitle);
        }
        ok = TRUE;
    } else if (r < 0) {
        cd_error = FNERR_BUFFERTOOSMALL;
        if (o->nMaxFile >= 2) { if (ansi) memcpy(o->lpstrFile, &p.result_cch, 2); else ((wchar *)o->lpstrFile)[0] = (wchar)p.result_cch; }
    }
    proc_free(res); proc_free(filters); proc_free(title); proc_free(idir); proc_free(iname); proc_free(defext);
    return ok;
}
static BOOL WINAPI GetOpenFileNameW(void *o) { return file_dialog(o, 0, 0); }
static BOOL WINAPI GetSaveFileNameW(void *o) { return file_dialog(o, 1, 0); }
static BOOL WINAPI GetOpenFileNameA(void *o) { return file_dialog(o, 0, 1); }
static BOOL WINAPI GetSaveFileNameA(void *o) { return file_dialog(o, 1, 1); }
static short WINAPI GetFileTitleW(const wchar *f, wchar *out, WORD n)
{
    if (!f) return -1;
    int k = wlen(f);
    while (k > 0 && f[k - 1] != '\\' && f[k - 1] != '/' && f[k - 1] != ':') k--;
    int need = wlen(f + k) + 1;
    if (!out || n < need) return (short)need;
    wcpy(out, f + k, n);
    return 0;
}
static short WINAPI GetFileTitleA(const char *f, char *out, WORD n)
{
    if (!f) return -1;
    const char *b = f;
    for (const char *q = f; *q; q++) if (*q == '\\' || *q == '/' || *q == ':') b = q + 1;
    int need = (int)strlen(b) + 1;
    if (!out || n < need) return (short)need;
    memcpy(out, b, (size_t)need);
    return 0;
}

/* printing and find/replace dialogs are not there yet */
static BOOL WINAPI PrintDlgW(void *p) { (void)p; cd_error = 0x1008; return FALSE; }            /* PDERR_NODEFAULTPRN */
static HRESULT WINAPI PrintDlgExW(void *p) { (void)p; cd_error = 0x1008; return E_FAIL; }
static BOOL WINAPI PageSetupDlgW(void *p) { (void)p; cd_error = 0x1008; return FALSE; }
static HWND WINAPI FindTextW(void *p) { (void)p; cd_error = 0xFFFF; return NULL; }

extern BOOL WINAPI ChooseColorW(void *c);
extern BOOL WINAPI ChooseColorA(void *c);
extern BOOL WINAPI ChooseFontW(void *c);
extern BOOL WINAPI ChooseFontA(void *c);
#define E(n) { #n, (void *)n }
static const export_t comdlg32_exports[] = {
    E(ChooseColorA), E(ChooseColorW), E(ChooseFontA), E(ChooseFontW), E(CommDlgExtendedError), E(FindTextW),
    { "FindTextA", (void *)FindTextW }, E(GetFileTitleA), E(GetFileTitleW), E(GetOpenFileNameA), E(GetOpenFileNameW),
    E(GetSaveFileNameA), E(GetSaveFileNameW), E(PageSetupDlgW), { "PageSetupDlgA", (void *)PageSetupDlgW }, E(PrintDlgExW),
    { "PrintDlgExA", (void *)PrintDlgExW }, E(PrintDlgW), { "PrintDlgA", (void *)PrintDlgW }, { "ReplaceTextW", (void *)FindTextW },
    { "ReplaceTextA", (void *)FindTextW },
    { NULL, NULL }
};
USER_DLL(comdlg32, "comdlg32.dll", comdlg32_exports);
