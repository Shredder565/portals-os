/*
 * explorer.exe - the Portals file manager on Portals Core.
 *
 * One window: a navigation bar (back, forward, up, refresh, the address, a
 * search box), a command bar (new folder, cut, copy, paste, rename, delete,
 * sort, view, properties), the places on the left (Home, Desktop, Documents,
 * Downloads, This PC with its drives, the Recycle Bin) and the folder's
 * contents as a details list or large icons.
 *
 * Files are copied, moved and deleted with the Win32 file API (a progress
 * window with Cancel for anything that takes a moment). "Delete" moves to the
 * volume's Recycle Bin: X:\$Recycle.Bin\$R<id>.<ext> with the Windows 10 "$I"
 * record next to it (original path, size, time), so "Restore" puts it back;
 * Shift+Delete, or deleting inside the Recycle Bin, removes for good after a
 * question. "Recycle Bin" shows what every volume holds. Cut/Copy/Paste use CF_HDROP on the
 * clipboard (with "Preferred DropEffect"), dragging uses OLE drag and drop
 * (our IDataObject with CF_HDROP) and WM_DROPFILES. A thread watches the
 * folder with ReadDirectoryChangesW and the list refreshes by itself.
 */
#define COBJMACROS
#include "ui.h"
#include <ole2.h>
#include <shlobj.h>
#include <shellapi.h>
#include <aclapi.h>
#include <sddl.h>

#define NAV_H 52
#define CMD_H 46
#define SIDE_W 204
#define STATUS_H 28
#define ROW_H 30
#define HEAD_H 30
#define WM_FOLDERCHANGED (WM_APP + 1)
#define THISPC L"This PC"
#define RECYCLE L"Recycle Bin"

typedef struct { WCHAR name[260]; DWORD attr; unsigned long long size, total; FILETIME mtime; int icon, sel, rec; WCHAR type[40]; } Item;
/* what the Recycle Bin knows about an item: where its data is now, its record, where it came from */
typedef struct { WCHAR real[MAX_PATH], info[MAX_PATH], orig[MAX_PATH]; } RecInfo;
static RecInfo *rec;
static int nrec, caprec;
static Item *items;
static int nitems, cap_items, *view, nview;                /* view: indexes into items after search and sort */
static WCHAR cur[MAX_PATH] = L"";                          /* the folder shown ("This PC" = the drives) */
static WCHAR hist[32][MAX_PATH];
static int nhist, hpos = -1;
static int sort_col, sort_desc, icons_view, scroll, anchor = -1, hot = -1, hot_btn = -1, hot_side = -1;
static WCHAR filter[64];
static HINSTANCE hInst;
static HWND hMain, hAddr, hSearch, hRename, hProps;
static int rename_idx = -1, navigating;
static Canvas cv;
static UINT CF_DROPEFFECT;
static WCHAR home_dir[MAX_PATH], desk_dir[MAX_PATH], docs_dir[MAX_PATH], down_dir[MAX_PATH];

static char *u8(const WCHAR *w) { static char b[4][400]; static int k; k = (k + 1) & 3; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 400, NULL, NULL); b[k][399] = 0; return b[k]; }
static int is_pc(void) { return !lstrcmpiW(cur, THISPC); }
static int in_recycle(void) { return !lstrcmpiW(cur, RECYCLE); }
static int is_virtual(void) { return is_pc() || in_recycle(); }
static void join(WCHAR *out, const WCHAR *dir, const WCHAR *name)
{
    int n = lstrlenW(dir);
    if (n && dir[n - 1] == L'\\') wsprintfW(out, L"%s%s", dir, name); else wsprintfW(out, L"%s\\%s", dir, name);
}
static const WCHAR *base_name(const WCHAR *p) { const WCHAR *b = p; for (; *p; p++) if (*p == L'\\' && p[1]) b = p + 1; return b; }

/* ==== the folder's contents ==================================================== */
static void type_of(Item *it)
{
    if (it->attr & FILE_ATTRIBUTE_DIRECTORY) { lstrcpyW(it->type, L"File folder"); return; }
    const WCHAR *e = NULL;
    for (const WCHAR *p = it->name; *p; p++) if (*p == L'.') e = p;
    static const WCHAR *k[][2] = { { L".exe", L"Application" }, { L".dll", L"Application extension" }, { L".txt", L"Text document" },
        { L".bmp", L"Bitmap image" }, { L".jpg", L"JPEG image" }, { L".jpeg", L"JPEG image" }, { L".png", L"PNG image" }, { L".ttf", L"TrueType font" },
        { L".wav", L"Wave sound" }, { L".mp3", L"MP3 audio" }, { L".avi", L"Video" }, { L".log", L"Log file" }, { L".ini", L"Configuration settings" },
        { L".efi", L"EFI program" }, { L".img", L"Disk image" }, { L".pem", L"Certificates" } };
    if (e) for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) if (!lstrcmpiW(e, k[i][0])) { lstrcpyW(it->type, k[i][1]); return; }
    if (e && lstrlenW(e) < 10) { WCHAR up[12]; lstrcpyW(up, e + 1); CharUpperW(up); wsprintfW(it->type, L"%s file", up); }
    else lstrcpyW(it->type, L"File");
}
static Item *item_new(void)
{
    if (nitems == cap_items) {
        cap_items = cap_items ? cap_items * 2 : 256;
        items = HeapReAlloc(GetProcessHeap(), 0, items ? items : HeapAlloc(GetProcessHeap(), 0, 16), (SIZE_T)cap_items * sizeof(Item));
        view = HeapReAlloc(GetProcessHeap(), 0, view ? view : HeapAlloc(GetProcessHeap(), 0, 16), (SIZE_T)cap_items * sizeof(int));
    }
    Item *it = &items[nitems++];
    ZeroMemory(it, sizeof *it);
    return it;
}
static int cmp_items(const Item *a, const Item *b)
{
    int da = (a->attr & FILE_ATTRIBUTE_DIRECTORY) != 0, db = (b->attr & FILE_ATTRIBUTE_DIRECTORY) != 0, r = 0;
    if (da != db) return db - da;                          /* folders first */
    if (sort_col == 1) r = CompareFileTime(&a->mtime, &b->mtime);
    else if (sort_col == 2) r = lstrcmpiW(a->type, b->type);
    else if (sort_col == 3) r = a->size < b->size ? -1 : a->size > b->size;
    if (!r) r = lstrcmpiW(a->name, b->name);
    return sort_desc ? -r : r;
}
static int wcontains(const WCHAR *hay, const WCHAR *needle)
{
    WCHAR a[260], b[64];
    lstrcpynW(a, hay, 260); lstrcpynW(b, needle, 64);
    CharLowerW(a); CharLowerW(b);
    int nl = lstrlenW(b), hl = lstrlenW(a);
    for (int i = 0; i + nl <= hl; i++) { int k = 0; while (k < nl && a[i + k] == b[k]) k++; if (k == nl) return 1; }
    return 0;
}
/* ---- the Recycle Bin: X:\$Recycle.Bin on every volume ---------------------------- */
static void recycle_dir(WCHAR drive, WCHAR *out) { wsprintfW(out, L"%c:\\$Recycle.Bin", drive); }
static Item *item_new(void);
static void type_of(Item *it);
static void load_recycle(void)
{
    nrec = 0;
    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; d++) if (drives & (1u << d)) {
        WCHAR dir[16], pat[40], root[4] = { (WCHAR)(L'A' + d), L':', L'\\', 0 };
        UINT dt = GetDriveTypeW(root);
        if (dt != DRIVE_FIXED && dt != DRIVE_REMOVABLE) continue;
        recycle_dir((WCHAR)(L'A' + d), dir);
        wsprintfW(pat, L"%s\\$I*", dir);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (nrec == caprec) {
                caprec = caprec ? caprec * 2 : 32;
                RecInfo *n = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)caprec * sizeof(RecInfo));
                if (rec) { CopyMemory(n, rec, (SIZE_T)nrec * sizeof(RecInfo)); HeapFree(GetProcessHeap(), 0, rec); }
                rec = n;
            }
            RecInfo *ri = &rec[nrec];
            wsprintfW(ri->info, L"%s\\%s", dir, fd.cFileName);
            wsprintfW(ri->real, L"%s\\$R%s", dir, fd.cFileName + 2);
            /* the record: version 2, size, deletion time, path length, path (UTF-16) */
            BYTE b[28 + MAX_PATH * 2];
            DWORD got = 0;
            HANDLE f = CreateFileW(ri->info, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            if (f == INVALID_HANDLE_VALUE) continue;
            BOOL ok = ReadFile(f, b, sizeof b, &got, NULL);
            CloseHandle(f);
            if (!ok || got < 30 || *(LONGLONG *)b != 2) continue;
            DWORD n = *(DWORD *)(b + 24);
            if (n < 2 || n > MAX_PATH || 28 + n * 2 > got) continue;
            CopyMemory(ri->orig, b + 28, n * 2);
            ri->orig[n - 1] = 0;
            DWORD ra = GetFileAttributesW(ri->real);
            if (ra == INVALID_FILE_ATTRIBUTES) continue;                    /* the data is gone: a stale record */
            Item *it = item_new();
            lstrcpynW(it->name, base_name(ri->orig), 260);
            it->attr = ra; it->size = *(unsigned long long *)(b + 8); it->mtime = *(FILETIME *)(b + 16);
            it->icon = ui_icon_for_file(it->name, it->attr);
            it->rec = nrec++;
            type_of(it);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}
static void tree_bytes(const WCHAR *path, unsigned long long *bytes, int *files);
/* move a file or folder to its volume's Recycle Bin */
static int recycle_item(const WCHAR *src)
{
    static DWORD seq;
    WCHAR dir[16], id[8], real[MAX_PATH], info[MAX_PATH], ext[16] = L"";
    if (src[1] != L':') return 0;
    recycle_dir(src[0], dir);
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) {
        if (!CreateDirectoryW(dir, NULL)) return 0;
        SetFileAttributesW(dir, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DIRECTORY);
    }
    DWORD at = GetFileAttributesW(src);
    if (at == INVALID_FILE_ATTRIBUTES) return 0;
    const WCHAR *e = NULL;
    for (const WCHAR *q = base_name(src); *q; q++) if (*q == L'.') e = q;
    if (e && !(at & FILE_ATTRIBUTE_DIRECTORY) && lstrlenW(e) < 12) lstrcpyW(ext, e);
    LARGE_INTEGER pc;
    QueryPerformanceCounter(&pc);
    DWORD r = (DWORD)pc.LowPart * 2654435761u ^ GetTickCount() ^ (++seq * 40503u);
    for (int tries = 0; tries < 50; tries++) {
        static const WCHAR abc[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
        for (int i = 0; i < 6; i++) { id[i] = abc[r % 36]; r = r / 36 + r * 1103515245u + 12345u; }
        id[6] = 0;
        wsprintfW(real, L"%s\\$R%s%s", dir, id, ext);
        wsprintfW(info, L"%s\\$I%s%s", dir, id, ext);
        if (GetFileAttributesW(real) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(info) == INVALID_FILE_ATTRIBUTES) break;
    }
    unsigned long long size = 0;
    int files = 0;
    if (at & FILE_ATTRIBUTE_DIRECTORY) tree_bytes(src, &size, &files);
    else { WIN32_FILE_ATTRIBUTE_DATA fa; if (GetFileAttributesExW(src, GetFileExInfoStandard, &fa)) size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow; }
    if (!MoveFileW(src, real)) return 0;
    BYTE b[28 + MAX_PATH * 2];
    DWORD n = (DWORD)lstrlenW(src) + 1, done = 0;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    *(LONGLONG *)b = 2; *(unsigned long long *)(b + 8) = size; *(FILETIME *)(b + 16) = now; *(DWORD *)(b + 24) = n;
    CopyMemory(b + 28, src, n * 2);
    HANDLE f = CreateFileW(info, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, b, 28 + n * 2, &done, NULL)) {         /* no record: put it back */
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        MoveFileW(real, src);
        return 0;
    }
    CloseHandle(f);
    return 1;
}
static void build_view(void)
{
    nview = 0;
    for (int i = 0; i < nitems; i++) if (!filter[0] || wcontains(items[i].name, filter)) view[nview++] = i;
    if (!is_pc())
        for (int i = 1; i < nview; i++) { int v = view[i], j = i; while (j > 0 && cmp_items(&items[v], &items[view[j - 1]]) < 0) { view[j] = view[j - 1]; j--; } view[j] = v; }
}
static void load_folder(void)
{
    /* keep the selection by name across a refresh */
    WCHAR (*keep)[260] = NULL;
    int nkeep = 0;
    for (int i = 0; i < nitems; i++) if (items[i].sel) nkeep++;
    if (nkeep) { keep = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)nkeep * sizeof *keep); nkeep = 0; for (int i = 0; i < nitems; i++) if (items[i].sel) lstrcpyW(keep[nkeep++], items[i].name); }
    nitems = 0;
    if (is_pc()) {
        DWORD drives = GetLogicalDrives();
        for (int d = 0; d < 26; d++) if (drives & (1u << d)) {
            WCHAR root[4] = { (WCHAR)(L'A' + d), L':', L'\\', 0 }, label[64] = L"", fs[16] = L"";
            ULARGE_INTEGER fr, tot, tf;
            Item *it = item_new();
            GetVolumeInformationW(root, label, 64, NULL, NULL, NULL, fs, 16);
            UINT dt = GetDriveTypeW(root);
            wsprintfW(it->name, L"%s (%c:)", label[0] ? label : dt == DRIVE_REMOVABLE ? L"Removable Disk" : L"Local Disk", L'A' + d);
            it->attr = FILE_ATTRIBUTE_DIRECTORY; it->icon = IC_DRIVE;
            wsprintfW(it->type, L"%s%s", fs[0] ? fs : L"", fs[0] ? L" volume" : L"Volume");
            if (GetDiskFreeSpaceExW(root, &fr, &tot, &tf)) { it->size = fr.QuadPart; it->total = tot.QuadPart; }
        }
    } else if (in_recycle()) {
        load_recycle();
    } else {
        WCHAR pat[MAX_PATH + 4];
        WIN32_FIND_DATAW fd;
        join(pat, cur, L"*");
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..")) continue;
                /* what the system keeps for itself stays out of sight: the Recycle Bin's folder, hidden system files */
                if (!lstrcmpiW(fd.cFileName, L"$Recycle.Bin") || !lstrcmpiW(fd.cFileName, L"System Volume Information") ||
                    (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) == (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
                Item *it = item_new();
                lstrcpynW(it->name, fd.cFileName, 260);
                it->attr = fd.dwFileAttributes; it->mtime = fd.ftLastWriteTime;
                it->size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                it->icon = ui_icon_for_file(it->name, it->attr);
                type_of(it);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    for (int i = 0; i < nitems; i++) for (int k = 0; k < nkeep; k++) if (!lstrcmpiW(items[i].name, keep[k])) items[i].sel = 1;
    if (keep) HeapFree(GetProcessHeap(), 0, keep);
    build_view();
    hot = -1;
}

/* ==== layout ==================================================================== */
enum { BT_BACK, BT_FWD, BT_UP, BT_REFRESH, BT_NEW, BT_CUT, BT_COPY, BT_PASTE, BT_RENAME, BT_DELETE, BT_SORT, BT_VIEW, BT_PROPS, BT_RESTORE, BT_EMPTY, BT_COUNT };
static RECT btn[BT_COUNT], rc_addr, rc_search, rc_list, rc_head, col_r[4];
static const WCHAR *btn_label[BT_COUNT] = { 0, 0, 0, 0, L"New folder", L"Cut", L"Copy", L"Paste", L"Rename", L"Delete", L"Sort", L"View", L"Properties", L"Restore", L"Empty Recycle Bin" };
static const char *btn_id[BT_COUNT] = { "back", "forward", "up", "refresh", "newfolder", "cut", "copy", "paste", "rename", "delete", "sort", "view", "properties", "restore", "empty" };
static const int btn_icon[BT_COUNT] = { IC_BACK, IC_FORWARD, IC_UP, IC_REFRESH, IC_NEWFOLDER, IC_CUT, IC_COPY, IC_PASTE, IC_RENAME, IC_DELETE, IC_SORT, IC_GRID, IC_PROPS, IC_BACK, IC_RECYCLE };
typedef struct { const WCHAR *label; const WCHAR *path; int icon; RECT r; } Place;
static Place places[16];
static int nplaces;
static int CW, CH;
static RECT crumb_r[24];                                  /* the address bar's path parts: click to go there */
static WCHAR crumb_path[24][MAX_PATH];
static int ncrumbs, hot_crumb = -1;

static void layout(void)
{
    RECT rc;
    GetClientRect(hMain, &rc);
    CW = rc.right; CH = rc.bottom;
    for (int i = 0; i < 4; i++) SetRect(&btn[i], 12 + i * 38, 9, 12 + i * 38 + 34, 43);
    int sw = CW > 760 ? 220 : 150;
    SetRect(&rc_search, CW - 12 - sw, 9, CW - 12, 43);
    SetRect(&rc_addr, 12 + 4 * 38 + 8, 9, rc_search.left - 10, 43);
    int x = 12;
    HFONT f = ui_font(13, 0);
    for (int i = BT_NEW; i < BT_COUNT; i++) {
        if ((i == BT_EMPTY || i == BT_RESTORE) && !in_recycle()) { SetRectEmpty(&btn[i]); continue; }
        if (in_recycle() && (i == BT_NEW || i == BT_CUT || i == BT_COPY || i == BT_PASTE || i == BT_RENAME)) { SetRectEmpty(&btn[i]); continue; }
        int w = 34 + cv_text_w(&cv, f, btn_label[i]) + 12;
        if (i >= BT_CUT && i <= BT_DELETE && CW < 1040 && !in_recycle()) w = 36;         /* narrow window: icons only */
        if (i == BT_SORT) x += 10;
        SetRect(&btn[i], x, NAV_H + 6, x + w, NAV_H + CMD_H - 6);
        x += w + 4;
    }
    SetRect(&rc_head, SIDE_W, NAV_H + CMD_H, CW, NAV_H + CMD_H + (icons_view ? 0 : HEAD_H));
    SetRect(&rc_list, SIDE_W, rc_head.bottom, CW, CH - STATUS_H);
    int w2 = in_recycle() ? 250 : 150;                     /* the Recycle Bin shows where each item came from */
    int lw = CW - SIDE_W - 14, wn = lw - 150 - w2 - 100;
    if (wn < 160) wn = 160;
    SetRect(&col_r[0], SIDE_W, 0, SIDE_W + wn, 0);
    SetRect(&col_r[1], col_r[0].right, 0, col_r[0].right + 150, 0);
    SetRect(&col_r[2], col_r[1].right, 0, col_r[1].right + w2, 0);
    SetRect(&col_r[3], col_r[2].right, 0, col_r[2].right + 100, 0);
    /* places */
    nplaces = 0;
    static WCHAR drv[8][4], drvl[8][32];
#define PLACE(l, p, ic) do { places[nplaces].label = l; places[nplaces].path = p; places[nplaces].icon = ic; nplaces++; } while (0)
    PLACE(L"Home", home_dir, IC_HOME); PLACE(L"Desktop", desk_dir, IC_DESKTOP); PLACE(L"Documents", docs_dir, IC_DOCUMENTS);
    PLACE(L"Downloads", down_dir, IC_DOWNLOADS); PLACE(NULL, NULL, 0); PLACE(L"This PC", THISPC, IC_SYSTEM);
    DWORD drives = GetLogicalDrives();
    for (int d = 0, k = 0; d < 26 && k < 8; d++) if (drives & (1u << d)) {
        wsprintfW(drv[k], L"%c:\\", L'A' + d);
        wsprintfW(drvl[k], L"Local Disk (%c:)", L'A' + d);
        PLACE(drvl[k], drv[k], IC_DRIVE);
        k++;
    }
    PLACE(NULL, NULL, 0); PLACE(L"Recycle Bin", RECYCLE, IC_RECYCLE);
    int y = NAV_H + CMD_H + 10;
    for (int i = 0; i < nplaces; i++) {
        if (!places[i].label) { SetRect(&places[i].r, 0, y, 0, y); y += 13; continue; }
        SetRect(&places[i].r, 8, y, SIDE_W - 8, y + 34);
        y += 36;
    }
    if (hSearch) MoveWindow(hSearch, rc_search.left + 34, rc_search.top + 8, rc_search.right - rc_search.left - 44, 19, TRUE);
    if (hAddr) MoveWindow(hAddr, rc_addr.left + 12, rc_addr.top + 8, rc_addr.right - rc_addr.left - 24, 19, TRUE);
}

static int rows_visible(void) { return (rc_list.bottom - rc_list.top) / ROW_H; }
static int icon_cols(void) { int c = (rc_list.right - rc_list.left - 20) / 112; return c < 1 ? 1 : c; }
static int total_rows(void) { return icons_view ? (nview + icon_cols() - 1) / icon_cols() : nview; }
static int vis_rows(void) { return icons_view ? (rc_list.bottom - rc_list.top - 8) / 112 : rows_visible(); }
static void clamp_scroll(void)
{
    int max = total_rows() - vis_rows();
    if (icons_view && (rc_list.bottom - rc_list.top - 8) % 112) max++;
    if (scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
}
static int item_rect(int vi, RECT *r)
{
    if (icons_view) {
        int cols = icon_cols(), row = vi / cols - scroll, col = vi % cols;
        SetRect(r, rc_list.left + 12 + col * 112, rc_list.top + 8 + row * 112, rc_list.left + 12 + col * 112 + 104, rc_list.top + 8 + row * 112 + 106);
    } else SetRect(r, rc_list.left + 6, rc_list.top + (vi - scroll) * ROW_H, rc_list.right - 14, rc_list.top + (vi - scroll + 1) * ROW_H);
    return r->bottom > rc_list.top && r->top < rc_list.bottom;
}
static int item_at(int x, int y)
{
    RECT r;
    if (x < rc_list.left || y < rc_list.top || y >= rc_list.bottom) return -1;
    for (int i = 0; i < nview; i++) if (item_rect(i, &r) && pt_in(x, y, &r)) return i;
    return -1;
}
static int sel_count(void) { int n = 0; for (int i = 0; i < nitems; i++) n += items[i].sel; return n; }
static int first_sel(void) { for (int i = 0; i < nview; i++) if (items[view[i]].sel) return i; return -1; }

static void log_layout(void)
{
    POINT o = { 0, 0 };
    ClientToScreen(hMain, &o);
    for (int i = 0; i < BT_COUNT; i++) if (!IsRectEmpty(&btn[i])) ui_log("[files] button %s at %d,%d\n", btn_id[i], (int)(o.x + (btn[i].left + btn[i].right) / 2), (int)(o.y + (btn[i].top + btn[i].bottom) / 2));
    for (int i = 0; i < nplaces; i++) if (places[i].label) ui_log("[files] place \"%s\" at %d,%d\n", u8(places[i].label), (int)(o.x + 60), (int)(o.y + (places[i].r.top + places[i].r.bottom) / 2));
    ui_log("[files] address at %d,%d search at %d,%d\n", (int)(o.x + (rc_addr.left + rc_addr.right) / 2), (int)(o.y + 26), (int)(o.x + rc_search.left + 80), (int)(o.y + 26));
    for (int c = 0; c < 4; c++) ui_log("[files] column %d at %d,%d\n", c, (int)(o.x + col_r[c].left + 40), (int)(o.y + rc_head.top + 15));
}
static void log_items(void)
{
    POINT o = { 0, 0 };
    RECT r;
    ClientToScreen(hMain, &o);
    ui_log("[files] folder \"%s\": %d items%s\n", u8(cur), nview, filter[0] ? " (filtered)" : "");
    for (int i = 0; i < nview && i < 60; i++) if (item_rect(i, &r))
        ui_log("[files] item \"%s\"%s at %d,%d\n", u8(items[view[i]].name), items[view[i]].sel ? " selected" : "", (int)(o.x + r.left + (icons_view ? 52 : 70)), (int)(o.y + (r.top + r.bottom) / 2));
    for (int i = 0; i < ncrumbs; i++) ui_log("[files] crumb \"%s\" at %d,%d\n", u8(crumb_path[i]), (int)(o.x + (crumb_r[i].left + crumb_r[i].right) / 2), (int)(o.y + rc_addr.top + 17));
}

/* ==== drawing ==================================================================== */
static void draw_button(int i, int icon_only)
{
    RECT *r = &btn[i];
    if (IsRectEmpty(r)) return;
    int w = r->right - r->left, h = r->bottom - r->top;
    int enabled = 1, n = sel_count();
    if ((i == BT_CUT || i == BT_COPY || i == BT_DELETE) && !n) enabled = 0;
    if ((i == BT_RENAME || i == BT_PROPS) && n != 1) enabled = i == BT_PROPS && n == 0 && !is_pc();
    if (i == BT_PASTE && (!IsClipboardFormatAvailable(CF_HDROP) || is_pc())) enabled = 0;
    if (i == BT_NEW && is_pc()) enabled = 0;
    if (i == BT_BACK && hpos <= 0) enabled = 0;
    if (i == BT_FWD && hpos >= nhist - 1) enabled = 0;
    if (i == BT_UP && is_pc()) enabled = 0;
    u32 col = enabled ? T.text : mix(T.panel, T.text, 80);
    if (hot_btn == i && enabled) cv_round(&cv, (float)r->left, (float)r->top, (float)w, (float)h, 5, T.hover, 255);
    int ic = i == BT_VIEW ? (icons_view ? IC_LIST : IC_GRID) : btn_icon[i];
    if (icon_only || w <= 40) { ui_icon(&cv, ic, r->left + (w - 18) / 2.0f, r->top + (h - 18) / 2.0f, 18, col, NULL); return; }
    ui_icon(&cv, ic, (float)(r->left + 9), r->top + (h - 18) / 2.0f, 18, col, NULL);
    cv_text(&cv, ui_font(13, 0), r->left + 34, r->top + (h - 17) / 2, btn_label[i], col);
}

static void draw(void)
{
    cv_size(&cv, CW, CH);
    HFONT f = ui_font(13, 0), fs = ui_font(12, 0);
    cv_fill(&cv, 0, 0, CW, CH, T.bg);
    /* navigation bar */
    cv_fill(&cv, 0, 0, CW, NAV_H, T.panel);
    for (int i = 0; i < 4; i++) draw_button(i, 1);
    cv_round(&cv, (float)rc_addr.left, (float)rc_addr.top, (float)(rc_addr.right - rc_addr.left), 34, 6, T.bg, 255);
    cv_round_line(&cv, (float)rc_addr.left, (float)rc_addr.top, (float)(rc_addr.right - rc_addr.left), 34, 6, 1, T.border, 255);
    if (!IsWindowVisible(hAddr)) {
        /* the path as crumbs: C: > Users > User */
        int x = rc_addr.left + 12;
        ui_icon(&cv, is_pc() ? IC_SYSTEM : in_recycle() ? IC_RECYCLE : IC_FOLDER, (float)x, (float)(rc_addr.top + 8), 18, T.dim, NULL);
        x += 28;
        cv_clip(&cv, rc_addr.left + 4, rc_addr.top, rc_addr.right - rc_addr.left - 8, 34);
        if (is_virtual()) ncrumbs = 0;
        if (is_pc()) cv_text(&cv, f, x, rc_addr.top + 8, THISPC, T.text);
        else if (in_recycle()) cv_text(&cv, f, x, rc_addr.top + 8, L"Recycle Bin", T.text);
        else {
            WCHAR part[MAX_PATH];
            const WCHAR *p = cur;
            ncrumbs = 0;
            while (*p) {
                int n = 0;
                while (*p && *p != L'\\') part[n++] = *p++;
                part[n] = 0;
                if (*p == L'\\') p++;
                if (!n) continue;
                int tw = cv_text_w(&cv, f, part);
                if (ncrumbs < 24) {
                    SetRect(&crumb_r[ncrumbs], x - 5, rc_addr.top + 4, x + tw + 5, rc_addr.top + 30);
                    lstrcpynW(crumb_path[ncrumbs], cur, (int)(p - cur) + 1);
                    int cl = lstrlenW(crumb_path[ncrumbs]);
                    if (cl > 3 && crumb_path[ncrumbs][cl - 1] == L'\\') crumb_path[ncrumbs][cl - 1] = 0;
                    if (cl == 2) lstrcatW(crumb_path[ncrumbs], L"\\");
                    if (hot_crumb == ncrumbs) cv_round(&cv, (float)(x - 5), (float)(rc_addr.top + 4), (float)(tw + 10), 26, 4, T.hover, 255);
                    ncrumbs++;
                }
                cv_text(&cv, f, x, rc_addr.top + 8, part, T.text);
                x += tw + 6;
                if (*p) { ui_icon(&cv, IC_CHEVRON, (float)x, (float)(rc_addr.top + 11), 12, T.dim, NULL); x += 18; }
            }
        }
        cv_unclip(&cv);
    }
    cv_round(&cv, (float)rc_search.left, (float)rc_search.top, (float)(rc_search.right - rc_search.left), 34, 6, T.dark ? T.panel2 : 0xFFFFFF, 255);
    cv_round_line(&cv, (float)rc_search.left, (float)rc_search.top, (float)(rc_search.right - rc_search.left), 34, 6, 1, GetFocus() == hSearch ? T.accent : T.border, 255);
    ui_icon(&cv, IC_SEARCH, (float)(rc_search.left + 10), (float)(rc_search.top + 9), 16, T.dim, NULL);
    /* command bar */
    cv_fill(&cv, 0, NAV_H, CW, CMD_H, T.panel);
    cv_fill(&cv, 0, NAV_H, CW, 1, T.border);
    cv_fill(&cv, 0, NAV_H + CMD_H - 1, CW, 1, T.border);
    for (int i = BT_NEW; i < BT_COUNT; i++) draw_button(i, 0);
    if (!IsRectEmpty(&btn[BT_SORT])) cv_fill(&cv, btn[BT_SORT].left - 8, NAV_H + 12, 1, CMD_H - 24, T.border);
    /* places */
    cv_fill(&cv, 0, NAV_H + CMD_H, SIDE_W, CH - NAV_H - CMD_H, T.panel);
    cv_fill(&cv, SIDE_W - 1, NAV_H + CMD_H, 1, CH - NAV_H - CMD_H, T.border);
    for (int i = 0; i < nplaces; i++) {
        Place *p = &places[i];
        if (!p->label) { cv_fill(&cv, 16, p->r.top + 6, SIDE_W - 32, 1, T.border); continue; }
        int here = !lstrcmpiW(cur, p->path);
        if (here) { cv_round(&cv, (float)p->r.left, (float)p->r.top, (float)(p->r.right - p->r.left), 34, 5, T.sel, 255); cv_round(&cv, (float)p->r.left, (float)(p->r.top + 9), 3, 16, 1.5f, T.accent, 255); }
        else if (hot_side == i) cv_round(&cv, (float)p->r.left, (float)p->r.top, (float)(p->r.right - p->r.left), 34, 5, T.hover, 255);
        ui_icon(&cv, p->icon, (float)(p->r.left + 12), (float)(p->r.top + 8), 18, p->icon == IC_DRIVE || p->icon == IC_RECYCLE ? 0 : T.text, NULL);
        cv_text(&cv, f, p->r.left + 40, p->r.top + 8, p->label, T.text);
    }
    /* the list */
    cv_fill(&cv, SIDE_W, NAV_H + CMD_H, CW - SIDE_W, CH - NAV_H - CMD_H - STATUS_H, T.dark ? T.bg : 0xFFFFFF);
    if (!icons_view) {
        static const WCHAR *heads[4] = { L"Name", L"Date modified", L"Type", L"Size" };
        static const WCHAR *pc_heads[4] = { L"Name", L"Free space", L"Type", L"Total size" };
        static const WCHAR *rb_heads[4] = { L"Name", L"Date deleted", L"Original location", L"Size" };
        const WCHAR **hd = is_pc() ? pc_heads : in_recycle() ? rb_heads : heads;
        for (int c = 0; c < 4; c++) {
            int x = col_r[c].left + (c == 0 ? 44 : 8);
            cv_text(&cv, fs, x, rc_head.top + 8, hd[c], T.dim);
            if (sort_col == c && !is_pc()) {               /* the sort arrow: up = ascending */
                float ax = (float)(x + cv_text_w(&cv, fs, hd[c]) + 12), ay = (float)(rc_head.top + 15);
                if (sort_desc) { cv_line(&cv, ax - 4, ay - 2, ax, ay + 2, 1.3f, T.dim, 255); cv_line(&cv, ax, ay + 2, ax + 4, ay - 2, 1.3f, T.dim, 255); }
                else { cv_line(&cv, ax - 4, ay + 2, ax, ay - 2, 1.3f, T.dim, 255); cv_line(&cv, ax, ay - 2, ax + 4, ay + 2, 1.3f, T.dim, 255); }
            }
            if (c) cv_fill(&cv, col_r[c].left, rc_head.top + 7, 1, HEAD_H - 14, T.border);
        }
        cv_fill(&cv, SIDE_W, rc_head.bottom - 1, CW - SIDE_W, 1, T.border);
    }
    cv_clip(&cv, rc_list.left, rc_list.top, rc_list.right - rc_list.left, rc_list.bottom - rc_list.top);
    for (int i = 0; i < nview; i++) {
        RECT r;
        if (!item_rect(i, &r)) continue;
        Item *it = &items[view[i]];
        int w = r.right - r.left, h = r.bottom - r.top;
        if (it->sel) cv_round(&cv, (float)r.left, (float)r.top + 1, (float)w, (float)h - 2, 5, T.sel, 255);
        else if (hot == i) cv_round(&cv, (float)r.left, (float)r.top + 1, (float)w, (float)h - 2, 5, T.hover, 255);
        WCHAR t[64];
        if (icons_view) {
            ui_icon(&cv, it->icon, (float)(r.left + 28), (float)(r.top + 8), 48, T.text, it->name);
            if (i != rename_idx) cv_text_in(&cv, fs, r.left + 4, r.top + 62, w - 8, 36, it->name, T.text, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
            if (is_pc() && it->total) {
                cv_round(&cv, (float)(r.left + 14), (float)(r.top + 96), (float)(w - 28), 5, 2.5f, T.border, 255);
                cv_round(&cv, (float)(r.left + 14), (float)(r.top + 96), (float)((w - 28) * (double)(it->total - it->size) / it->total), 5, 2.5f, T.accent, 255);
            }
            continue;
        }
        ui_icon(&cv, it->icon, (float)(r.left + 10), (float)(r.top + 5), 20, T.text, it->name);
        cv_clip(&cv, rc_list.left, rc_list.top > r.top ? rc_list.top : r.top, col_r[0].right - rc_list.left - 6, ROW_H);
        if (i != rename_idx) cv_text(&cv, f, r.left + 38, r.top + 6, it->name, T.text);
        cv_clip(&cv, rc_list.left, rc_list.top, rc_list.right - rc_list.left, rc_list.bottom - rc_list.top);
        if (is_pc()) { if (it->total) { ui_fmt_size(it->size, t); cv_text(&cv, f, col_r[1].left + 8, r.top + 6, t, T.dim); } }
        else { ui_fmt_time(&it->mtime, t, 1); cv_text(&cv, f, col_r[1].left + 8, r.top + 6, t, T.dim); }
        if (in_recycle() && it->rec < nrec) {
            WCHAR od[MAX_PATH];
            lstrcpyW(od, rec[it->rec].orig);
            WCHAR *ob = (WCHAR *)base_name(od);
            if (ob > od + 3) ob[-1] = 0; else *ob = 0;
            cv_text_in(&cv, f, col_r[2].left + 8, r.top + 6, col_r[2].right - col_r[2].left - 14, 20, od, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
        } else cv_text_in(&cv, f, col_r[2].left + 8, r.top + 6, 138, 20, it->type, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
        if (is_pc()) { if (it->total) { ui_fmt_size(it->total, t); cv_text_in(&cv, f, col_r[3].left, r.top + 6, 92, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE); } }
        else if (!(it->attr & FILE_ATTRIBUTE_DIRECTORY) || in_recycle()) { ui_fmt_size(it->size, t); cv_text_in(&cv, f, col_r[3].left, r.top + 6, 92, 20, t, T.dim, DT_RIGHT | DT_SINGLELINE); }
    }
    if (!nview) cv_text_in(&cv, f, rc_list.left, rc_list.top + 40, rc_list.right - rc_list.left, 20, filter[0] ? L"No items match your search." : in_recycle() ? L"The Recycle Bin is empty." : L"This folder is empty.", T.dim, DT_CENTER | DT_SINGLELINE);
    cv_unclip(&cv);
    /* scroll bar */
    int tr = total_rows(), vr = vis_rows();
    if (tr > vr && vr > 0) {
        int track = rc_list.bottom - rc_list.top - 8, th = track * vr / tr;
        if (th < 28) th = 28;
        int ty = rc_list.top + 4 + (track - th) * scroll / (tr - vr > 0 ? tr - vr : 1);
        cv_round(&cv, (float)(CW - 10), (float)ty, 5, (float)th, 2.5f, T.dark ? 0x6B5A4C : 0xB9AA9B, 255);
    }
    /* status bar */
    cv_fill(&cv, 0, CH - STATUS_H, CW, STATUS_H, T.panel);
    cv_fill(&cv, 0, CH - STATUS_H, CW, 1, T.border);
    WCHAR st[160], sz[40];
    int n = sel_count();
    unsigned long long bytes = 0;
    for (int i = 0; i < nitems; i++) if (items[i].sel && !(items[i].attr & FILE_ATTRIBUTE_DIRECTORY)) bytes += items[i].size;
    if (n) { ui_fmt_size(bytes, sz); wsprintfW(st, L"%d item%s     %d selected%s%s", nview, nview == 1 ? L"" : L"s", n, bytes ? L"     " : L"", bytes ? sz : L""); }
    else wsprintfW(st, L"%d item%s", nview, nview == 1 ? L"" : L"s");
    cv_text(&cv, fs, 14, CH - STATUS_H + 7, st, T.dim);
}
static void redraw(void) { InvalidateRect(hMain, NULL, FALSE); }

/* ==== navigation ================================================================= */
static HANDLE watch_wake;
static WCHAR watch_path[MAX_PATH];
static CRITICAL_SECTION watch_cs;
static DWORD WINAPI watch_thread(void *arg)
{
    (void)arg;
    static BYTE buf[8192];
    for (;;) {
        WCHAR path[MAX_PATH];
        EnterCriticalSection(&watch_cs);
        lstrcpyW(path, watch_path);
        LeaveCriticalSection(&watch_cs);
        HANDLE d = path[0] ? CreateFileW(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL) : INVALID_HANDLE_VALUE;
        if (d == INVALID_HANDLE_VALUE) { WaitForSingleObject(watch_wake, INFINITE); continue; }
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof ov);
        ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        for (;;) {
            ResetEvent(ov.hEvent);
            if (!ReadDirectoryChangesW(d, buf, sizeof buf, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |
                                       FILE_NOTIFY_CHANGE_LAST_WRITE, NULL, &ov, NULL) && GetLastError() != ERROR_IO_PENDING) { WaitForSingleObject(watch_wake, INFINITE); break; }
            HANDLE hs[2] = { ov.hEvent, watch_wake };
            DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0) { CancelIo(d); break; }                 /* another folder now */
            PostMessageW(hMain, WM_FOLDERCHANGED, 0, 0);
            Sleep(250);                                                     /* a burst of changes: one refresh */
        }
        CloseHandle(ov.hEvent);
        CloseHandle(d);
    }
    return 0;
}
static void watch_set(const WCHAR *path)
{
    EnterCriticalSection(&watch_cs);
    lstrcpyW(watch_path, path);
    LeaveCriticalSection(&watch_cs);
    SetEvent(watch_wake);
}

static void set_title(void)
{
    WCHAR t[MAX_PATH + 16];
    const WCHAR *b = is_pc() ? THISPC : in_recycle() ? L"Recycle Bin" : base_name(cur);
    wsprintfW(t, L"%s - File Explorer", b);
    SetWindowTextW(hMain, t);
}
static void end_rename(int commit);
static void show_folder(int reset_scroll)
{
    load_folder();
    if (reset_scroll) scroll = 0;
    layout();
    clamp_scroll();
    set_title();
    draw();                                                /* (lays out the address bar's parts too) */
    redraw();
    log_items();
}
static int navigate(const WCHAR *path, int record)
{
    WCHAR full[MAX_PATH];
    int pl = lstrlenW(path);
    if (!lstrcmpiW(path, THISPC)) lstrcpyW(full, THISPC);
    else if (!lstrcmpiW(path, RECYCLE) || (pl >= 15 && !lstrcmpiW(path + pl - 12, L"$Recycle.Bin"))) lstrcpyW(full, RECYCLE);
    else {
        if (!GetFullPathNameW(path, MAX_PATH, full, NULL)) lstrcpynW(full, path, MAX_PATH);
        int n = lstrlenW(full);
        if (n > 3 && full[n - 1] == L'\\') full[n - 1] = 0;
        if (n == 2 && full[1] == L':') { full[2] = L'\\'; full[3] = 0; }
        DWORD a = GetFileAttributesW(full);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            if (a != INVALID_FILE_ATTRIBUTES) { ui_open_path(hMain, full); return 1; }
            WCHAR m[MAX_PATH + 80];
            wsprintfW(m, L"Portals cannot find '%s'. Check the spelling and try again.", path);
            MessageBoxW(hMain, m, L"File Explorer", MB_OK | MB_ICONWARNING);
            return 0;
        }
    }
    if (rename_idx >= 0) end_rename(0);
    lstrcpyW(cur, full);
    if (record) {
        if (hpos < 0 || lstrcmpiW(hist[hpos], cur)) {
            if (hpos >= 31) { for (int i = 1; i < 32; i++) lstrcpyW(hist[i - 1], hist[i]); hpos = 30; }
            lstrcpyW(hist[++hpos], cur);
            nhist = hpos + 1;
        }
    }
    filter[0] = 0;
    navigating = 1;                                        /* (emptying the search box must not list the old items) */
    if (hSearch) SetWindowTextW(hSearch, L"");
    navigating = 0;
    for (int i = 0; i < nitems; i++) items[i].sel = 0;
    nitems = nview = 0;
    anchor = -1;
    if (in_recycle()) { WCHAR rd[16]; recycle_dir(L'C', rd); if (GetFileAttributesW(rd) == INVALID_FILE_ATTRIBUTES && CreateDirectoryW(rd, NULL)) SetFileAttributesW(rd, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM); watch_set(rd); }
    else watch_set(is_pc() ? L"" : cur);
    layout();
    log_layout();
    show_folder(1);
    return 1;
}
static void go_up(void)
{
    if (is_pc()) return;
    if (in_recycle()) { navigate(THISPC, 1); return; }
    WCHAR p[MAX_PATH];
    lstrcpyW(p, cur);
    int n = lstrlenW(p);
    if (n <= 3) { navigate(THISPC, 1); return; }
    while (n > 0 && p[n - 1] != L'\\') n--;
    if (n <= 3) p[3] = 0; else p[n - 1] = 0;
    navigate(p, 1);
}

/* ==== file operations =============================================================
 * Copying, moving and deleting run in the window's thread, file by file and
 * (for big files) block by block; between the steps pg_step() lets the
 * progress window paint and take a click on Cancel. The window appears when
 * the work is large or has taken longer than a moment. */
typedef struct {
    HWND wnd;
    int active, cancel, shown, nfiles, ifile;
    const WCHAR *verb;                                     /* "Copying", "Moving", "Deleting" */
    WCHAR dest[MAX_PATH], name[260];
    unsigned long long total, done;
    DWORD t0, last_paint;
    RECT rc_cancel;
    int hot;
} Progress;
static Progress pg;
static Canvas cvPg;

static void tree_bytes(const WCHAR *path, unsigned long long *bytes, int *files)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) return;
    if (!(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { *bytes += ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow; (*files)++; return; }
    WCHAR pat[MAX_PATH], sub[MAX_PATH];
    WIN32_FIND_DATAW fd;
    join(pat, path, L"*");
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..") || lstrlenW(path) + lstrlenW(fd.cFileName) > MAX_PATH - 3) continue;
        join(sub, path, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) tree_bytes(sub, bytes, files);
        else { *bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; (*files)++; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static void pg_draw(void)
{
    RECT rc;
    GetClientRect(pg.wnd, &rc);
    cv_size(&cvPg, rc.right, rc.bottom);
    Canvas *c = &cvPg;
    HFONT f = ui_font(13, 0);
    WCHAR t[MAX_PATH + 80], a[40], b[40];
    cv_fill(c, 0, 0, rc.right, rc.bottom, T.bg);
    if (pg.dest[0]) wsprintfW(t, L"%s %d item%s to %s", pg.verb, pg.nfiles, pg.nfiles == 1 ? L"" : L"s", base_name(pg.dest)[0] ? base_name(pg.dest) : pg.dest);
    else wsprintfW(t, L"%s %d item%s", pg.verb, pg.nfiles, pg.nfiles == 1 ? L"" : L"s");
    cv_text_in(c, ui_font(15, 1), 24, 20, rc.right - 48, 22, t, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
    int pct = pg.total ? (int)(pg.done * 100 / pg.total) : pg.nfiles ? pg.ifile * 100 / pg.nfiles : 0;
    if (pct > 100) pct = 100;
    wsprintfW(t, L"%d%% complete", pct);
    cv_text(c, f, 24, 52, t, T.dim);
    int bw = rc.right - 48;
    cv_round(c, 24, 80, (float)bw, 8, 4, T.border, 255);
    if (pct > 0) cv_round(c, 24, 80, (float)(bw * pct / 100 < 8 ? 8 : bw * pct / 100), 8, 4, T.accent, 255);
    wsprintfW(t, L"Name:  %s", pg.name);
    cv_text_in(c, f, 24, 102, bw, 20, t, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
    ui_fmt_size(pg.done, a); ui_fmt_size(pg.total, b);
    if (pg.total) wsprintfW(t, L"Items remaining:  %d  (%s of %s)", pg.nfiles - pg.ifile > 0 ? pg.nfiles - pg.ifile : 0, a, b);
    else wsprintfW(t, L"Items remaining:  %d", pg.nfiles - pg.ifile > 0 ? pg.nfiles - pg.ifile : 0);
    cv_text_in(c, f, 24, 124, bw, 20, t, T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
    cv_fill(c, 0, rc.bottom - 56, rc.right, 56, T.panel);
    cv_fill(c, 0, rc.bottom - 56, rc.right, 1, T.border);
    SetRect(&pg.rc_cancel, rc.right - 24 - 92, rc.bottom - 43, rc.right - 24, rc.bottom - 13);
    cv_round(c, (float)pg.rc_cancel.left, (float)pg.rc_cancel.top, 92, 30, 5, pg.hot ? T.press : T.hover, 255);
    cv_round_line(c, (float)pg.rc_cancel.left, (float)pg.rc_cancel.top, 92, 30, 5, 1, T.border, 255);
    cv_text_in(c, f, pg.rc_cancel.left, pg.rc_cancel.top, 92, 30, pg.cancel ? L"Cancelling" : L"Cancel", T.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static LRESULT CALLBACK ProgressProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); pg_draw(); cv_show(&cvPg, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_MOUSEMOVE: { int hot = pt_in((short)LOWORD(l), (short)HIWORD(l), &pg.rc_cancel); if (hot != pg.hot) { pg.hot = hot; InvalidateRect(h, NULL, FALSE); } return 0; }
    case WM_LBUTTONUP: if (pt_in((short)LOWORD(l), (short)HIWORD(l), &pg.rc_cancel)) { pg.cancel = 1; ui_log("[files] progress: cancel\n"); InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_KEYDOWN: if (w == VK_ESCAPE) { pg.cancel = 1; InvalidateRect(h, NULL, FALSE); } return 0;
    case WM_CLOSE: pg.cancel = 1; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void pg_begin(const WCHAR *verb, const WCHAR *dest, unsigned long long total, int nfiles)
{
    ZeroMemory(&pg, sizeof pg);
    pg.active = 1; pg.verb = verb; pg.total = total; pg.nfiles = nfiles; pg.t0 = GetTickCount();
    if (dest) lstrcpynW(pg.dest, dest, MAX_PATH);
    EnableWindow(hMain, FALSE);
}
static void pg_show(void)
{
    RECT wr;
    WCHAR t[40];
    GetWindowRect(hMain, &wr);
    wsprintfW(t, L"%s...", pg.verb);
    pg.wnd = CreateWindowExW(0, L"PortalsFilesProgress", t, WS_POPUP | WS_CAPTION | WS_SYSMENU, (wr.left + wr.right) / 2 - 230, (wr.top + wr.bottom) / 2 - 120, 460, 240, hMain, NULL, hInst, NULL);
    ShowWindow(pg.wnd, SW_SHOW);
    pg.shown = 1;
    RECT pr;
    GetWindowRect(pg.wnd, &pr);
    ui_log("[files] progress window: %s %d items, %u KB; cancel at %d,%d\n", u8(pg.verb), pg.nfiles, (unsigned)(pg.total / 1024), (int)(pr.right - 70), (int)(pr.bottom - 30));
}
/* one step done (a file started: name; bytes copied: add). 0 = the user cancelled */
static int pg_step(const WCHAR *name, unsigned long long add)
{
    if (!pg.active) return 1;
    if (name) { lstrcpynW(pg.name, name, 260); pg.ifile++; }
    pg.done += add;
    DWORD now = GetTickCount();
    if (!pg.shown && (pg.total > 4u * 1024 * 1024 || pg.nfiles > 40 || now - pg.t0 > 700)) pg_show();
    if (pg.shown && (now - pg.last_paint > 60 || name)) {
        pg.last_paint = now;
        InvalidateRect(pg.wnd, NULL, FALSE);
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { pg.cancel = 1; PostQuitMessage((int)msg.wParam); break; }
            if (msg.hwnd == pg.wnd || msg.message == WM_PAINT || msg.message == WM_TIMER) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
    }
    return !pg.cancel;
}
static void pg_end(void)
{
    if (!pg.active) return;
    if (pg.shown) ui_log("[files] progress done: %d of %d items, %u KB%s\n", pg.ifile, pg.nfiles, (unsigned)(pg.done / 1024), pg.cancel ? " (cancelled)" : "");
    EnableWindow(hMain, TRUE);
    if (pg.wnd) DestroyWindow(pg.wnd);
    pg.active = 0; pg.wnd = NULL;
    SetForegroundWindow(hMain);
}
static int copy_file(const WCHAR *src, const WCHAR *dst)
{
    if (!pg_step(base_name(src), 0)) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(src, GetFileExInfoStandard, &fa)) return 0;
    unsigned long long size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (size <= 256 * 1024 || !pg.active) { if (!CopyFileW(src, dst, TRUE)) return 0; pg_step(NULL, size); return 1; }
    HANDLE in = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (in == INVALID_HANDLE_VALUE) return 0;
    HANDLE out = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_NEW, fa.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY, NULL);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); return 0; }
    static BYTE buf[256 * 1024];
    int ok = 1;
    for (;;) {
        DWORD got = 0, put = 0;
        if (!ReadFile(in, buf, sizeof buf, &got, NULL)) { ok = 0; break; }
        if (!got) break;
        if (!WriteFile(out, buf, got, &put, NULL) || put != got) { ok = 0; break; }
        if (!pg_step(NULL, got)) { ok = 0; break; }
    }
    if (ok) SetFileTime(out, &fa.ftCreationTime, NULL, &fa.ftLastWriteTime);
    CloseHandle(in); CloseHandle(out);
    if (!ok) DeleteFileW(dst);
    else if (fa.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(dst, fa.dwFileAttributes);
    return ok;
}
static int copy_tree(const WCHAR *src, const WCHAR *dst)
{
    DWORD a = GetFileAttributesW(src);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return copy_file(src, dst);
    if (!CreateDirectoryW(dst, NULL)) return 0;
    WCHAR pat[MAX_PATH], s[MAX_PATH], d[MAX_PATH];
    WIN32_FIND_DATAW fd;
    int ok = 1;
    join(pat, src, L"*");
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 1;
    do {
        if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..")) continue;
        if (lstrlenW(src) + lstrlenW(fd.cFileName) > MAX_PATH - 3 || lstrlenW(dst) + lstrlenW(fd.cFileName) > MAX_PATH - 3) { ok = 0; continue; }
        join(s, src, fd.cFileName); join(d, dst, fd.cFileName);
        if (!copy_tree(s, d)) ok = 0;
        if (pg.cancel) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}
static int delete_tree(const WCHAR *path)
{
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        if (!pg_step(base_name(path), 0)) return 0;
        if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path, a & ~FILE_ATTRIBUTE_READONLY);
        return DeleteFileW(path);
    }
    WCHAR pat[MAX_PATH], s[MAX_PATH];
    WIN32_FIND_DATAW fd;
    join(pat, path, L"*");
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..") || lstrlenW(path) + lstrlenW(fd.cFileName) > MAX_PATH - 3) continue;
            join(s, path, fd.cFileName);
            delete_tree(s);
            if (pg.cancel) break;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (pg.cancel) return 0;
    return RemoveDirectoryW(path);
}
/* a name in dir that is free: "name", "name (2)"... or "name - Copy" */
static void unique_name(const WCHAR *dir, const WCHAR *name, int copy, WCHAR *out)
{
    WCHAR stem[260], ext[64] = L"";
    lstrcpyW(stem, name);
    WCHAR *dot = NULL;
    for (WCHAR *p = stem; *p; p++) if (*p == L'.') dot = p;
    if (dot && dot != stem && lstrlenW(dot) < 60) { lstrcpyW(ext, dot); *dot = 0; }
    join(out, dir, name);
    for (int i = 1; i < 200 && GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES; i++) {
        WCHAR n[300];
        if (copy && i == 1) wsprintfW(n, L"%s - Copy%s", stem, ext);
        else if (copy) wsprintfW(n, L"%s - Copy (%d)%s", stem, i, ext);
        else wsprintfW(n, L"%s (%d)%s", stem, i + 1, ext);
        join(out, dir, n);
    }
}
static int move_any(const WCHAR *src, const WCHAR *dst)
{
    if ((src[0] | 32) == (dst[0] | 32) && MoveFileW(src, dst)) { pg_step(base_name(src), 0); return 1; }
    if (!copy_tree(src, dst)) return 0;                    /* another volume: copy, then remove */
    return delete_tree(src);
}

static void new_folder(void);
static void begin_rename(int vi);
static void do_delete(int permanent)
{
    int n = sel_count();
    if (!n || is_pc()) return;
    if (in_recycle()) permanent = 1;
    if (permanent) {
        WCHAR m[400];
        int fi = first_sel();
        if (n == 1) wsprintfW(m, L"Are you sure you want to permanently delete '%s'?", items[view[fi]].name);
        else wsprintfW(m, L"Are you sure you want to permanently delete these %d items?", n);
        ui_log("[files] confirm permanent delete of %d item%s\n", n, n == 1 ? "" : "s");
        if (MessageBoxW(hMain, m, L"Delete", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    }
    unsigned long long bytes = 0;
    int files = 0;
    if (permanent) for (int i = 0; i < nitems; i++) if (items[i].sel) {
        WCHAR src[MAX_PATH];
        if (in_recycle()) lstrcpyW(src, rec[items[i].rec].real); else join(src, cur, items[i].name);
        tree_bytes(src, &bytes, &files);
    }
    pg_begin(L"Deleting", NULL, 0, permanent ? files : n);
    for (int i = 0; i < nitems && !pg.cancel; i++) {
        if (!items[i].sel) continue;
        WCHAR src[MAX_PATH];
        int ok;
        if (in_recycle()) { RecInfo *ri = &rec[items[i].rec]; ok = delete_tree(ri->real); if (ok) DeleteFileW(ri->info); }
        else {
            join(src, cur, items[i].name);
            if (permanent) ok = delete_tree(src);
            else { pg_step(items[i].name, 0); ok = recycle_item(src); }
        }
        ui_log("[files] deleted \"%s\" (%s)%s\n", u8(items[i].name), permanent ? "permanently" : "to the Recycle Bin", ok ? "" : " FAILED");
        if (!ok && !pg.cancel) {
            WCHAR m[400];
            wsprintfW(m, L"'%s' could not be deleted. It may be in use, or you may not have permission.", items[i].name);
            EnableWindow(hMain, TRUE);
            MessageBoxW(hMain, m, L"Delete", MB_OK | MB_ICONWARNING);
        }
    }
    pg_end();
    show_folder(0);
}
static void restore_selected(void)
{
    if (!in_recycle()) return;
    int done = 0;
    for (int i = 0; i < nitems; i++) {
        if (!items[i].sel || items[i].rec >= nrec) continue;
        RecInfo *ri = &rec[items[i].rec];
        WCHAR dir[MAX_PATH], dst[MAX_PATH];
        lstrcpyW(dir, ri->orig);
        WCHAR *b = (WCHAR *)base_name(dir);
        if (b > dir) b[-1] = 0;
        if (lstrlenW(dir) == 2) lstrcatW(dir, L"\\");
        if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) SHCreateDirectoryExW(NULL, dir, NULL);
        unique_name(dir, items[i].name, 0, dst);           /* something else has that name now: "name (2)" */
        int ok = MoveFileW(ri->real, dst);
        if (ok) { DeleteFileW(ri->info); done++; }
        ui_log("[files] restored \"%s\" -> \"%s\"%s\n", u8(items[i].name), u8(dst), ok ? "" : " FAILED");
    }
    if (!done && sel_count()) MessageBoxW(hMain, L"The item could not be restored to where it came from.", L"Restore", MB_OK | MB_ICONWARNING);
    show_folder(0);
}
static void empty_recycle(void)
{
    if (!nitems) return;
    ui_log("[files] confirm empty recycle bin: %d items\n", nitems);
    if (MessageBoxW(hMain, L"Are you sure you want to permanently delete everything in the Recycle Bin?", L"Empty Recycle Bin", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    pg_begin(L"Deleting", NULL, 0, nitems);
    for (int i = 0; i < nitems && !pg.cancel; i++) if (items[i].rec < nrec) { if (delete_tree(rec[items[i].rec].real)) DeleteFileW(rec[items[i].rec].info); }
    pg_end();
    ui_log("[files] recycle bin emptied\n");
    show_folder(1);
}

static void clip_put(int cut)
{
    int n = sel_count();
    if (!n || is_virtual()) return;
    SIZE_T chars = 1;
    for (int i = 0; i < nitems; i++) if (items[i].sel) chars += (SIZE_T)lstrlenW(cur) + lstrlenW(items[i].name) + 2;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * 2);
    DROPFILES *df = GlobalLock(h);
    df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
    WCHAR *p = (WCHAR *)(df + 1);
    for (int i = 0; i < nitems; i++) if (items[i].sel) { join(p, cur, items[i].name); p += lstrlenW(p) + 1; }
    GlobalUnlock(h);
    HGLOBAL e = GlobalAlloc(GMEM_MOVEABLE, 4);
    *(DWORD *)GlobalLock(e) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    GlobalUnlock(e);
    if (!OpenClipboard(hMain)) { GlobalFree(h); GlobalFree(e); return; }
    EmptyClipboard();
    SetClipboardData(CF_HDROP, h);
    SetClipboardData(CF_DROPEFFECT, e);
    CloseClipboard();
    ui_log("[files] %s %d item%s to the clipboard\n", cut ? "cut" : "copied", n, n == 1 ? "" : "s");
    redraw();
}
/* files from a CF_HDROP block into the folder shown (or into dest) */
static int take_files(HDROP drop, int move, const WCHAR *dest)
{
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0);
    int done = 0, files = 0;
    unsigned long long bytes = 0;
    for (UINT i = 0; i < n; i++) {                         /* how much work it is */
        WCHAR src[MAX_PATH];
        if (!DragQueryFileW(drop, i, src, MAX_PATH)) continue;
        if (move && (src[0] | 32) == (dest[0] | 32)) files++; else tree_bytes(src, &bytes, &files);
    }
    pg_begin(move ? L"Moving" : L"Copying", dest, bytes, files);
    for (UINT i = 0; i < n && !pg.cancel; i++) {
        WCHAR src[MAX_PATH], dst[MAX_PATH], dir[MAX_PATH];
        if (!DragQueryFileW(drop, i, src, MAX_PATH)) continue;
        lstrcpyW(dir, src);
        WCHAR *b = (WCHAR *)base_name(dir);
        WCHAR name[260];
        lstrcpyW(name, b);
        if (b > dir) b[-1] = 0;
        if (lstrlenW(dir) == 2) lstrcatW(dir, L"\\");
        int same_dir = !lstrcmpiW(dir, dest);
        if (move && same_dir) continue;                    /* cut and paste in place: nothing to do */
        int nd = lstrlenW(src), inside = lstrlenW(dest) >= nd;
        for (int k = 0; inside && k < nd; k++) if ((src[k] | 32) != (dest[k] | 32)) inside = 0;
        if (inside && (dest[nd] == L'\\' || !dest[nd]) && (GetFileAttributesW(src) & FILE_ATTRIBUTE_DIRECTORY)) {
            EnableWindow(hMain, TRUE);
            MessageBoxW(hMain, L"The destination folder is inside the folder you are copying.", L"File Explorer", MB_OK | MB_ICONWARNING);
            continue;
        }
        unique_name(dest, name, !move && same_dir, dst);
        int ok = move ? move_any(src, dst) : copy_tree(src, dst);
        if (ok) done++;
        ui_log("[files] %s \"%s\" -> \"%s\"%s\n", move ? "moved" : "copied", u8(src), u8(dst), ok ? "" : pg.cancel ? " CANCELLED" : " FAILED");
    }
    pg_end();
    return done;
}
static void clip_paste(void)
{
    if (is_virtual() || !OpenClipboard(hMain)) return;
    HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
    int move = 0;
    HGLOBAL e = GetClipboardData(CF_DROPEFFECT);
    if (e) { DWORD *p = GlobalLock(e); if (p) { move = (*p & DROPEFFECT_MOVE) != 0; GlobalUnlock(e); } }
    int done = drop ? take_files(drop, move, cur) : 0;
    if (move && done) EmptyClipboard();
    CloseClipboard();
    ui_log("[files] pasted %d item%s into \"%s\"\n", done, done == 1 ? "" : "s", u8(cur));
    show_folder(0);
}

static void new_folder(void)
{
    if (is_virtual()) return;
    WCHAR p[MAX_PATH];
    unique_name(cur, L"New folder", 0, p);
    if (!CreateDirectoryW(p, NULL)) { MessageBoxW(hMain, L"The folder could not be created here.", L"New folder", MB_OK | MB_ICONWARNING); return; }
    ui_log("[files] created folder \"%s\"\n", u8(base_name(p)));
    filter[0] = 0;
    SetWindowTextW(hSearch, L"");
    for (int i = 0; i < nitems; i++) items[i].sel = 0;
    load_folder();
    for (int i = 0; i < nview; i++) if (!lstrcmpiW(items[view[i]].name, base_name(p))) {
        items[view[i]].sel = 1; anchor = i;
        if (!icons_view) { if (i < scroll) scroll = i; if (i >= scroll + rows_visible()) scroll = i - rows_visible() + 1; }
        clamp_scroll();
        redraw();
        log_items();
        begin_rename(i);
        return;
    }
    show_folder(0);
}

static void begin_rename(int vi)
{
    RECT r;
    if (vi < 0 || vi >= nview || is_virtual() || !item_rect(vi, &r)) return;
    rename_idx = vi;
    if (icons_view) MoveWindow(hRename, r.left + 4, r.top + 64, r.right - r.left - 8, 20, TRUE);
    else MoveWindow(hRename, r.left + 36, r.top + 4, col_r[0].right - r.left - 44, 22, TRUE);
    SetWindowTextW(hRename, items[view[vi]].name);
    ShowWindow(hRename, SW_SHOW);
    SetFocus(hRename);
    int n = lstrlenW(items[view[vi]].name), dot = n;
    if (!(items[view[vi]].attr & FILE_ATTRIBUTE_DIRECTORY)) for (int i = n - 1; i > 0; i--) if (items[view[vi]].name[i] == L'.') { dot = i; break; }
    SendMessageW(hRename, EM_SETSEL, 0, dot);
    POINT o = { r.left + 60, (r.top + r.bottom) / 2 };
    ClientToScreen(hMain, &o);
    ui_log("[files] rename box for \"%s\" at %d,%d\n", u8(items[view[vi]].name), (int)o.x, (int)o.y);
    redraw();
}
static void end_rename(int commit)
{
    if (rename_idx < 0) return;
    int vi = rename_idx;
    rename_idx = -1;
    WCHAR nn[260];
    GetWindowTextW(hRename, nn, 260);
    ShowWindow(hRename, SW_HIDE);
    SetFocus(hMain);
    if (commit && nn[0] && vi < nview && lstrcmpW(nn, items[view[vi]].name)) {
        WCHAR a[MAX_PATH], b[MAX_PATH];
        int bad = 0;
        for (WCHAR *p = nn; *p; p++) if (*p == L'\\' || *p == L'/' || *p == L':' || *p == L'*' || *p == L'?' || *p == L'"' || *p == L'<' || *p == L'>' || *p == L'|') bad = 1;
        join(a, cur, items[view[vi]].name); join(b, cur, nn);
        if (bad) MessageBoxW(hMain, L"A file name cannot contain any of these characters:\n\\ / : * ? \" < > |", L"Rename", MB_OK | MB_ICONWARNING);
        else if (!MoveFileW(a, b)) MessageBoxW(hMain, L"The item could not be renamed (is there already one with that name?).", L"Rename", MB_OK | MB_ICONWARNING);
        else {
            ui_log("[files] renamed \"%s\" -> \"%s\"\n", u8(items[view[vi]].name), u8(nn));
            lstrcpyW(items[view[vi]].name, nn);            /* the selection follows the new name */
        }
    }
    show_folder(0);
}

/* ==== properties ==================================================================
 * General (location, size, what a folder contains, dates, attributes; for a
 * drive its space) and a summary of the security descriptor: the owner and
 * who is allowed or denied what (GetNamedSecurityInfo, LookupAccountSid). */
typedef struct { WCHAR who[80], what[48]; int deny, inherited; } AceLine;
typedef struct {
    WCHAR path[MAX_PATH], name[260], type[40], where[MAX_PATH], owner[100];
    DWORD attr; unsigned long long size, free_bytes, total_bytes; int files, folders, drive, deleted; FILETIME ct, mt, at; int icon;
    AceLine ace[6]; int naces, more_aces, sec_ok;
} Props;
static Props props;
static Canvas cvProps;
static RECT props_close;
static void tree_size(const WCHAR *path, Props *p, int depth)
{
    WCHAR pat[MAX_PATH], s[MAX_PATH];
    WIN32_FIND_DATAW fd;
    join(pat, path, L"*");
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { p->folders++; if (depth < 16 && lstrlenW(path) + lstrlenW(fd.cFileName) < MAX_PATH - 3) { join(s, path, fd.cFileName); tree_size(s, p, depth + 1); } }
        else { p->files++; p->size += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static void sid_name(PSID sid, WCHAR *out, int cch)
{
    WCHAR name[64] = L"", dom[64] = L"";
    DWORD nn = 64, nd = 64;
    SID_NAME_USE use;
    out[0] = 0;
    if (LookupAccountSidW(NULL, sid, name, &nn, dom, &nd, &use) && name[0]) {
        if (dom[0] && lstrcmpiW(dom, L"BUILTIN") && lstrcmpiW(dom, L"NT AUTHORITY") && lstrlenW(dom) + lstrlenW(name) + 2 < cch) wsprintfW(out, L"%s\\%s", dom, name);
        else lstrcpynW(out, name, cch);
        return;
    }
    WCHAR *str = NULL;
    if (ConvertSidToStringSidW(sid, &str) && str) { lstrcpynW(out, str, cch); LocalFree(str); }
    else lstrcpynW(out, L"(unknown)", cch);
}
static void rights_name(DWORD m, WCHAR *out)
{
    if (m & GENERIC_ALL) m |= FILE_ALL_ACCESS;
    if (m & GENERIC_READ) m |= FILE_GENERIC_READ;
    if (m & GENERIC_WRITE) m |= FILE_GENERIC_WRITE;
    if (m & GENERIC_EXECUTE) m |= FILE_GENERIC_EXECUTE;
    m &= 0x1F01FF;
    const DWORD modify = FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE;
    if ((m & FILE_ALL_ACCESS) == FILE_ALL_ACCESS) lstrcpyW(out, L"Full control");
    else if ((m & modify) == modify) lstrcpyW(out, L"Modify");
    else if ((m & (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE)) == (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE) && (m & FILE_WRITE_DATA)) lstrcpyW(out, L"Read, write & execute");
    else if ((m & (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE)) == (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE)) lstrcpyW(out, L"Read & execute");
    else if ((m & FILE_GENERIC_READ) == FILE_GENERIC_READ && (m & FILE_WRITE_DATA)) lstrcpyW(out, L"Read & write");
    else if ((m & FILE_GENERIC_READ) == FILE_GENERIC_READ) lstrcpyW(out, L"Read");
    else if (m & FILE_WRITE_DATA) lstrcpyW(out, L"Write");
    else wsprintfW(out, L"Special (0x%X)", (unsigned)m);
}
static void props_security(Props *p)
{
    PSID owner = NULL;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    p->naces = p->more_aces = 0; p->owner[0] = 0;
    if (GetNamedSecurityInfoW(p->path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL, &dacl, NULL, &sd) != ERROR_SUCCESS) return;
    p->sec_ok = 1;
    if (owner) sid_name(owner, p->owner, 100);
    if (!dacl) { lstrcpyW(p->ace[0].who, L"Everyone"); lstrcpyW(p->ace[0].what, L"Full control (no access list)"); p->naces = 1; }
    else for (DWORD i = 0; i < dacl->AceCount; i++) {
        ACE_HEADER *h = NULL;
        if (!GetAce(dacl, i, (void **)&h) || !h) break;
        if (h->AceType != ACCESS_ALLOWED_ACE_TYPE && h->AceType != ACCESS_DENIED_ACE_TYPE) continue;
        if (h->AceFlags & INHERIT_ONLY_ACE) continue;
        ACCESS_ALLOWED_ACE *a = (ACCESS_ALLOWED_ACE *)h;
        if (p->naces >= 6) { p->more_aces++; continue; }
        AceLine *l = &p->ace[p->naces++];
        sid_name((PSID)&a->SidStart, l->who, 80);
        rights_name(a->Mask, l->what);
        l->deny = h->AceType == ACCESS_DENIED_ACE_TYPE; l->inherited = (h->AceFlags & INHERITED_ACE) != 0;
    }
    if (sd) LocalFree(sd);
}
static LRESULT CALLBACK PropsProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT rc;
        HDC dc = BeginPaint(h, &ps);
        GetClientRect(h, &rc);
        cv_size(&cvProps, rc.right, rc.bottom);
        Canvas *c = &cvProps;
        HFONT f = ui_font(13, 0), fb = ui_font(13, 1);
        cv_fill(c, 0, 0, rc.right, rc.bottom, T.bg);
        ui_icon(c, props.icon, 24, 22, 40, T.text, props.name);
        cv_text_in(c, ui_font(15, 1), 80, 24, rc.right - 100, 22, props.name, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
        cv_text(c, f, 80, 46, props.type, T.dim);
        cv_fill(c, 24, 80, rc.right - 48, 1, T.border);
        WCHAR v[8][MAX_PATH + 40], sz[40], sz2[40];
        const WCHAR *lab[8] = { props.deleted ? L"Origin:" : L"Location:", L"Size:", L"Contains:", L"Created:", L"Modified:", L"Accessed:", L"Attributes:", L"Free space:" };
        lstrcpyW(v[0], props.where);
        ui_fmt_size(props.size, sz);
        if (props.size < 1000) wsprintfW(v[1], L"%u bytes", (unsigned)props.size);
        else if (props.size < 1000000000ull) wsprintfW(v[1], L"%s (%u,%03u,%03u bytes)", sz, (unsigned)(props.size / 1000000), (unsigned)(props.size / 1000 % 1000), (unsigned)(props.size % 1000));
        else lstrcpyW(v[1], sz);
        if (props.size >= 1000 && props.size < 1000000) wsprintfW(v[1], L"%s (%u,%03u bytes)", sz, (unsigned)(props.size / 1000), (unsigned)(props.size % 1000));
        if (props.drive) { ui_fmt_size(props.total_bytes, sz); lstrcpyW(v[1], sz); lab[1] = L"Capacity:"; }
        if ((props.attr & FILE_ATTRIBUTE_DIRECTORY) && !props.drive) wsprintfW(v[2], L"%d file%s, %d folder%s", props.files, props.files == 1 ? L"" : L"s", props.folders, props.folders == 1 ? L"" : L"s"); else v[2][0] = 0;
        ui_fmt_time(&props.ct, v[3], 1); ui_fmt_time(&props.mt, v[4], 1); ui_fmt_time(&props.at, v[5], 1);
        if (!props.at.dwLowDateTime && !props.at.dwHighDateTime) v[5][0] = 0;
        wsprintfW(v[6], L"%s%s%s%s", props.attr & FILE_ATTRIBUTE_READONLY ? L"Read-only  " : L"", props.attr & FILE_ATTRIBUTE_HIDDEN ? L"Hidden  " : L"",
                  props.attr & FILE_ATTRIBUTE_SYSTEM ? L"System  " : L"", props.attr & FILE_ATTRIBUTE_ARCHIVE ? L"Archive" : L"");
        if (!v[6][0]) lstrcpyW(v[6], L"(none)");
        v[7][0] = 0;
        if (props.drive) { ui_fmt_size(props.free_bytes, sz); ui_fmt_size(props.total_bytes - props.free_bytes, sz2); wsprintfW(v[7], L"%s  (%s used)", sz, sz2); v[3][0] = v[4][0] = v[5][0] = 0; }
        int y = 96;
        for (int i = 0; i < 8; i++) {
            if (!v[i][0]) continue;
            cv_text(c, f, 24, y, lab[i], T.dim);
            cv_text_in(c, f, 124, y, rc.right - 148, 20, v[i], T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
            y += 26;
        }
        if (props.drive && props.total_bytes) {
            cv_round(c, 124, (float)y + 2, (float)(rc.right - 148), 8, 4, T.border, 255);
            cv_round(c, 124, (float)y + 2, (float)((rc.right - 148) * (double)(props.total_bytes - props.free_bytes) / props.total_bytes) + 8, 8, 4, T.accent, 255);
            y += 22;
        }
        /* security */
        y += 6;
        cv_fill(c, 24, y, rc.right - 48, 1, T.border);
        y += 14;
        cv_text(c, fb, 24, y, L"Security", T.text);
        y += 26;
        if (!props.sec_ok) cv_text(c, f, 24, y, L"The security information cannot be read.", T.dim);
        else {
            cv_text(c, f, 24, y, L"Owner:", T.dim);
            cv_text_in(c, f, 124, y, rc.right - 148, 20, props.owner[0] ? props.owner : L"(none)", T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
            y += 26;
            cv_text(c, f, 24, y, L"Permissions:", T.dim);
            for (int i = 0; i < props.naces; i++) {
                AceLine *a = &props.ace[i];
                ui_icon(c, a->deny ? IC_CLOSE : IC_CHECK, 124, (float)(y + 3), 13, a->deny ? 0xD05040 : 0x6FAE5C, NULL);
                cv_text_in(c, f, 146, y, 150, 20, a->who, T.text, DT_SINGLELINE | DT_END_ELLIPSIS);
                cv_text_in(c, f, 300, y, rc.right - 324, 20, a->what, a->deny ? 0xD05040 : T.dim, DT_SINGLELINE | DT_END_ELLIPSIS);
                y += 24;
            }
            if (props.more_aces) { WCHAR t[40]; wsprintfW(t, L"and %d more", props.more_aces); cv_text(c, f, 146, y, t, T.dim); }
        }
        cv_fill(c, 0, rc.bottom - 56, rc.right, 56, T.panel);
        cv_fill(c, 0, rc.bottom - 56, rc.right, 1, T.border);
        SetRect(&props_close, rc.right - 24 - 92, rc.bottom - 43, rc.right - 24, rc.bottom - 13);
        cv_round(c, (float)props_close.left, (float)props_close.top, 92, 30, 5, T.accent, 255);
        cv_text_in(c, ui_font(13, 1), props_close.left, props_close.top, 92, 30, L"OK", T.accent_text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        cv_show(c, dc, 0, 0);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONUP: if (pt_in((short)LOWORD(l), (short)HIWORD(l), &props_close)) DestroyWindow(h); return 0;
    case WM_KEYDOWN: if (w == VK_RETURN || w == VK_ESCAPE) DestroyWindow(h); return 0;
    case WM_DESTROY: hProps = NULL; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void show_props(void)
{
    int fi = first_sel();
    if (is_virtual() && fi < 0) return;
    ZeroMemory(&props, sizeof props);
    Item *it = fi >= 0 ? &items[view[fi]] : NULL;
    if (it && in_recycle()) { lstrcpyW(props.path, rec[it->rec].real); props.deleted = 1; }
    else if (it && !is_pc()) join(props.path, cur, it->name);
    else if (it) { props.path[0] = it->name[lstrlenW(it->name) - 3]; props.path[1] = L':'; props.path[2] = L'\\'; props.drive = 1; }
    else lstrcpyW(props.path, cur);
    if (!props.drive && lstrlenW(props.path) == 3) props.drive = 1;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(props.path, GetFileExInfoStandard, &fa)) return;
    lstrcpyW(props.name, it ? it->name : props.drive ? cur : base_name(cur));
    props.attr = fa.dwFileAttributes; props.ct = fa.ftCreationTime; props.mt = fa.ftLastWriteTime; props.at = fa.ftLastAccessTime;
    props.size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    props.icon = it ? it->icon : props.drive ? IC_DRIVE : IC_FOLDER;
    if (it) lstrcpyW(props.type, it->type); else lstrcpyW(props.type, props.drive ? L"Volume" : L"File folder");
    lstrcpyW(props.where, props.deleted ? rec[it->rec].orig : props.path);
    if (!props.drive) { WCHAR *b = (WCHAR *)base_name(props.where); if (b > props.where + 3) b[-1] = 0; else if (b > props.where) *b = 0; }
    if (props.drive) {
        ULARGE_INTEGER fr, tot, tf;
        if (GetDiskFreeSpaceExW(props.path, &fr, &tot, &tf)) { props.free_bytes = tf.QuadPart; props.total_bytes = tot.QuadPart; }
    } else if (props.attr & FILE_ATTRIBUTE_DIRECTORY) { props.size = 0; tree_size(props.path, &props, 0); }
    props_security(&props);
    if (hProps) DestroyWindow(hProps);
    RECT wr;
    WCHAR t[300];
    GetWindowRect(hMain, &wr);
    wsprintfW(t, L"%s Properties", props.name);
    int nrows = props.drive ? 4 : 6 + ((props.attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
    int ph = 96 + 26 * nrows + (props.drive ? 22 : 0) + 46 + 26 + 24 * (props.sec_ok ? (props.naces ? props.naces : 1) + (props.more_aces ? 1 : 0) : 0) + 12 + 56 + 34;
    hProps = CreateWindowExW(0, L"PortalsFilesProps", t, WS_POPUP | WS_CAPTION | WS_SYSMENU, wr.left + 120, wr.top + 40, 480, ph, hMain, NULL, hInst, NULL);
    ShowWindow(hProps, SW_SHOW);
    RECT pr;
    GetWindowRect(hProps, &pr);
    ui_log("[files] properties \"%s\": %u bytes, %d files, %d folders, owner \"%s\", %d access entries (%s: %s); OK at %d,%d\n", u8(props.name), (unsigned)props.size, props.files,
           props.folders, u8(props.owner), props.naces + props.more_aces, props.naces ? u8(props.ace[0].who) : "-", props.naces ? u8(props.ace[0].what) : "-",
           (int)(pr.right - 70), (int)(pr.bottom - 30));
}

/* ==== drag and drop: our data object (CF_HDROP of the selection) =================== */
typedef struct { IDataObject i; LONG refs; HGLOBAL drop; } DObj;
static HGLOBAL dup_global(HGLOBAL h)
{
    SIZE_T n = GlobalSize(h);
    HGLOBAL c = GlobalAlloc(GMEM_MOVEABLE, n);
    CopyMemory(GlobalLock(c), GlobalLock(h), n);
    GlobalUnlock(c); GlobalUnlock(h);
    return c;
}
static HRESULT STDMETHODCALLTYPE d_qi(IDataObject *t, REFIID iid, void **o)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDataObject)) { *o = t; IDataObject_AddRef(t); return S_OK; }
    *o = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE d_addref(IDataObject *t) { return (ULONG)InterlockedIncrement(&((DObj *)t)->refs); }
static ULONG STDMETHODCALLTYPE d_release(IDataObject *t)
{
    LONG r = InterlockedDecrement(&((DObj *)t)->refs);
    if (!r) { GlobalFree(((DObj *)t)->drop); HeapFree(GetProcessHeap(), 0, t); }
    return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE d_getdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
    if (!(f->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
    if (f->cfFormat != CF_HDROP) return DV_E_FORMATETC;
    m->hGlobal = dup_global(((DObj *)t)->drop);
    m->tymed = TYMED_HGLOBAL; m->pUnkForRelease = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE d_getdatahere(IDataObject *t, FORMATETC *f, STGMEDIUM *m) { (void)t; (void)f; (void)m; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_query(IDataObject *t, FORMATETC *f) { (void)t; return f->cfFormat == CF_HDROP && (f->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC; }
static HRESULT STDMETHODCALLTYPE d_canon(IDataObject *t, FORMATETC *a, FORMATETC *b) { (void)t; (void)a; b->ptd = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_setdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL r) { (void)t; (void)f; (void)m; (void)r; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_enum(IDataObject *t, DWORD dir, IEnumFORMATETC **o)
{
    (void)t;
    if (dir != DATADIR_GET) return E_NOTIMPL;
    FORMATETC f = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    return SHCreateStdEnumFmtEtc(1, &f, o);
}
static HRESULT STDMETHODCALLTYPE d_dadvise(IDataObject *t, FORMATETC *f, DWORD a, IAdviseSink *s, DWORD *c) { (void)t; (void)f; (void)a; (void)s; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_dunadvise(IDataObject *t, DWORD c) { (void)t; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_enumdadvise(IDataObject *t, IEnumSTATDATA **e) { (void)t; (void)e; return OLE_E_ADVISENOTSUPPORTED; }
static IDataObjectVtbl dvt = { d_qi, d_addref, d_release, d_getdata, d_getdatahere, d_query, d_canon, d_setdata, d_enum, d_dadvise, d_dunadvise, d_enumdadvise };
static HRESULT STDMETHODCALLTYPE s_qi(IDropSource *t, REFIID iid, void **o) { if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDropSource)) { *o = t; return S_OK; } *o = NULL; return E_NOINTERFACE; }
static ULONG STDMETHODCALLTYPE s_addref(IDropSource *t) { (void)t; return 2; }
static ULONG STDMETHODCALLTYPE s_release(IDropSource *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE s_continue(IDropSource *t, BOOL esc, DWORD keys) { (void)t; return esc ? DRAGDROP_S_CANCEL : !(keys & MK_LBUTTON) ? DRAGDROP_S_DROP : S_OK; }
static HRESULT STDMETHODCALLTYPE s_feedback(IDropSource *t, DWORD eff) { (void)t; (void)eff; return DRAGDROP_S_USEDEFAULTCURSORS; }
static IDropSourceVtbl svt = { s_qi, s_addref, s_release, s_continue, s_feedback };
static IDropSource drop_source = { &svt };
static int dragging;

static void start_drag(void)
{
    int n = sel_count();
    if (!n || is_virtual()) return;
    SIZE_T chars = 1;
    for (int i = 0; i < nitems; i++) if (items[i].sel) chars += (SIZE_T)lstrlenW(cur) + lstrlenW(items[i].name) + 2;
    DObj *d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *d);
    d->i.lpVtbl = &dvt; d->refs = 1;
    d->drop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * 2);
    DROPFILES *df = GlobalLock(d->drop);
    df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
    WCHAR *p = (WCHAR *)(df + 1);
    for (int i = 0; i < nitems; i++) if (items[i].sel) { join(p, cur, items[i].name); p += lstrlenW(p) + 1; }
    GlobalUnlock(d->drop);
    DWORD eff = 0;
    ui_log("[files] drag start: %d item%s from \"%s\"\n", n, n == 1 ? "" : "s", u8(cur));
    dragging = 1;
    HRESULT hr = DoDragDrop(&d->i, &drop_source, DROPEFFECT_COPY | DROPEFFECT_MOVE, &eff);
    dragging = 0;
    ui_log("[files] drag end: hr=%08x effect=%u\n", (unsigned)hr, (unsigned)eff);
    IDataObject_Release(&d->i);
    show_folder(0);
}

/* ==== the window ================================================================== */
static void select_only(int vi) { for (int i = 0; i < nitems; i++) items[i].sel = 0; if (vi >= 0) items[view[vi]].sel = 1; anchor = vi; }
static void ensure_visible(int vi)
{
    if (vi < 0) return;
    int row = icons_view ? vi / icon_cols() : vi, vr = vis_rows();
    if (row < scroll) scroll = row;
    if (row >= scroll + vr) scroll = row - vr + 1;
    clamp_scroll();
}
static void open_item(int vi)
{
    if (vi < 0 || vi >= nview) return;
    WCHAR p[MAX_PATH];
    Item *it = &items[view[vi]];
    if (is_pc()) { int n = lstrlenW(it->name); p[0] = it->name[n - 3]; p[1] = L':'; p[2] = L'\\'; p[3] = 0; navigate(p, 1); return; }
    if (in_recycle()) { select_only(vi); show_props(); return; }       /* restore it first to open it */
    join(p, cur, it->name);
    ui_log("[files] open \"%s\"\n", u8(it->name));
    if (it->attr & FILE_ATTRIBUTE_DIRECTORY) navigate(p, 1); else ui_open_path(hMain, p);
}
static void do_button(int i)
{
    switch (i) {
    case BT_BACK: if (hpos > 0) { hpos--; navigate(hist[hpos], 0); } break;
    case BT_FWD: if (hpos < nhist - 1) { hpos++; navigate(hist[hpos], 0); } break;
    case BT_UP: go_up(); break;
    case BT_REFRESH: show_folder(0); break;
    case BT_NEW: new_folder(); break;
    case BT_CUT: clip_put(1); break;
    case BT_COPY: clip_put(0); break;
    case BT_PASTE: clip_paste(); break;
    case BT_RENAME: if (sel_count() == 1) begin_rename(first_sel()); break;
    case BT_DELETE: do_delete((GetKeyState(VK_SHIFT) & 0x8000) != 0); break;
    case BT_SORT: {
        HMENU mn = CreatePopupMenu();
        static const WCHAR *n[4] = { L"Name", L"Date modified", L"Type", L"Size" };
        for (int c = 0; c < 4; c++) AppendMenuW(mn, MF_STRING | (sort_col == c ? MF_CHECKED : 0), 1 + c, n[c]);
        AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING | (!sort_desc ? MF_CHECKED : 0), 10, L"Ascending");
        AppendMenuW(mn, MF_STRING | (sort_desc ? MF_CHECKED : 0), 11, L"Descending");
        POINT p = { btn[BT_SORT].left, btn[BT_SORT].bottom + 2 };
        ClientToScreen(hMain, &p);
        int c = TrackPopupMenu(mn, TPM_RETURNCMD, p.x, p.y, 0, hMain, NULL);
        DestroyMenu(mn);
        if (c >= 1 && c <= 4) sort_col = c - 1; else if (c == 10) sort_desc = 0; else if (c == 11) sort_desc = 1; else break;
        build_view(); redraw(); log_items();
        ui_log("[files] sort by %d %s\n", sort_col, sort_desc ? "descending" : "ascending");
        break;
    }
    case BT_VIEW: icons_view = !icons_view; scroll = 0; layout(); redraw(); log_items(); ui_log("[files] view: %s\n", icons_view ? "large icons" : "details"); break;
    case BT_PROPS: show_props(); break;
    case BT_RESTORE: restore_selected(); break;
    case BT_EMPTY: empty_recycle(); break;
    }
}
static int press_vi = -1, press_x, press_y;

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: DragAcceptFiles(h, TRUE); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: if (hMain) { layout(); clamp_scroll(); redraw(); } return 0;
    case WM_MOVE: return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO *)l)->ptMinTrackSize.x = 640; ((MINMAXINFO *)l)->ptMinTrackSize.y = 400; return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        draw();
        cv_show_wnd(&cv, dc, h);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: ui_edit_colors((HDC)w); if ((HWND)l == hAddr) SetBkColor((HDC)w, RGB((T.bg >> 16) & 255, (T.bg >> 8) & 255, T.bg & 255)); return (LRESULT)ui_edit_brush();
    case WM_COMMAND:
        if ((HWND)l == hSearch && HIWORD(w) == EN_CHANGE && !navigating) {
            GetWindowTextW(hSearch, filter, 64);
            build_view(); scroll = 0; hot = -1;
            redraw();
            log_items();
        }
        if ((HWND)l == hSearch && (HIWORD(w) == EN_SETFOCUS || HIWORD(w) == EN_KILLFOCUS)) redraw();
        if ((HWND)l == hAddr && HIWORD(w) == EN_KILLFOCUS) { ShowWindow(hAddr, SW_HIDE); redraw(); }
        if ((HWND)l == hRename && HIWORD(w) == EN_KILLFOCUS && rename_idx >= 0) end_rename(1);
        return 0;
    case WM_MOUSEMOVE: case 0x02A3: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), hb = -1, hs = -1, hi = -1;
        if (m == WM_MOUSEMOVE) {
            for (int i = 0; i < BT_COUNT; i++) if (pt_in(x, y, &btn[i])) hb = i;
            for (int i = 0; i < nplaces; i++) if (places[i].label && pt_in(x, y, &places[i].r)) hs = i;
            hi = item_at(x, y);
            int hc = -1;
            if (!IsWindowVisible(hAddr)) for (int i = 0; i < ncrumbs; i++) if (pt_in(x, y, &crumb_r[i])) hc = i;
            if (hc != hot_crumb) { hot_crumb = hc; redraw(); }
            if (press_vi >= 0 && (w & MK_LBUTTON) && (x - press_x > 5 || press_x - x > 5 || y - press_y > 5 || press_y - y > 5)) { press_vi = -1; start_drag(); return 0; }
        }
        if (hb != hot_btn || hs != hot_side || hi != hot) { hot_btn = hb; hot_side = hs; hot = hi; redraw(); }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (rename_idx >= 0) end_rename(1);
        SetFocus(h);
        if (m == WM_LBUTTONDOWN && pt_in(x, y, &rc_addr)) {
            for (int i = 0; i < ncrumbs; i++) if (pt_in(x, y, &crumb_r[i])) { WCHAR to[MAX_PATH]; lstrcpyW(to, crumb_path[i]); hot_crumb = -1; ui_log("[files] crumb click \"%s\"\n", u8(to)); navigate(to, 1); return 0; }
            SetWindowTextW(hAddr, is_virtual() ? (is_pc() ? THISPC : RECYCLE) : cur);
            ShowWindow(hAddr, SW_SHOW); SetFocus(hAddr); SendMessageW(hAddr, EM_SETSEL, 0, -1);
            redraw();
            return 0;
        }
        if (m == WM_LBUTTONDOWN && pt_in(x, y, &rc_search)) { SetFocus(hSearch); return 0; }
        if (m == WM_LBUTTONDOWN && y >= rc_head.top && y < rc_head.bottom && x >= SIDE_W && !is_pc()) {
            for (int c = 0; c < 4; c++) if (x >= col_r[c].left && x < col_r[c].right) { if (sort_col == c) sort_desc = !sort_desc; else { sort_col = c; sort_desc = 0; } }
            build_view(); redraw(); log_items();
            ui_log("[files] sort by %d %s\n", sort_col, sort_desc ? "descending" : "ascending");
            return 0;
        }
        if (x >= rc_list.left && y >= rc_list.top && y < rc_list.bottom) {
            int vi = item_at(x, y);
            int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (m == WM_RBUTTONDOWN) { if (vi < 0 || !items[view[vi]].sel) select_only(vi); }
            else if (vi < 0) select_only(-1);
            else if (ctrl) { items[view[vi]].sel ^= 1; anchor = vi; }
            else if (shift && anchor >= 0) { for (int i = 0; i < nitems; i++) items[i].sel = 0; for (int i = (anchor < vi ? anchor : vi); i <= (anchor > vi ? anchor : vi); i++) items[view[i]].sel = 1; }
            else { if (!items[view[vi]].sel) select_only(vi); else anchor = vi; press_vi = vi; press_x = x; press_y = y; }
            redraw();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        if (press_vi >= 0) {                               /* a click (no drag) on one of several selected items: only it stays */
            int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (!ctrl && sel_count() > 1 && item_at(x, y) == press_vi) { select_only(press_vi); redraw(); }
            press_vi = -1;
        }
        for (int i = 0; i < BT_COUNT; i++) if (pt_in(x, y, &btn[i])) { do_button(i); return 0; }
        for (int i = 0; i < nplaces; i++) if (places[i].label && pt_in(x, y, &places[i].r)) { navigate(places[i].path, 1); return 0; }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        int vi = item_at((short)LOWORD(l), (short)HIWORD(l));
        press_vi = -1;
        if (vi >= 0) open_item(vi);
        return 0;
    }
    case WM_CONTEXTMENU: {
        HMENU mn = CreatePopupMenu();
        int n = sel_count(), clip = IsClipboardFormatAvailable(CF_HDROP);
        int mx = (short)LOWORD(l), my = (short)HIWORD(l);
        if (mx == -1 && my == -1) { POINT cp = { rc_list.left + 60, rc_list.top + 40 }; ClientToScreen(h, &cp); mx = cp.x; my = cp.y; }    /* the Menu key */
        if (in_recycle()) {
            if (n) { AppendMenuW(mn, MF_STRING, 12, L"Restore"); AppendMenuW(mn, MF_STRING, 5, L"Delete\tDel"); AppendMenuW(mn, MF_SEPARATOR, 0, NULL); AppendMenuW(mn, MF_STRING, 9, L"Properties"); }
            else { AppendMenuW(mn, MF_STRING | (nitems ? 0 : MF_GRAYED), 13, L"Empty Recycle Bin"); AppendMenuW(mn, MF_STRING, 8, L"Refresh\tF5"); }
        } else {
            if (n) {
                AppendMenuW(mn, MF_STRING, 1, L"Open");
                if (n == 1 && !is_pc() && !(items[view[first_sel()]].attr & FILE_ATTRIBUTE_DIRECTORY)) AppendMenuW(mn, MF_STRING, 10, L"Open with Notepad");
                if (n == 1 && (is_pc() || (items[view[first_sel()]].attr & FILE_ATTRIBUTE_DIRECTORY))) AppendMenuW(mn, MF_STRING, 11, L"Open in new window");
                if (!is_pc()) { AppendMenuW(mn, MF_SEPARATOR, 0, NULL); AppendMenuW(mn, MF_STRING, 2, L"Cut\tCtrl+X"); AppendMenuW(mn, MF_STRING, 3, L"Copy\tCtrl+C"); }
            }
            if (!is_pc()) AppendMenuW(mn, MF_STRING | (clip ? 0 : MF_GRAYED), 4, L"Paste\tCtrl+V");
            if (n && !is_pc()) {
                AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
                AppendMenuW(mn, MF_STRING, 5, L"Delete\tDel"); AppendMenuW(mn, MF_STRING | (n == 1 ? 0 : MF_GRAYED), 6, L"Rename\tF2");
            }
            if (!is_pc()) { AppendMenuW(mn, MF_SEPARATOR, 0, NULL); AppendMenuW(mn, MF_STRING, 7, L"New folder"); AppendMenuW(mn, MF_STRING, 8, L"Refresh\tF5"); }
            if (n || !is_pc()) { AppendMenuW(mn, MF_SEPARATOR, 0, NULL); AppendMenuW(mn, MF_STRING, 9, L"Properties"); }
        }
        ui_log("[files] context menu: %d selected%s\n", n, in_recycle() ? " (recycle bin)" : "");
        int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, mx, my, 0, h, NULL);
        DestroyMenu(mn);
        static const int map[14] = { -1, -2, BT_CUT, BT_COPY, BT_PASTE, BT_DELETE, BT_RENAME, BT_NEW, BT_REFRESH, BT_PROPS, -3, -4, BT_RESTORE, BT_EMPTY };
        if (c == 1) open_item(first_sel());
        else if (c == 10 || c == 11) {
            WCHAR p[MAX_PATH], cmd[MAX_PATH + 40];
            Item *it = &items[view[first_sel()]];
            if (is_pc()) { int k = lstrlenW(it->name); p[0] = it->name[k - 3]; p[1] = L':'; p[2] = L'\\'; p[3] = 0; } else join(p, cur, it->name);
            wsprintfW(cmd, c == 10 ? L"notepad.exe \"%s\"" : L"explorer.exe \"%s\"", p);
            ui_run(cmd);
        }
        else if (c > 1 && c < 14) do_button(map[c]);
        return 0;
    }
    case WM_MOUSEWHEEL: scroll -= (short)HIWORD(w) / 120 * (icons_view ? 1 : 3); clamp_scroll(); hot = -1; redraw(); return 0;
    case WM_SYSKEYDOWN:
        if (w == VK_LEFT) { do_button(BT_BACK); return 0; }
        if (w == VK_RIGHT) { do_button(BT_FWD); return 0; }
        if (w == VK_UP) { go_up(); return 0; }
        break;
    case WM_KEYDOWN: {
        int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0, shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0, cursel = anchor >= 0 && anchor < nview ? anchor : first_sel();
        int step = icons_view ? icon_cols() : 1, to = -2;
        switch (w) {
        case VK_DOWN: to = cursel < 0 ? 0 : cursel + step; break;
        case VK_UP: to = cursel < 0 ? 0 : cursel - step; break;
        case VK_RIGHT: if (icons_view) to = cursel + 1; break;
        case VK_LEFT: if (icons_view) to = cursel - 1; break;
        case VK_HOME: to = 0; break;
        case VK_END: to = nview - 1; break;
        case VK_NEXT: to = cursel + vis_rows() * step; break;
        case VK_PRIOR: to = cursel - vis_rows() * step; break;
        case VK_RETURN: if (cursel >= 0) open_item(cursel); return 0;
        case VK_BACK: go_up(); return 0;
        case VK_F2: do_button(BT_RENAME); return 0;
        case VK_F5: do_button(BT_REFRESH); return 0;
        case VK_DELETE: do_delete(shift); return 0;
        case 'A': if (ctrl) { for (int i = 0; i < nview; i++) items[view[i]].sel = 1; redraw(); } return 0;
        case 'C': if (ctrl) clip_put(0); return 0;
        case 'X': if (ctrl) clip_put(1); return 0;
        case 'V': if (ctrl) clip_paste(); return 0;
        case 'N': if (ctrl && shift) new_folder(); return 0;
        case 'L': if (ctrl) { SendMessageW(h, WM_LBUTTONDOWN, 0, MAKELPARAM(rc_addr.left + 20, rc_addr.top + 10)); } return 0;
        case 'F': if (ctrl) SetFocus(hSearch); return 0;
        }
        if (to != -2 && nview) {
            if (to < 0) to = 0;
            if (to >= nview) to = nview - 1;
            select_only(to); ensure_visible(to); redraw();
        }
        return 0;
    }
    case WM_DROPFILES: {
        HDROP d = (HDROP)w;
        POINT pt;
        DragQueryPoint(d, &pt);
        if (!is_virtual() && !dragging) {
            /* onto a folder in the list: into it; else into the folder shown. Same drive: move (Ctrl: copy) */
            WCHAR dest[MAX_PATH], first[MAX_PATH] = L"";
            int vi = item_at(pt.x, pt.y);
            lstrcpyW(dest, cur);
            if (vi >= 0 && (items[view[vi]].attr & FILE_ATTRIBUTE_DIRECTORY)) join(dest, cur, items[view[vi]].name);
            DragQueryFileW(d, 0, first, MAX_PATH);
            int same_drive = first[0] && (first[0] | 32) == (dest[0] | 32), ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            int done = take_files(d, same_drive && !ctrl, dest);
            ui_log("[files] dropped %d item%s into \"%s\" (%s)\n", done, done == 1 ? "" : "s", u8(dest), same_drive && !ctrl ? "moved" : "copied");
            show_folder(0);
        }
        DragFinish(d);
        return 0;
    }
    case WM_FOLDERCHANGED:
        if (rename_idx < 0) { ui_log("[files] refresh (change notification)\n"); show_folder(0); }
        return 0;
    case WM_SETTINGCHANGE: theme_load(); redraw(); if (hProps) InvalidateRect(hProps, NULL, FALSE); return 0;
    case WM_ACTIVATE: if (LOWORD(w) != WA_INACTIVE && hMain) { redraw(); log_layout(); log_items(); } break;   /* (the window may have moved) */
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int files_main(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show;
    hInst = inst;
    theme_load();
    OleInitialize(NULL);
    CF_DROPEFFECT = RegisterClipboardFormatW(L"Preferred DropEffect");
    InitializeCriticalSection(&watch_cs);
    watch_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, home_dir)) || !home_dir[0]) lstrcpyW(home_dir, L"C:\\Users\\User");
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY | CSIDL_FLAG_CREATE, NULL, 0, desk_dir))) join(desk_dir, home_dir, L"Desktop");
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL | CSIDL_FLAG_CREATE, NULL, 0, docs_dir))) join(docs_dir, home_dir, L"Documents");
    {   /* Downloads has no CSIDL: the known folder */
        static const GUID downloads = { 0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B } };
        WCHAR *kp = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(&downloads, KF_FLAG_CREATE, NULL, &kp)) && kp && kp[0]) lstrcpynW(down_dir, kp, MAX_PATH);
        else { join(down_dir, home_dir, L"Downloads"); CreateDirectoryW(down_dir, NULL); }
        if (kp) CoTaskMemFree(kp);
    }

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"PortalsFiles"; wc.style = CS_DBLCLKS;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    wc.lpfnWndProc = PropsProc; wc.lpszClassName = L"PortalsFilesProps"; wc.style = 0;
    RegisterClassW(&wc);
    wc.lpfnWndProc = ProgressProc; wc.lpszClassName = L"PortalsFilesProgress";
    RegisterClassW(&wc);
    cv_size(&cv, 8, 8);
    HWND w = CreateWindowExW(WS_EX_ACCEPTFILES, L"PortalsFiles", L"File Explorer", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 1000, 640, NULL, NULL, inst, NULL);
    HFONT f = ui_font(13, 0);
    hAddr = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, w, (HMENU)101, inst, NULL);
    hSearch = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, w, (HMENU)102, inst, NULL);
    hRename = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 10, 10, w, (HMENU)103, inst, NULL);
    SendMessageW(hAddr, WM_SETFONT, (WPARAM)f, 0); SendMessageW(hSearch, WM_SETFONT, (WPARAM)f, 0); SendMessageW(hRename, WM_SETFONT, (WPARAM)f, 0);
    hMain = w;
    CloseHandle(CreateThread(NULL, 0, watch_thread, NULL, 0, NULL));

    /* the folder to show: the command line (quotes allowed), else Home */
    WCHAR arg[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmdl ? cmdl : "", -1, arg, MAX_PATH);
    WCHAR *a = arg;
    while (*a == L' ') a++;
    if (*a == L'"') { a++; for (WCHAR *q = a; *q; q++) if (*q == L'"') { *q = 0; break; } }
    for (int n = lstrlenW(a); n > 0 && a[n - 1] == L' '; n--) a[n - 1] = 0;
    layout();
    if (!*a || !navigate(a, 1)) navigate(home_dir, 1);
    ShowWindow(w, SW_SHOW);
    SetFocus(w);
    RECT wr;
    GetWindowRect(w, &wr);
    ui_log("[files] window %p at %d,%d size %dx%d\n", w, (int)wr.left, (int)wr.top, (int)(wr.right - wr.left), (int)(wr.bottom - wr.top));
    log_layout();
    log_items();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && (msg.hwnd == hAddr || msg.hwnd == hRename || msg.hwnd == hSearch)) {
            if (msg.wParam == VK_RETURN) {
                if (msg.hwnd == hAddr) { WCHAR p[MAX_PATH]; GetWindowTextW(hAddr, p, MAX_PATH); ShowWindow(hAddr, SW_HIDE); SetFocus(hMain); if (p[0]) navigate(p, 1); redraw(); }
                else if (msg.hwnd == hRename) end_rename(1);
                else SetFocus(hMain);
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                if (msg.hwnd == hAddr) { ShowWindow(hAddr, SW_HIDE); SetFocus(hMain); redraw(); }
                else if (msg.hwnd == hRename) end_rename(0);
                else { SetWindowTextW(hSearch, L""); SetFocus(hMain); }
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
