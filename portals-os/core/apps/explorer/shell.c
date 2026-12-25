/*
 * explorer.exe - the Portals shell on Portals Core: the desktop (wallpaper,
 * icons), the taskbar (Start, pinned and running programs, notification area
 * and clock), the Start menu with search, the Alt+Tab switcher and the Run
 * dialog. A plain Win32 program: it tells win32k that it is the shell
 * (SetShellWindow, SetTaskmanWindow, RegisterShellHookWindow,
 * SPI_SETWORKAREA, RegisterHotKey) and the kernel's built-in taskbar steps
 * aside; when this program ends the built-in one is back.
 *
 * Nothing here polls: the clock sets a timer for the next minute, windows come
 * and go through the shell hook, the Desktop folder through
 * ReadDirectoryChangesW in a thread that sleeps in the kernel.
 */
#define COBJMACROS
#include "ui.h"
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <objbase.h>
#include <shobjidl.h>

/* user32 functions for shell programs that the SDK headers do not declare */
BOOL WINAPI SetShellWindow(HWND);
BOOL WINAPI SetTaskmanWindow(HWND);

#define BAR_H 48
#define WM_DESKCHANGED (WM_APP + 1)
#define WM_TRAYCHANGED (WM_APP + 2)
#define HSHELL_PORTALS_TRAY 0x7001

static HINSTANCE hInst;
static int SW, SH;
static HWND hDesk, hBar, hStart, hSwitch, hFly;
static UINT WM_SHELLHOOKMSG;
static Canvas cvWall, cvDesk, cvBar, cvStart, cvSwitch, cvFly;

static void theme_push(void);

/* ==== programs ==============================================================
 * What the Start menu lists: the shortcuts (.lnk, read with IShellLink +
 * IPersistFile) in the Start Menu\Programs folders of all users
 * (C:\ProgramData\Microsoft\Windows\Start Menu\Programs) and of this user,
 * the registry's App Paths, and the programs with windows in C:\PORTALS\APPS.
 * The desktop's own programs get their shortcuts on the first start. Pinned
 * programs (Start and taskbar) are lists of program file names per user in
 * HKCU\Software\Portals\Shell. */
typedef struct { WCHAR name[64]; WCHAR cmd[600]; WCHAR exe[64]; WCHAR doc[300]; int icon, gui, lnk; } App;
static App apps[200];
static int napps;
static DWORD apps_tick;
static const struct { const WCHAR *exe, *title; } builtin_apps[] = {
    { L"explorer.exe", L"File Explorer" }, { L"settings.exe", L"Settings" }, { L"terminal.exe", L"Terminal" },
    { L"taskmgr.exe", L"Task Manager" }, { L"notepad.exe", L"Notepad" }, { L"run.exe", L"Run" }, { L"dimensions.exe", L"Dimensions" } };
#define NBUILTIN 7
#define PIN_START L"StartPinned"
#define PIN_BAR L"TaskbarPinned"
static WCHAR pin_start[1024], pin_bar[1024];              /* "explorer.exe|settings.exe|..." */

static int app_find_exe(const WCHAR *exe) { for (int i = 0; i < napps; i++) if (!lstrcmpiW(apps[i].exe, exe)) return i; return -1; }
static const WCHAR *file_part(const WCHAR *path) { const WCHAR *b = path; for (const WCHAR *p = path; *p; p++) if (*p == L'\\') b = p + 1; return b; }
static int is_ext(const WCHAR *name, const WCHAR *ext) { int n = lstrlenW(name), e = lstrlenW(ext); return n > e && !lstrcmpiW(name + n - e, ext); }
/* a program file (title: from a shortcut, else made from the file name) */
static void app_add(const WCHAR *path, const WCHAR *args, const WCHAR *title, int lnk)
{
    const WCHAR *b = file_part(path);
    if (napps >= 200 || !*b) return;
    int at = app_find_exe(b);
    if (at >= 0) {                                         /* a shortcut names what a folder scan found, or the other way round */
        if (lnk && !apps[at].lnk && title) { lstrcpynW(apps[at].name, title, 64); apps[at].lnk = 1; }
        return;
    }
    App *a = &apps[napps];
    ZeroMemory(a, sizeof *a);
    if (is_ext(b, L".exe")) {
        int gui = ui_exe_is_gui(path);
        if (gui < 0) return;
        a->gui = gui;
        if (args && args[0]) wsprintfW(a->cmd, gui ? L"\"%s\" %s" : L"terminal.exe \"%s\" %s", path, args);
        else wsprintfW(a->cmd, gui ? L"\"%s\"" : L"terminal.exe \"%s\"", path);
        a->icon = ui_icon_for_exe(b);
    } else {                                               /* a shortcut to a document or a folder */
        DWORD fa = GetFileAttributesW(path);
        if (fa == INVALID_FILE_ATTRIBUTES) return;
        lstrcpynW(a->doc, path, 300);
        a->gui = 1;
        a->icon = ui_icon_for_file(b, fa);
    }
    lstrcpynW(a->exe, b, 64);
    if (title) lstrcpynW(a->name, title, 64); else ui_app_title(b, a->name, 64);
    a->lnk = lnk;
    napps++;
}
static int lnk_read(const WCHAR *lnk, WCHAR *path, WCHAR *args)
{
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    int ok = 0;
    path[0] = args[0] = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl)) || !sl) return 0;
    if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf)) && pf) {
        if (SUCCEEDED(IPersistFile_Load(pf, lnk, STGM_READ))) {
            IShellLinkW_GetPath(sl, path, MAX_PATH, NULL, 0);
            IShellLinkW_GetArguments(sl, args, 260);
            ok = path[0] != 0;
        }
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    return ok;
}
static int lnk_write(const WCHAR *lnk, const WCHAR *target, const WCHAR *desc)
{
    IShellLinkW *sl = NULL;
    IPersistFile *pf = NULL;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl)) || !sl) return 0;
    IShellLinkW_SetPath(sl, target);
    if (desc) IShellLinkW_SetDescription(sl, desc);
    if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf)) && pf) {
        ok = SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE));
        IPersistFile_Release(pf);
    }
    IShellLinkW_Release(sl);
    return ok;
}
static void scan_dir(const WCHAR *dir, int depth)
{
    WCHAR pat[300], path[300], target[MAX_PATH], args[260], title[64];
    WIN32_FIND_DATAW fd;
    wsprintfW(pat, L"%s\\*", dir);
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == L'.' || lstrlenW(dir) + lstrlenW(fd.cFileName) > 280) continue;
        wsprintfW(path, L"%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth < 2) scan_dir(path, depth + 1); continue; }
        if (is_ext(fd.cFileName, L".lnk")) {
            if (!lnk_read(path, target, args)) continue;
            lstrcpynW(title, fd.cFileName, 64);
            int n = lstrlenW(title);
            if (n > 4 && !lstrcmpiW(title + n - 4, L".lnk")) title[n - 4] = 0;
            app_add(target, args, title, 1);
        } else if (is_ext(fd.cFileName, L".exe")) app_add(path, NULL, NULL, 0);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
/* the shortcuts of the desktop's own programs, made once (all users' Start Menu, else this user's) */
static void make_shortcuts(void)
{
    WCHAR dir[MAX_PATH], lnk[MAX_PATH + 80], target[MAX_PATH];
    DWORD done = 0;
    if (reg_get_dw(HKEY_CURRENT_USER, SHELL_KEY, L"ShortcutsMade", &done) && done >= 2) return;
    int made = 0, have = 0;
    for (int pass = 0; pass < 2 && !have; pass++) {
        if (FAILED(SHGetFolderPathW(NULL, (pass ? CSIDL_PROGRAMS : CSIDL_COMMON_PROGRAMS) | CSIDL_FLAG_CREATE, NULL, 0, dir)) || !dir[0]) continue;
        SHCreateDirectoryExW(NULL, dir, NULL);
        for (int i = 0; i < NBUILTIN; i++) {
            if (!ui_find_program(builtin_apps[i].exe, target)) continue;
            wsprintfW(lnk, L"%s\\%s.lnk", dir, builtin_apps[i].title);
            if (GetFileAttributesW(lnk) != INVALID_FILE_ATTRIBUTES) { have++; continue; }
            if (lnk_write(lnk, target, builtin_apps[i].title)) { made++; have++; }
        }
    }
    char a[300];
    WideCharToMultiByte(CP_UTF8, 0, dir, -1, a, sizeof a, NULL, NULL);
    ui_log("[explorer] start menu shortcuts: %d made, %d there (%s)\n", made, have, a);
    if (have) reg_set_dw(HKEY_CURRENT_USER, SHELL_KEY, L"ShortcutsMade", 2);
}
static void scan_apps(void)
{
    WCHAR p[300];
    napps = 0;
    int nlnk = 0;
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, p)) && p[0]) scan_dir(p, 0);
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAMS, NULL, 0, p)) && p[0]) scan_dir(p, 0);
    for (int i = 0; i < napps; i++) nlnk += apps[i].lnk;
    for (int i = 0; i < NBUILTIN; i++) if (ui_find_program(builtin_apps[i].exe, p)) app_add(p, NULL, builtin_apps[i].title, 0);
    HKEY k;
    if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths", 0, KEY_READ, &k)) {
        WCHAR sub[100];
        for (DWORD i = 0; ; i++) {
            DWORD n = 100;
            if (RegEnumKeyExW(k, i, sub, &n, NULL, NULL, NULL, NULL)) break;
            WCHAR key[260];
            wsprintfW(key, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%s", sub);
            if (reg_get_sz(HKEY_LOCAL_MACHINE, key, NULL, p, 300) && p[0]) app_add(p, NULL, NULL, 0);
        }
        RegCloseKey(k);
    }
    scan_dir(L"C:\\PORTALS\\APPS", 2);
    for (int i = 1; i < napps; i++)                        /* by name */
        for (int j = i; j > 0 && lstrcmpiW(apps[j].name, apps[j - 1].name) < 0; j--) { App t = apps[j]; apps[j] = apps[j - 1]; apps[j - 1] = t; }
    apps_tick = GetTickCount();
    static int logged;
    if (!logged) { logged = 1; ui_log("[explorer] programs: %d (%d from Start Menu shortcuts)\n", napps, nlnk); }
}

/* ---- pinned programs --------------------------------------------------------- */
static void pins_load(void)
{
    if (!reg_get_sz(HKEY_CURRENT_USER, SHELL_KEY, PIN_START, pin_start, 1024)) lstrcpyW(pin_start, L"explorer.exe|settings.exe|terminal.exe|taskmgr.exe|notepad.exe|run.exe|dimensions.exe");
    if (!reg_get_sz(HKEY_CURRENT_USER, SHELL_KEY, PIN_BAR, pin_bar, 1024)) lstrcpyW(pin_bar, L"explorer.exe|terminal.exe|settings.exe|taskmgr.exe");
}
/* the n-th name of a list (0 when there is none) */
static int pin_get(const WCHAR *list, int n, WCHAR *out)
{
    const WCHAR *p = list;
    for (int i = 0; *p; i++) {
        int k = 0;
        while (*p && *p != L'|') { if (k < 63) out[k++] = *p; p++; }
        out[k] = 0;
        if (*p == L'|') p++;
        if (i == n) return k > 0;
    }
    return 0;
}
static int pin_index(const WCHAR *list, const WCHAR *exe)
{
    WCHAR e[64];
    for (int i = 0; pin_get(list, i, e); i++) if (!lstrcmpiW(e, exe)) return i;
    return -1;
}
static void pin_set(WCHAR *list, const WCHAR *value, const WCHAR *exe, int on)
{
    WCHAR out[1024] = L"", e[64];
    for (int i = 0; pin_get(list, i, e); i++) if (lstrcmpiW(e, exe)) { if (out[0]) lstrcatW(out, L"|"); lstrcatW(out, e); }
    if (on && lstrlenW(out) + lstrlenW(exe) < 1000) { if (out[0]) lstrcatW(out, L"|"); lstrcatW(out, exe); }
    lstrcpyW(list, out);
    reg_set_sz(HKEY_CURRENT_USER, SHELL_KEY, value, list);
    char a[80];
    WideCharToMultiByte(CP_UTF8, 0, exe, -1, a, sizeof a, NULL, NULL);
    ui_log("[explorer] %s %s: %s\n", on ? "pinned to" : "unpinned from", value == (const WCHAR *)PIN_BAR || !lstrcmpW(value, PIN_BAR) ? "taskbar" : "start", a);
}
static void launch_cmd(const WCHAR *cmd);
static void app_launch(int i)
{
    if (i < 0 || i >= napps) return;
    if (apps[i].doc[0]) { WCHAR d[300]; lstrcpyW(d, apps[i].doc); ui_open_path(NULL, d); }
    else { WCHAR c[600]; lstrcpyW(c, apps[i].cmd); launch_cmd(c); }
}

static void launch_cmd(const WCHAR *cmd)
{
    char a[200];
    WideCharToMultiByte(CP_UTF8, 0, cmd, -1, a, sizeof a, NULL, NULL);
    a[199] = 0;
    if (ui_run(cmd)) ui_log("[explorer] launch %s\n", a);
    else ui_log("[explorer] launch failed: %s\n", a);
}

/* ==== wallpaper =============================================================== */
static void wallpaper_render(void)
{
    cv_size(&cvWall, SW, SH);
    DWORD mode = 0, colour = 0x3A2418;
    WCHAR img[300];
    reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperMode", &mode);          /* 0 the Portals picture, 1 one colour, 2 an image file */
    reg_get_dw(HKEY_CURRENT_USER, THEME_KEY, L"WallpaperColor", &colour);
    if (mode == 2 && reg_get_sz(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"Wallpaper", img, 300) && img[0]) {
        HBITMAP bm = LoadImageW(NULL, img, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION);
        BITMAP b;
        if (bm && GetObjectW(bm, sizeof b, &b) && b.bmWidth > 0 && b.bmHeight > 0) {
            HDC m = CreateCompatibleDC(NULL);
            HGDIOBJ o = SelectObject(m, bm);
            /* fill the screen, keeping the picture's shape (crop what does not fit) */
            int sw = b.bmWidth, sh = b.bmHeight, sx = 0, sy = 0;
            if ((long long)sw * SH > (long long)sh * SW) { int nw = (int)((long long)sh * SW / SH); sx = (sw - nw) / 2; sw = nw; }
            else { int nh = (int)((long long)sw * SH / SW); sy = (sh - nh) / 2; sh = nh; }
            SetStretchBltMode(cvWall.dc, HALFTONE);
            StretchBlt(cvWall.dc, 0, 0, SW, SH, m, sx, sy, sw, sh, SRCCOPY);
            SelectObject(m, o);
            DeleteDC(m);
            DeleteObject(bm);
            ui_log("[explorer] wallpaper: image %dx%d\n", (int)b.bmWidth, (int)b.bmHeight);
            return;
        }
        if (bm) DeleteObject(bm);
        mode = 0;
    }
    if (mode == 1) { cv_fill(&cvWall, 0, 0, SW, SH, colour & 0xFFFFFF); return; }
    /* the Portals picture: a dark-to-brown gradient, a pumpkin glow from below and two soft "portal" rings */
    float gx = SW * 0.5f, gy = SH * 1.05f, grad = SW * 0.75f, r1 = SH * 0.62f, r2 = SH * 0.80f;
    u32 glow = mix(0xD9782A, T.accent, 110);
    for (int y = 0; y < SH; y++) {
        float t = (float)y / SH;
        u32 base = mix(T.wall_top, T.wall_bottom, (int)(t * t * 255));
        u32 *row = cvWall.px + y * SW;
        for (int x = 0; x < SW; x++) {
            float dx = x - gx, dy = (y - gy) * 1.6f, d = __builtin_sqrtf(dx * dx + dy * dy), g = 1 - d / grad;
            u32 p = base;
            if (g > 0) p = mix(p, glow, (int)(g * g * 150));
            float e1 = d - r1, e2 = d - r2;
            if (e1 > -30 && e1 < 30) { float k = 1 - (e1 < 0 ? -e1 : e1) / 30; p = mix(p, 0xF2A65A, (int)(k * k * k * 38)); }
            if (e2 > -22 && e2 < 22) { float k = 1 - (e2 < 0 ? -e2 : e2) / 22; p = mix(p, 0xF2A65A, (int)(k * k * k * 22)); }
            row[x] = p;
        }
    }
}

/* ==== the desktop: icons ====================================================== */
typedef struct { WCHAR name[128]; WCHAR path[300]; int icon, kind; RECT r; } DeskItem;      /* kind 0 file/folder, 1 This PC, 2 Recycle Bin */
static DeskItem ditems[128];
static int nditems, dsel = -1, desk_dirty = 1;
static WCHAR desk_dir[300];

static void desk_scan(void)
{
    nditems = 0;
    lstrcpyW(ditems[0].name, L"This PC"); ditems[0].path[0] = 0; ditems[0].icon = IC_PC; ditems[0].kind = 1;
    lstrcpyW(ditems[1].name, L"Recycle Bin"); lstrcpyW(ditems[1].path, RECYCLE_NAME); ditems[1].icon = IC_RECYCLE; ditems[1].kind = 2;
    nditems = 2;
    WCHAR pat[320];
    WIN32_FIND_DATAW fd;
    wsprintfW(pat, L"%s\\*", desk_dir);
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == L'.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) || nditems >= 128) continue;
            DeskItem *d = &ditems[nditems++];
            lstrcpynW(d->name, fd.cFileName, 128);
            wsprintfW(d->path, L"%s\\%s", desk_dir, fd.cFileName);
            d->icon = ui_icon_for_file(fd.cFileName, fd.dwFileAttributes); d->kind = 0;
            int n = lstrlenW(d->name);
            if (n > 4 && !lstrcmpiW(d->name + n - 4, L".exe")) ui_app_title(fd.cFileName, d->name, 128);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (int i = 3; i < nditems; i++)
        for (int j = i; j > 2 && lstrcmpiW(ditems[j].name, ditems[j - 1].name) < 0; j--) { DeskItem t = ditems[j]; ditems[j] = ditems[j - 1]; ditems[j - 1] = t; }
    int rows = (SH - BAR_H - 16) / 100;
    if (rows < 1) rows = 1;
    for (int i = 0; i < nditems; i++) {
        int cx = 12 + (i / rows) * 96, cy = 12 + (i % rows) * 100;
        SetRect(&ditems[i].r, cx, cy, cx + 88, cy + 94);
    }
    if (dsel >= nditems) dsel = -1;
    desk_dirty = 1;
    char a[160];
    for (int i = 0; i < nditems; i++) {
        WideCharToMultiByte(CP_UTF8, 0, ditems[i].name, -1, a, sizeof a, NULL, NULL);
        ui_log("[explorer] desktop icon \"%s\" at %d,%d\n", a, (int)(ditems[i].r.left + 44), (int)(ditems[i].r.top + 30));
    }
}

static void desk_draw(void)
{
    cv_size(&cvDesk, SW, SH);
    if (cvWall.px && cvWall.w == SW && cvWall.h == SH) CopyMemory(cvDesk.px, cvWall.px, (SIZE_T)SW * SH * 4);
    HFONT f = ui_font(12, 0);
    for (int i = 0; i < nditems; i++) {
        DeskItem *d = &ditems[i];
        int x = d->r.left, y = d->r.top;
        if (i == dsel) {
            cv_round(&cvDesk, (float)x, (float)y, 88, 94, 6, T.accent, 70);
            cv_round_line(&cvDesk, (float)x, (float)y, 88, 94, 6, 1, T.accent_hi, 200);
        }
        ui_icon(&cvDesk, d->icon, (float)(x + 24), (float)(y + 8), 40, 0xFFFFFF, d->name);
        cv_text_in(&cvDesk, f, x + 3, y + 55, 84, 34, d->name, 0x000000, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
        cv_text_in(&cvDesk, f, x + 2, y + 54, 84, 34, d->name, 0xFFFFFF, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
    }
    desk_dirty = 0;
}

static void desk_open(int i)
{
    if (i < 0 || i >= nditems) return;
    char a[160];
    WideCharToMultiByte(CP_UTF8, 0, ditems[i].name, -1, a, sizeof a, NULL, NULL);
    ui_log("[explorer] desktop open \"%s\"\n", a);
    if (ditems[i].kind == 1) launch_cmd(L"explorer.exe \"This PC\"");
    else if (ditems[i].kind == 2) launch_cmd(L"explorer.exe \"Recycle Bin\"");
    else ui_open_path(hDesk, ditems[i].path);
}

static DWORD WINAPI desk_watch(void *arg)
{
    (void)arg;
    HANDLE d = CreateFileW(desk_dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (d == INVALID_HANDLE_VALUE) return 0;
    static BYTE buf[4096];
    DWORD n;
    while (ReadDirectoryChangesW(d, buf, sizeof buf, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, &n, NULL, NULL)) {
        PostMessageW(hDesk, WM_DESKCHANGED, 0, 0);
        Sleep(300);                                        /* many changes at once: one refresh */
    }
    CloseHandle(d);
    return 0;
}

static void start_toggle(int open);
static LRESULT CALLBACK DeskProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (desk_dirty) desk_draw();
        BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
               cvDesk.dc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), hit = -1;
        for (int i = 0; i < nditems; i++) if (pt_in(x, y, &ditems[i].r)) hit = i;
        if (hit != dsel) { dsel = hit; desk_dirty = 1; InvalidateRect(h, NULL, FALSE); }
        if (m == WM_LBUTTONDBLCLK && hit >= 0) desk_open(hit);
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_RETURN && dsel >= 0) desk_open(dsel);
        else if (w == VK_F5) { desk_scan(); InvalidateRect(h, NULL, FALSE); }
        else if (w == VK_DOWN || w == VK_RIGHT) { if (dsel < nditems - 1) { dsel++; desk_dirty = 1; InvalidateRect(h, NULL, FALSE); } }
        else if (w == VK_UP || w == VK_LEFT) { if (dsel > 0) { dsel--; desk_dirty = 1; InvalidateRect(h, NULL, FALSE); } }
        return 0;
    case WM_CONTEXTMENU: {
        HMENU mn = CreatePopupMenu();
        if (dsel >= 0) { AppendMenuW(mn, MF_STRING, 1, L"Open"); AppendMenuW(mn, MF_SEPARATOR, 0, NULL); }
        AppendMenuW(mn, MF_STRING, 2, L"Refresh");
        AppendMenuW(mn, MF_STRING, 3, L"New folder");
        AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING, 4, L"Open in Terminal");
        AppendMenuW(mn, MF_STRING, 5, L"Display settings");
        AppendMenuW(mn, MF_STRING, 6, L"Personalise");
        int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, (short)LOWORD(l), (short)HIWORD(l), 0, h, NULL);
        DestroyMenu(mn);
        if (c == 1) desk_open(dsel);
        else if (c == 2) { desk_scan(); InvalidateRect(h, NULL, FALSE); }
        else if (c == 3) {
            WCHAR p[320];
            for (int i = 1; i < 100; i++) {
                if (i == 1) wsprintfW(p, L"%s\\New folder", desk_dir); else wsprintfW(p, L"%s\\New folder (%d)", desk_dir, i);
                if (CreateDirectoryW(p, NULL) || GetLastError() != ERROR_ALREADY_EXISTS) break;
            }
            desk_scan(); InvalidateRect(h, NULL, FALSE);
        }
        else if (c == 4) launch_cmd(L"terminal.exe");
        else if (c == 5) launch_cmd(L"settings.exe display");
        else if (c == 6) launch_cmd(L"settings.exe personalisation");
        return 0;
    }
    case WM_DESKCHANGED: desk_scan(); InvalidateRect(h, NULL, FALSE); return 0;
    case WM_CLOSE: return 0;                               /* Alt+F4 on the desktop: nothing */
    }
    return DefWindowProcW(h, m, w, l);
}

/* ==== running programs (the taskbar's buttons, Alt+Tab) ======================= */
typedef struct { HWND hwnd; DWORD pid; WCHAR title[100]; WCHAR exe[64]; WCHAR app[64]; int icon, seen, own; u32 px[32 * 32]; } Task;      /* own: px is the window's icon */
static Task tasks[64];
static int ntasks;
static HWND active_hwnd;

static int is_shell_window(HWND h) { return h == hDesk || h == hBar || h == hStart || h == hSwitch || h == hFly; }
static int task_wanted(HWND h)
{
    if (is_shell_window(h)) return 0;
    if (!IsWindowVisible(h) && !IsIconic(h)) return 0;
    if (GetWindow(h, GW_OWNER)) return 0;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return 0;
    return 1;
}
typedef struct { HWND list[64]; int n; } WinList;
static BOOL CALLBACK enum_cb(HWND h, LPARAM lp)
{
    WinList *wl = (WinList *)lp;
    if (wl->n < 64 && task_wanted(h)) wl->list[wl->n++] = h;
    return TRUE;
}
static void exe_of_pid(DWORD pid, WCHAR *out)
{
    out[0] = 0;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(s, &pe)) do { if (pe.th32ProcessID == pid) { lstrcpynW(out, pe.szExeFile, 64); break; } } while (Process32NextW(s, &pe));
    CloseHandle(s);
}
static int window_icon(HWND h, u32 *px)
{
    typedef BOOL (WINAPI *wi_fn)(HWND, u32 *);
    static wi_fn f;
    if (!f) f = (wi_fn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PortalsWindowIcon");
    return f && f(h, px);
}
/* a running program's picture: the icon of its window, else the one we know for its file */
static void task_icon(Canvas *c, const Task *t, float fx, float fy, int size)
{
    if (!t->own) { ui_icon(c, t->icon, fx, fy, (float)size, T.bar_text, t->app); return; }
    for (int j = 0; j < size; j++) for (int i = 0; i < size; i++) {
        const int x0 = i * 32 / size, y0 = j * 32 / size, x1 = max((i + 1) * 32 / size, x0 + 1), y1 = max((j + 1) * 32 / size, y0 + 1);
        unsigned a = 0, r = 0, g = 0, b = 0, n = 0;
        for (int v = y0; v < y1; v++) for (int u = x0; u < x1; u++) { const u32 p = t->px[v * 32 + u], k = p >> 24; a += k; r += (p >> 16 & 255) * k; g += (p >> 8 & 255) * k; b += (p & 255) * k; n++; }
        const int px = (int)fx + i, py = (int)fy + j;
        if (!a || px < 0 || py < 0 || px >= c->w || py >= c->h) continue;
        u32 *d = &c->px[py * c->w + px];
        const unsigned k = a / n, q = 255 - k;
        *d = (((*d >> 16 & 255) * q + r / a * k) / 255) << 16 | (((*d >> 8 & 255) * q + g / a * k) / 255) << 8 | ((*d & 255) * q + b / a * k) / 255;
    }
}
static void tasks_refresh(void)
{
    WinList wl;
    wl.n = 0;
    EnumWindows(enum_cb, (LPARAM)&wl);
    for (int i = 0; i < ntasks; i++) tasks[i].seen = 0;
    for (int k = wl.n - 1; k >= 0; k--) {                  /* oldest windows first for new buttons */
        HWND h = wl.list[k];
        int at = -1;
        for (int i = 0; i < ntasks; i++) if (tasks[i].hwnd == h) at = i;
        if (at < 0 && ntasks < 64) {
            at = ntasks++;
            ZeroMemory(&tasks[at], sizeof tasks[at]);
            tasks[at].hwnd = h;
            GetWindowThreadProcessId(h, &tasks[at].pid);
            exe_of_pid(tasks[at].pid, tasks[at].exe);
            ui_app_title(tasks[at].exe[0] ? tasks[at].exe : L"app", tasks[at].app, 64);
            tasks[at].icon = ui_icon_for_exe(tasks[at].exe);
        }
        if (at >= 0) { tasks[at].seen = 1; GetWindowTextW(h, tasks[at].title, 100); tasks[at].own = window_icon(h, tasks[at].px); }
    }
    int n = 0;
    for (int i = 0; i < ntasks; i++) if (tasks[i].seen) tasks[n++] = tasks[i];
    ntasks = n;
}

/* ==== the taskbar ============================================================= */
enum { B_START, B_PIN, B_TASK, B_TRAYAPP, B_NET, B_VOL, B_BAT, B_CLOCK, B_DESK, B_LANG };
typedef struct { RECT r; int kind, idx; } Btn;
static Btn btns[120];
static int nbtns, bar_hot = -1, bar_down = -1, start_open;
static WCHAR bar_pins[24][64];                            /* the pinned programs shown (those that are installed) */
static int nbar_pins;
/* the notification area's icons, kept by win32k (Shell_NotifyIcon of any program) */
typedef struct { HWND hwnd; UINT id, flags, cbmsg, state, has_icon; WCHAR tip[128]; u32 icon[256]; } TrayItem;
static TrayItem tray[16];
static int ntray;
typedef BOOL (WINAPI *trayenum_fn)(int, TrayItem *);

static void tray_refresh(void)
{
    static trayenum_fn f;
    if (!f) f = (trayenum_fn)(void *)GetProcAddress(GetModuleHandleW(L"shell32.dll"), "PortalsTrayEnum");
    ntray = 0;
    while (f && ntray < 16 && f(ntray, &tray[ntray])) ntray++;
}

static void bar_layout(void)
{
    nbtns = 0;
    /* the centred group */
    int order[80], kinds[80], n = 0;
    kinds[n] = B_START; order[n++] = 0;
    nbar_pins = 0;
    for (int p = 0; nbar_pins < 24 && pin_get(pin_bar, p, bar_pins[nbar_pins]); p++) {
        int any = 0, np = nbar_pins;
        if (app_find_exe(bar_pins[np]) < 0) continue;
        nbar_pins++;
        for (int i = 0; i < ntasks; i++) if (!lstrcmpiW(tasks[i].exe, bar_pins[np]) && n < 80) { kinds[n] = B_TASK; order[n++] = i; any = 1; }
        if (!any && n < 80) { kinds[n] = B_PIN; order[n++] = np; }
    }
    for (int i = 0; i < ntasks && n < 80; i++)
        if (pin_index(pin_bar, tasks[i].exe) < 0 || app_find_exe(tasks[i].exe) < 0) { kinds[n] = B_TASK; order[n++] = i; }
    int cell = 44, x = (SW - n * cell) / 2;
    if (x < 8) x = 8;
    for (int i = 0; i < n; i++, x += cell) { SetRect(&btns[nbtns].r, x + 2, 4, x + cell - 2, BAR_H - 4); btns[nbtns].kind = kinds[i]; btns[nbtns].idx = order[i]; nbtns++; }
    /* the notification area, from the right edge */
    int rx = SW;
    SetRect(&btns[nbtns].r, rx - 8, 0, rx, BAR_H); btns[nbtns].kind = B_DESK; btns[nbtns++].idx = 0; rx -= 12;
    SetRect(&btns[nbtns].r, rx - 92, 4, rx, BAR_H - 4); btns[nbtns].kind = B_CLOCK; btns[nbtns++].idx = 0; rx -= 96;
    SYSTEM_POWER_STATUS ps;
    int battery = GetSystemPowerStatus(&ps) && !(ps.BatteryFlag & 128) && ps.BatteryFlag != 255;
    if (battery) { SetRect(&btns[nbtns].r, rx - 64, 4, rx, BAR_H - 4); btns[nbtns].kind = B_BAT; btns[nbtns++].idx = 0; rx -= 66; }
    SetRect(&btns[nbtns].r, rx - 32, 4, rx, BAR_H - 4); btns[nbtns].kind = B_VOL; btns[nbtns++].idx = 0; rx -= 32;
    SetRect(&btns[nbtns].r, rx - 32, 4, rx, BAR_H - 4); btns[nbtns].kind = B_NET; btns[nbtns++].idx = 0; rx -= 36;
    if (GetKeyboardLayoutList(0, NULL) > 1) { SetRect(&btns[nbtns].r, rx - 38, 4, rx, BAR_H - 4); btns[nbtns].kind = B_LANG; btns[nbtns++].idx = 0; rx -= 40; }      /* the keyboard layout, if there is a choice */
    for (int i = ntray - 1; i >= 0; i--) { SetRect(&btns[nbtns].r, rx - 28, 8, rx, BAR_H - 8); btns[nbtns].kind = B_TRAYAPP; btns[nbtns++].idx = i; rx -= 28; }
}

static int net_up(void)
{
    /* connected: the machine's host name resolves to an address that is not loopback */
    typedef int (WINAPI *fn)(void);
    static int state = -1;
    static DWORD at;
    if (state >= 0 && GetTickCount() - at < 30000) return state;
    HMODULE ip = LoadLibraryW(L"iphlpapi.dll");
    fn f = ip ? (fn)(void *)GetProcAddress(ip, "PortalsNetworkUp") : NULL;
    state = f ? f() : 0;
    at = GetTickCount();
    return state;
}
static int volume_pct(int *muted)
{
    int v, m;
    ui_sound_get(&v, &m);
    if (muted) *muted = m;
    return v;
}

static void lang_text(WCHAR t[12])                        /* "DEU", for a variant "ENG-I" */
{
    DWORD l = (DWORD)(ULONG_PTR)GetKeyboardLayout(0);
    if (!GetLocaleInfoW(l & 0xFFFF, LOCALE_SABBREVLANGNAME, t, 8)) lstrcpyW(t, L"?");
    if ((l & 0xFFFF) == 0x409) lstrcpyW(t, L"ENG");
    if (l >> 28 == 0xF) lstrcatW(t, L"-I");
}
static void bar_draw(void)
{
    cv_size(&cvBar, SW, BAR_H);
    Canvas *c = &cvBar;
    cv_fill(c, 0, 0, SW, BAR_H, T.bar);
    cv_fill(c, 0, 0, SW, 1, T.bar_border);
    HFONT f = ui_font(12, 0);
    for (int i = 0; i < nbtns; i++) {
        Btn *b = &btns[i];
        int x = b->r.left, y = b->r.top, w = b->r.right - x, h = b->r.bottom - y;
        int hot = i == bar_hot, down = i == bar_down;
        switch (b->kind) {
        case B_START:
            if (hot || start_open) cv_round(c, (float)x, (float)y, (float)w, (float)h, 6, start_open ? 0x4A3628 : T.bar_hover, 255);
            ui_icon(c, IC_START, x + (w - 26) / 2.0f, y + (h - 26) / 2.0f + (down ? 1 : 0), 26, 0, NULL);
            break;
        case B_PIN: {
            int ai = app_find_exe(bar_pins[b->idx]);
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 6, T.bar_hover, 255);
            ui_icon(c, ui_icon_for_exe(bar_pins[b->idx]), x + (w - 24) / 2.0f, y + (h - 24) / 2.0f - 1 + (down ? 1 : 0), 24, T.bar_text, ai >= 0 ? apps[ai].name : L"");
            break;
        }
        case B_TASK: {
            Task *t = &tasks[b->idx];
            int act = t->hwnd == active_hwnd && !IsIconic(t->hwnd);
            if (act) { cv_round(c, (float)x, (float)y, (float)w, (float)h, 6, 0x45322A, 255); cv_round_line(c, (float)x, (float)y, (float)w, (float)h, 6, 1, 0x5A4536, 255); }
            else if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 6, T.bar_hover, 255);
            task_icon(c, t, x + (w - 24) / 2.0f, y + (h - 24) / 2.0f - 2 + (down ? 1 : 0), 24);
            int pw = act ? 16 : 6;
            cv_round(c, x + (w - pw) / 2.0f, (float)(BAR_H - 8), (float)pw, 3, 1.5f, act ? T.accent : 0x9C8570, 255);
            break;
        }
        case B_TRAYAPP: {
            TrayItem *t = &tray[b->idx];
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            int ix = x + (w - 16) / 2, iy = y + (h - 16) / 2;
            if (t->has_icon) {
                for (int yy = 0; yy < 16; yy++) for (int xx = 0; xx < 16; xx++) {
                    u32 p = t->icon[yy * 16 + xx];
                    u32 *d = &c->px[(iy + yy) * c->w + ix + xx];
                    *d = mix(*d, p & 0xFFFFFF, (int)(p >> 24));
                }
            } else cv_circle(c, ix + 8.0f, iy + 8.0f, 5, T.accent, 255);
            break;
        }
        case B_NET:
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            ui_icon(c, net_up() ? IC_NETWORK : IC_NONET, x + (w - 18) / 2.0f, y + (h - 18) / 2.0f, 18, T.bar_text, NULL);
            break;
        case B_LANG: {
            WCHAR t[12];
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            lang_text(t);
            cv_text_in(c, f, x, y, w, h, t, T.bar_text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            break;
        }
        case B_VOL: {
            int muted, v = volume_pct(&muted);
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            ui_icon(c, muted || v == 0 ? IC_MUTE : IC_VOLUME, x + (w - 18) / 2.0f, y + (h - 18) / 2.0f, 18, T.bar_text, NULL);
            break;
        }
        case B_BAT: {
            SYSTEM_POWER_STATUS ps;
            GetSystemPowerStatus(&ps);
            int pct = ps.BatteryLifePercent > 100 ? -1 : ps.BatteryLifePercent, chg = (ps.BatteryFlag & 8) != 0, ac = ps.ACLineStatus == 1;
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            float bx = x + 6.0f, by = y + (h - 12) / 2.0f;
            cv_round_line(c, bx, by, 24, 12, 3, 1.3f, T.bar_text, 255);
            cv_round(c, bx + 24.5f, by + 3.5f, 2, 5, 1, T.bar_text, 255);
            u32 fill = chg ? 0x5CC46A : pct < 0 ? 0x9C8570 : pct <= 10 ? 0xE0503C : pct <= 20 ? 0xE0A030 : T.bar_text;
            if (pct > 0) cv_round(c, bx + 2.5f, by + 2.5f, 19.0f * pct / 100, 7, 1.5f, fill, 255);
            if (ac) ui_icon(c, IC_PLUG, bx + 6, by - 1, 14, 0xFFD860, NULL);
            WCHAR t[8];
            if (pct >= 0) wsprintfW(t, L"%d%%", pct); else lstrcpyW(t, L"?");
            cv_text(c, f, (int)bx + 30, y + (h - 15) / 2, t, T.bar_text);
            break;
        }
        case B_CLOCK: {
            SYSTEMTIME st;
            GetLocalTime(&st);
            WCHAR t1[16], t2[16];
            ui_fmt_clock(&st, t1, 0);
            ui_fmt_date(&st, t2);
            if (hot) cv_round(c, (float)x, (float)y, (float)w, (float)h, 5, T.bar_hover, 255);
            cv_text_in(c, f, x, y + 4, w - 8, 16, t1, T.bar_text, DT_RIGHT | DT_SINGLELINE);
            cv_text_in(c, f, x, y + 20, w - 8, 16, t2, T.bar_text, DT_RIGHT | DT_SINGLELINE);
            break;
        }
        case B_DESK:
            cv_fill(c, x + 2, 10, 1, BAR_H - 20, hot ? T.bar_dim : 0x4A3628);
            break;
        }
    }
}

static void bar_repaint(void) { bar_layout(); if (hBar) InvalidateRect(hBar, NULL, FALSE); }

static void bar_log(void)
{
    char a[120];
    for (int i = 0; i < nbtns; i++) {
        Btn *b = &btns[i];
        int cx = (b->r.left + b->r.right) / 2, cy = SH - BAR_H + (b->r.top + b->r.bottom) / 2;
        if (b->kind == B_START) ui_log("[explorer] taskbar start at %d,%d\n", cx, cy);
        else if (b->kind == B_PIN) { WideCharToMultiByte(CP_UTF8, 0, bar_pins[b->idx], -1, a, sizeof a, NULL, NULL); ui_log("[explorer] taskbar pinned %s at %d,%d\n", a, cx, cy); }
        else if (b->kind == B_TASK) {
            char e[80];
            WideCharToMultiByte(CP_UTF8, 0, tasks[b->idx].title, -1, a, sizeof a, NULL, NULL);
            WideCharToMultiByte(CP_UTF8, 0, tasks[b->idx].exe, -1, e, sizeof e, NULL, NULL);
            ui_log("[explorer] taskbar window %p \"%s\" (%s)%s at %d,%d\n", tasks[b->idx].hwnd, a, e, tasks[b->idx].hwnd == active_hwnd ? " active" : "", cx, cy);
        }
        else if (b->kind == B_CLOCK) ui_log("[explorer] taskbar clock at %d,%d\n", cx, cy);
        else if (b->kind == B_LANG) { WCHAR t[12]; lang_text(t); WideCharToMultiByte(CP_UTF8, 0, t, -1, a, sizeof a, NULL, NULL); ui_log("[explorer] taskbar keyboard %s at %d,%d\n", a, cx, cy); }
        else if (b->kind == B_VOL) ui_log("[explorer] taskbar volume at %d,%d\n", cx, cy);
        else if (b->kind == B_NET) ui_log("[explorer] taskbar network at %d,%d\n", cx, cy);
        else if (b->kind == B_TRAYAPP) ui_log("[explorer] taskbar tray icon %u at %d,%d\n", tray[b->idx].id, cx, cy);
    }
    ui_log("[explorer] taskbar: %d windows, %d tray icons\n", ntasks, ntray);
}

static void clock_timer(void)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    SetTimer(hBar, 1, (UINT)((60 - st.wSecond) * 1000 - st.wMilliseconds + 60), NULL);       /* the next minute */
}

static int show_desktop_on;
static HWND shown_desk[64];
static int nshown_desk;
static void toggle_show_desktop(void)
{
    if (!show_desktop_on) {
        nshown_desk = 0;
        for (int i = 0; i < ntasks; i++) if (!IsIconic(tasks[i].hwnd)) { if (nshown_desk < 64) shown_desk[nshown_desk++] = tasks[i].hwnd; ShowWindow(tasks[i].hwnd, SW_MINIMIZE); }
        show_desktop_on = 1;
        ui_log("[explorer] show desktop: %d windows minimised\n", nshown_desk);
    } else {
        for (int i = 0; i < nshown_desk; i++) if (IsWindow(shown_desk[i])) ShowWindow(shown_desk[i], SW_RESTORE);
        show_desktop_on = 0;
        ui_log("[explorer] show desktop: %d windows restored\n", nshown_desk);
    }
}

static void fly_toggle(int kind, int anchor_x);
static void switch_step(int dir);

static void bar_click(int i, int right)
{
    Btn *b = &btns[i];
    if (right) {
        POINT p;
        GetCursorPos(&p);
        HMENU mn = CreatePopupMenu();
        WCHAR exe[64] = L"";
        if (b->kind == B_TASK) lstrcpyW(exe, tasks[b->idx].exe);
        else if (b->kind == B_PIN) lstrcpyW(exe, bar_pins[b->idx]);
        int pinned = exe[0] && pin_index(pin_bar, exe) >= 0, n = 0;
        if (b->kind == B_PIN) { AppendMenuW(mn, MF_STRING, 12, L"Open"); n++; }
        if (exe[0] && app_find_exe(exe) >= 0) { AppendMenuW(mn, MF_STRING, 11, pinned ? L"Unpin from taskbar" : L"Pin to taskbar"); n++; }
        if (b->kind == B_TASK) { AppendMenuW(mn, MF_STRING, 10, L"Close window"); n++; }
        if (n) AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING, 1, L"Task Manager");
        AppendMenuW(mn, MF_STRING, 2, L"Taskbar settings");
        AppendMenuW(mn, MF_STRING, 3, L"Show the desktop");
        ui_log("[explorer] taskbar menu: %s%s%s\n", b->kind == B_PIN ? "open, " : "", exe[0] ? (pinned ? "unpin, " : "pin, ") : "", b->kind == B_TASK ? "close" : "");
        HWND target = b->kind == B_TASK ? tasks[b->idx].hwnd : NULL, before = GetForegroundWindow();
        SetForegroundWindow(hBar);                         /* the menu's keys (arrows, Enter, Esc) come to the taskbar */
        int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, SH - BAR_H, 0, hBar, NULL);
        DestroyMenu(mn);
        if (before && before != hBar && IsWindow(before) && c != 10 && c != 3) SetForegroundWindow(before);
        if (c == 1) launch_cmd(L"taskmgr.exe");
        else if (c == 2) launch_cmd(L"settings.exe personalisation");
        else if (c == 3) toggle_show_desktop();
        else if (c == 10 && target) { ui_log("[explorer] taskbar menu: close %p\n", target); PostMessageW(target, WM_SYSCOMMAND, SC_CLOSE, 0); }
        else if (c == 11) { pin_set(pin_bar, PIN_BAR, exe, !pinned); tasks_refresh(); bar_repaint(); bar_log(); }
        else if (c == 12) app_launch(app_find_exe(exe));
        return;
    }
    switch (b->kind) {
    case B_START: start_toggle(!start_open); break;
    case B_PIN: app_launch(app_find_exe(bar_pins[b->idx])); break;
    case B_TASK: {
        HWND w = tasks[b->idx].hwnd;
        if (w == active_hwnd && !IsIconic(w)) { ui_log("[explorer] taskbar click: minimise %p\n", w); ShowWindow(w, SW_MINIMIZE); }
        else { ui_log("[explorer] taskbar click: activate %p\n", w); SwitchToThisWindow(w, TRUE); }
        break;
    }
    case B_TRAYAPP: PostMessageW(tray[b->idx].hwnd, tray[b->idx].cbmsg, tray[b->idx].id, WM_LBUTTONUP); break;
    case B_NET: launch_cmd(L"settings.exe network"); break;
    case B_LANG: ActivateKeyboardLayout((HKL)(ULONG_PTR)HKL_NEXT, 0); break;
    case B_VOL: fly_toggle(1, (b->r.left + b->r.right) / 2); break;
    case B_BAT: launch_cmd(L"settings.exe power"); break;
    case B_CLOCK: fly_toggle(2, (b->r.left + b->r.right) / 2); break;
    case B_DESK: toggle_show_desktop(); break;
    }
}

enum { HK_ALTTAB = 1, HK_ALTSHIFTTAB, HK_WIN_E, HK_WIN_R, HK_WIN_D, HK_TASKMGR, HK_WIN_I };
static LRESULT CALLBACK BarProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_SHELLHOOKMSG && WM_SHELLHOOKMSG) {
        if (w == HSHELL_LANGUAGE) { bar_repaint(); bar_log(); return 0; }              /* another keyboard layout (the kernel's win32/nls/kernel/kbd.c) */
        if (w == HSHELL_PORTALS_TRAY) { tray_refresh(); bar_repaint(); bar_log(); return 0; }
        if (w == HSHELL_WINDOWACTIVATED || w == HSHELL_RUDEAPPACTIVATED) {
            HWND a = (HWND)l;
            if ((!a || !is_shell_window(a) || a == hDesk) && a != active_hwnd) {
                WCHAR t[100] = L"";
                char u[200];
                active_hwnd = a;
                if (a) GetWindowTextW(a, t, 100);
                WideCharToMultiByte(CP_UTF8, 0, t, -1, u, sizeof u, NULL, NULL);
                ui_log("[explorer] active window %p \"%s\"\n", a, u);
            }
        }
        tasks_refresh();
        bar_repaint();
        if (w == HSHELL_WINDOWCREATED || w == HSHELL_WINDOWDESTROYED) { show_desktop_on = 0; bar_log(); }
        return 0;
    }
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        bar_draw();
        cv_show(&cvBar, dc, 0, 0);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: case 0x02A3 /* WM_MOUSELEAVE */: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), hot = -1;
        if (m == WM_MOUSEMOVE) for (int i = 0; i < nbtns; i++) if (pt_in(x, y, &btns[i].r)) hot = i;
        if (hot != bar_hot) { bar_hot = hot; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        bar_down = bar_hot;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        int d = bar_down;
        bar_down = -1;
        InvalidateRect(h, NULL, FALSE);
        if (d >= 0 && d == bar_hot && d < nbtns) bar_click(d, 0);
        return 0;
    }
    case WM_RBUTTONUP: if (bar_hot >= 0 && bar_hot < nbtns) bar_click(bar_hot, 1); else { Btn none = { { 0, 0, 0, 0 }, -1, 0 }; btns[nbtns] = none; bar_click(nbtns, 1); } return 0;
    case WM_TIMER:
        if (w == 1) { bar_repaint(); clock_timer(); }
        return 0;
    case WM_SYSCOMMAND:
        if ((w & 0xFFF0) == SC_TASKLIST) { start_toggle(!start_open); return 0; }      /* the Windows key */
        if ((w & 0xFFF0) == SC_CLOSE) return 0;
        break;
    case WM_HOTKEY:
        switch (w) {
        case HK_ALTTAB: switch_step(1); break;
        case HK_ALTSHIFTTAB: switch_step(-1); break;
        case HK_WIN_E: launch_cmd(L"explorer.exe"); break;
        case HK_WIN_R: launch_cmd(L"run.exe"); break;
        case HK_WIN_D: toggle_show_desktop(); break;
        case HK_TASKMGR: launch_cmd(L"taskmgr.exe"); break;
        case HK_WIN_I: launch_cmd(L"settings.exe"); break;
        }
        return 0;
    case WM_POWERBROADCAST: bar_repaint(); return TRUE;
    case WM_TRAYCHANGED: tray_refresh(); bar_repaint(); return 0;
    case WM_CLOSE: return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ==== the Start menu ========================================================== */
#define ST_W 620
static int st_menu;
static int ST_H = 640, st_mode, st_hot = -1, st_sel, st_scroll, st_power;       /* mode: 0 pinned, 1 all programs, 2 search */
static WCHAR st_query[64];
static int st_items[200], st_nitems;                      /* indexes into apps[] shown in this mode */
typedef struct { RECT r; int kind, idx; } StHit;          /* kind 0 app, 1 "All apps"/"Back", 2 power, 3 sleep, 4 shut down, 5 restart, 6 user */
static StHit st_hits[260];
static int st_nhits;

static int wcontains(const WCHAR *hay, const WCHAR *needle)
{
    int nl = lstrlenW(needle), hl = lstrlenW(hay);
    for (int i = 0; i + nl <= hl; i++) {
        int k = 0;
        while (k < nl && (WCHAR)(ULONG_PTR)CharLowerW((LPWSTR)(ULONG_PTR)hay[i + k]) == (WCHAR)(ULONG_PTR)CharLowerW((LPWSTR)(ULONG_PTR)needle[k])) k++;
        if (k == nl) return i + 1;
    }
    return 0;
}
static void start_build(void)
{
    st_nitems = 0;
    if (st_query[0]) {
        st_mode = 2;
        /* names that start with the text first, then names that contain it; console programs are found too */
        for (int pass = 1; pass <= 2; pass++)
            for (int i = 0; i < napps; i++) {
                int at = wcontains(apps[i].name, st_query);
                if (!at) at = wcontains(apps[i].exe, st_query) ? 2 : 0;
                if ((pass == 1 && at == 1) || (pass == 2 && at > 1)) st_items[st_nitems++] = i;
            }
        if (st_sel >= st_nitems) st_sel = st_nitems ? st_nitems - 1 : 0;
    } else {
        if (st_mode == 2) st_mode = 0;
        if (st_mode == 1) { for (int i = 0; i < napps; i++) if (apps[i].gui || apps[i].lnk) st_items[st_nitems++] = i; }
        else {
            WCHAR e[64];
            for (int k = 0; st_nitems < 24 && pin_get(pin_start, k, e); k++) { int i = app_find_exe(e); if (i >= 0) st_items[st_nitems++] = i; }
        }
    }
}

static void st_hit_add(int x, int y, int w, int h, int kind, int idx)
{
    if (st_nhits >= 260) return;
    SetRect(&st_hits[st_nhits].r, x, y, x + w, y + h);
    st_hits[st_nhits].kind = kind; st_hits[st_nhits].idx = idx;
    st_nhits++;
}

static void start_draw(void)
{
    cv_size(&cvStart, ST_W, ST_H);
    Canvas *c = &cvStart;
    int W = ST_W, H = ST_H;
    st_nhits = 0;
    cv_fill(c, 0, 0, W, H, T.flyout);
    HFONT f = ui_font(13, 0), fb = ui_font(14, 1), fs = ui_font(12, 0);
    /* search */
    cv_round(c, 24, 22, (float)(W - 48), 38, 19, 0x1C130D, 255);
    cv_round_line(c, 24, 22, (float)(W - 48), 38, 19, 1, st_query[0] ? T.accent : 0x5A4536, 255);
    ui_icon(c, IC_SEARCH, 38, 32, 18, T.bar_dim, NULL);
    if (st_query[0]) {
        cv_text(c, ui_font(14, 0), 66, 31, st_query, T.bar_text);
        int tw = cv_text_w(c, ui_font(14, 0), st_query);
        cv_fill(c, 67 + tw, 31, 1, 19, T.bar_text);
    } else {
        cv_text(c, ui_font(14, 0), 66, 31, L"Search for apps, settings and documents", T.bar_dim);
        cv_fill(c, 64, 31, 1, 19, T.bar_text);
    }
    int by = H - 64;
    cv_clip(c, 0, 72, W, by - 72);
    if (st_mode == 0) {
        cv_text(c, fb, 36, 80, L"Pinned", T.bar_text);
        int bw = 92, bx = W - 36 - bw;
        cv_round(c, (float)bx, 76, (float)bw, 28, 5, st_hot >= 0 && st_hits[0].kind == 1 && st_hot == 0 ? 0x4A3628 : 0x38281D, 255);
        cv_text(c, fs, bx + 12, 82, L"All apps", T.bar_text);
        ui_icon(c, IC_CHEVRON, (float)(bx + bw - 24), 82, 14, T.bar_text, NULL);
        st_hit_add(bx, 76, bw, 28, 1, 1);
        int cols = 6, cw = (W - 48) / cols;
        for (int k = 0; k < st_nitems; k++) {
            App *a = &apps[st_items[k]];
            int x = 24 + (k % cols) * cw, y = 118 + (k / cols) * 92;
            st_hit_add(x + 2, y, cw - 4, 86, 0, st_items[k]);
            if (st_hot == st_nhits - 1) cv_round(c, (float)(x + 2), (float)y, (float)(cw - 4), 86, 6, 0x3D2B1F, 255);
            ui_icon(c, a->icon, x + (cw - 36) / 2.0f, (float)(y + 10), 36, T.bar_text, a->name);
            cv_text_in(c, fs, x + 4, y + 56, cw - 8, 18, a->name, T.bar_text, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        if (!st_nitems) cv_text(c, f, 36, 124, L"Nothing is pinned. Right-click a program under All apps to pin it.", T.bar_dim);
    } else {
        int y = 80;
        if (st_mode == 1) {
            cv_text(c, fb, 36, 80, L"All apps", T.bar_text);
            int bw = 76, bx = W - 36 - bw;
            cv_round(c, (float)bx, 76, (float)bw, 28, 5, st_hot == 0 ? 0x4A3628 : 0x38281D, 255);
            ui_icon(c, IC_BACK, (float)(bx + 10), 83, 14, T.bar_text, NULL);
            cv_text(c, fs, bx + 30, 82, L"Back", T.bar_text);
            st_hit_add(bx, 76, bw, 28, 1, 0);
        } else cv_text(c, fb, 36, 80, st_nitems ? L"Best match" : L"No results", T.bar_text);
        y = 114;
        int rows = (by - y) / 44;
        if (st_scroll > st_nitems - rows) st_scroll = st_nitems - rows;
        if (st_scroll < 0) st_scroll = 0;
        cv_clip(c, 0, y, W, by - y);
        for (int k = st_scroll; k < st_nitems && k < st_scroll + rows; k++) {
            App *a = &apps[st_items[k]];
            int ry = y + (k - st_scroll) * 44;
            st_hit_add(24, ry, W - 48, 40, 0, st_items[k]);
            int sel = st_mode == 2 && k == st_sel;
            if (st_hot == st_nhits - 1 || sel) cv_round(c, 24, (float)ry, (float)(W - 48), 40, 6, sel ? 0x45322A : 0x3D2B1F, 255);
            if (sel) cv_round(c, 24, (float)(ry + 11), 3, 18, 1.5f, T.accent, 255);
            ui_icon(c, a->icon, 40, (float)(ry + 8), 24, T.bar_text, a->name);
            cv_text(c, f, 78, ry + 11, a->name, T.bar_text);
            cv_text_in(c, fs, 300, ry + 12, W - 48 - 290, 18, a->gui ? L"App" : L"Console program", T.bar_dim, DT_RIGHT | DT_SINGLELINE);
        }
    }
    cv_unclip(c);
    /* the bottom strip: the user, the power button */
    cv_fill(c, 0, by, W, 64, T.flyout2);
    cv_fill(c, 0, by, W, 1, 0x3E2C20);
    WCHAR user[64] = L"User";
    DWORD un = 64;
    GetUserNameW(user, &un);
    st_hit_add(28, by + 12, 180, 40, 6, 0);
    if (st_hot == st_nhits - 1) cv_round(c, 28, (float)(by + 12), 180, 40, 6, 0x38281D, 255);
    cv_circle(c, 52, (float)(by + 32), 15, T.accent, 255);
    WCHAR ini[2] = { user[0], 0 };
    CharUpperW(ini);
    cv_text_in(c, ui_font(14, 1), 37, by + 23, 30, 20, ini, T.accent_text, DT_CENTER | DT_SINGLELINE);
    cv_text(c, f, 78, by + 24, user, T.bar_text);
    st_hit_add(W - 28 - 40, by + 12, 40, 40, 2, 0);
    if (st_hot == st_nhits - 1 || st_power) cv_round(c, (float)(W - 68), (float)(by + 12), 40, 40, 6, 0x45322A, 255);
    ui_icon(c, IC_POWER, (float)(W - 58), (float)(by + 22), 20, T.bar_text, NULL);
    if (st_power) {
        static const WCHAR *lbl[3] = { L"Sleep", L"Shut down", L"Restart" };
        static const int ico[3] = { IC_SLEEP, IC_SHUTDOWN, IC_RESTART };
        int pw = 170, ph = 3 * 38 + 10, px = W - 28 - pw, py = by + 6 - ph;
        cv_round(c, (float)px, (float)py, (float)pw, (float)ph, 8, 0x33241A, 255);
        cv_round_line(c, (float)px, (float)py, (float)pw, (float)ph, 8, 1, 0x5A4536, 255);
        for (int i = 0; i < 3; i++) {
            st_hit_add(px + 5, py + 5 + i * 38, pw - 10, 36, 3 + i, 0);
            if (st_hot == st_nhits - 1) cv_round(c, (float)(px + 5), (float)(py + 5 + i * 38), (float)(pw - 10), 36, 5, 0x4A3628, 255);
            ui_icon(c, ico[i], (float)(px + 16), (float)(py + 14 + i * 38), 18, T.bar_text, NULL);
            cv_text(c, f, px + 46, py + 14 + i * 38, lbl[i], T.bar_text);
        }
    }
}

static void start_log(void)
{
    RECT wr;
    char a[100];
    GetWindowRect(hStart, &wr);
    static const char *modes[3] = { "pinned", "all", "search" };
    WideCharToMultiByte(CP_UTF8, 0, st_query, -1, a, sizeof a, NULL, NULL);
    ui_log("[explorer] start menu %s: %d items, query \"%s\"\n", modes[st_mode], st_nitems, a);
    for (int i = 0; i < st_nhits; i++) {
        StHit *s = &st_hits[i];
        int cx = wr.left + (s->r.left + s->r.right) / 2, cy = wr.top + (s->r.top + s->r.bottom) / 2;
        if (s->kind == 0) { WideCharToMultiByte(CP_UTF8, 0, apps[s->idx].exe, -1, a, sizeof a, NULL, NULL); ui_log("[explorer] start item %s at %d,%d\n", a, cx, cy); }
        else if (s->kind == 1) ui_log("[explorer] start button %s at %d,%d\n", s->idx ? "allapps" : "back", cx, cy);
        else if (s->kind == 2) ui_log("[explorer] start button power at %d,%d\n", cx, cy);
        else if (s->kind >= 3 && s->kind <= 5) ui_log("[explorer] start power %s at %d,%d\n", s->kind == 3 ? "sleep" : s->kind == 4 ? "shutdown" : "restart", cx, cy);
    }
    ui_log("[explorer] start menu listed\n");
}

static void start_refresh(int log)
{
    start_build();
    start_draw();                                          /* (also lays out the hit rectangles) */
    InvalidateRect(hStart, NULL, FALSE);
    if (log) start_log();
}

static void start_toggle(int open)
{
    if (open == start_open) return;
    start_open = open;
    if (open) {
        if (GetTickCount() - apps_tick > 5000) scan_apps();
        st_mode = 0; st_query[0] = 0; st_hot = -1; st_sel = 0; st_scroll = 0; st_power = 0;
        ST_H = SH - BAR_H - 24 < 640 ? SH - BAR_H - 24 : 640;
        SetWindowPos(hStart, HWND_TOPMOST, (SW - ST_W) / 2, SH - BAR_H - 12 - ST_H, ST_W, ST_H, SWP_NOACTIVATE);
        start_build();
        start_draw();
        ShowWindow(hStart, SW_SHOW);
        SetForegroundWindow(hStart);
        SetFocus(hStart);
        InvalidateRect(hStart, NULL, FALSE);
        start_log();
        ui_log("[explorer] start menu open\n");
    } else {
        ShowWindow(hStart, SW_HIDE);
        ui_log("[explorer] start menu closed\n");
    }
    if (hBar) InvalidateRect(hBar, NULL, FALSE);
}

static void power_action(int kind)
{
    start_toggle(0);
    if (kind == 3) {
        typedef BOOLEAN (WINAPI *ss_fn)(BOOLEAN, BOOLEAN, BOOLEAN);
        HMODULE p = LoadLibraryW(L"powrprof.dll");
        ss_fn f = p ? (ss_fn)(void *)GetProcAddress(p, "SetSuspendState") : NULL;
        ui_log("[explorer] power: sleep\n");
        if (f) f(FALSE, FALSE, FALSE);
    } else {
        ui_log("[explorer] power: %s\n", kind == 4 ? "shut down" : "restart");
        if (!ui_power(kind != 4)) MessageBoxW(NULL, L"Portals could not shut down: your account may not have the right to.", L"Power", MB_OK | MB_ICONWARNING);
    }
}

static void start_activate(StHit *s)
{
    switch (s->kind) {
    case 0: { int i = s->idx; start_toggle(0); app_launch(i); break; }
    case 1: st_mode = s->idx; st_scroll = 0; st_hot = -1; start_refresh(1); break;
    case 2: st_power = !st_power; start_refresh(1); break;
    case 3: case 4: case 5: power_action(s->kind); break;
    case 6: start_toggle(0); launch_cmd(L"settings.exe accounts"); break;
    }
}

static LRESULT CALLBACK StartProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (!cvStart.dc) start_draw();
        cv_show(&cvStart, dc, 0, 0);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && start_open && !st_menu) start_toggle(0);
        return 0;
    case WM_MOUSEMOVE: case 0x02A3: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), hot = -1;
        if (m == WM_MOUSEMOVE) for (int i = st_nhits - 1; i >= 0; i--) if (pt_in(x, y, &st_hits[i].r)) { hot = i; break; }
        if (hot != st_hot) { st_hot = hot; start_draw(); InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l);
        for (int i = st_nhits - 1; i >= 0; i--) if (pt_in(x, y, &st_hits[i].r)) { StHit s = st_hits[i]; start_activate(&s); return 0; }
        if (st_power) { st_power = 0; start_refresh(0); }
        return 0;
    }
    case WM_RBUTTONUP: {
        int x = (short)LOWORD(l), y = (short)HIWORD(l), ai = -1;
        for (int i = st_nhits - 1; i >= 0; i--) if (pt_in(x, y, &st_hits[i].r) && st_hits[i].kind == 0) { ai = st_hits[i].idx; break; }
        if (ai < 0) return 0;
        WCHAR exe[64];
        lstrcpyW(exe, apps[ai].exe);
        int ps = pin_index(pin_start, exe) >= 0, pb = pin_index(pin_bar, exe) >= 0;
        POINT p;
        GetCursorPos(&p);
        HMENU mn = CreatePopupMenu();
        AppendMenuW(mn, MF_STRING, 1, L"Open");
        AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
        AppendMenuW(mn, MF_STRING, 2, ps ? L"Unpin from Start" : L"Pin to Start");
        AppendMenuW(mn, MF_STRING, 3, pb ? L"Unpin from taskbar" : L"Pin to taskbar");
        ui_log("[explorer] start item menu: open, %s, %s\n", ps ? "unpin from start" : "pin to start", pb ? "unpin from taskbar" : "pin to taskbar");
        st_menu = 1;
        int c = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
        st_menu = 0;
        DestroyMenu(mn);
        if (c == 1) { start_toggle(0); app_launch(app_find_exe(exe)); }
        else if (c == 2) { pin_set(pin_start, PIN_START, exe, !ps); start_refresh(1); }
        else if (c == 3) { pin_set(pin_bar, PIN_BAR, exe, !pb); tasks_refresh(); bar_repaint(); bar_log(); SetForegroundWindow(h); }
        else if (GetForegroundWindow() != h) start_toggle(0);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (st_mode) { st_scroll -= (short)HIWORD(w) / 120 * 2; start_refresh(0); }
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { if (st_power) { st_power = 0; start_refresh(0); } else if (st_query[0]) { st_query[0] = 0; start_refresh(1); } else start_toggle(0); }
        else if (w == VK_DOWN && st_mode == 2) { if (st_sel < st_nitems - 1) st_sel++; start_refresh(0); }
        else if (w == VK_UP && st_mode == 2) { if (st_sel > 0) st_sel--; start_refresh(0); }
        else if (w == VK_RETURN && st_mode == 2 && st_nitems) { StHit s = { { 0, 0, 0, 0 }, 0, st_items[st_sel] }; start_activate(&s); }
        return 0;
    case WM_CHAR: {
        int n = lstrlenW(st_query);
        if (w == 8) { if (n) st_query[n - 1] = 0; }
        else if (w >= 32 && n < 60) { st_query[n] = (WCHAR)w; st_query[n + 1] = 0; }
        else return 0;
        st_sel = 0; st_scroll = 0; st_power = 0;
        start_refresh(1);
        return 0;
    }
    case WM_CLOSE: start_toggle(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ==== Alt+Tab ================================================================= */
static HWND sw_list[32];
static int sw_n, sw_sel;
static void switch_draw(void)
{
    int cw = 132, W = sw_n * cw + 24, H = 150;
    cv_size(&cvSwitch, W, H);
    Canvas *c = &cvSwitch;
    cv_fill(c, 0, 0, W, H, T.flyout);
    HFONT f = ui_font(12, 0);
    for (int i = 0; i < sw_n; i++) {
        int x = 12 + i * cw;
        Task *t = NULL;
        for (int k = 0; k < ntasks; k++) if (tasks[k].hwnd == sw_list[i]) t = &tasks[k];
        if (i == sw_sel) { cv_round(c, (float)(x + 2), 12, (float)(cw - 4), (float)(H - 24), 8, 0x45322A, 255); cv_round_line(c, (float)(x + 2), 12, (float)(cw - 4), (float)(H - 24), 8, 2, T.accent, 255); }
        if (!t) continue;
        task_icon(c, t, x + (cw - 48) / 2.0f, 28, 48);
        cv_text_in(c, f, x + 8, 88, cw - 16, 34, t->title[0] ? t->title : t->app, T.bar_text, DT_CENTER | DT_WORDBREAK | DT_END_ELLIPSIS);
    }
}
static void switch_commit(int cancel)
{
    KillTimer(hSwitch, 1);
    ShowWindow(hSwitch, SW_HIDE);
    if (!cancel && sw_sel >= 0 && sw_sel < sw_n && IsWindow(sw_list[sw_sel])) {
        char a[120];
        WCHAR t[100];
        GetWindowTextW(sw_list[sw_sel], t, 100);
        WideCharToMultiByte(CP_UTF8, 0, t, -1, a, sizeof a, NULL, NULL);
        ui_log("[explorer] alt-tab: switch to %p \"%s\"\n", sw_list[sw_sel], a);
        SwitchToThisWindow(sw_list[sw_sel], TRUE);
    }
    sw_n = 0;
}
static void switch_step(int dir)
{
    if (!IsWindowVisible(hSwitch)) {
        WinList wl;
        wl.n = 0;
        EnumWindows(enum_cb, (LPARAM)&wl);                 /* top of the z-order first: the most recently used */
        tasks_refresh();
        sw_n = wl.n > 9 ? 9 : wl.n;
        if (sw_n > (SW - 60) / 132) sw_n = (SW - 60) / 132;
        if (!sw_n) return;
        for (int i = 0; i < sw_n; i++) sw_list[i] = wl.list[i];
        /* the first window is the one in front (unless the desktop is): start on the next one */
        sw_sel = (sw_n > 1 && sw_list[0] == GetForegroundWindow()) ? (dir > 0 ? 1 : sw_n - 1) : 0;
        switch_draw();
        SetWindowPos(hSwitch, HWND_TOPMOST, (SW - cvSwitch.w) / 2, (SH - BAR_H - cvSwitch.h) / 2, cvSwitch.w, cvSwitch.h, SWP_NOACTIVATE);
        ShowWindow(hSwitch, SW_SHOWNOACTIVATE);
        SetTimer(hSwitch, 1, 40, NULL);                    /* only while it is up: watches for Alt being released */
        ui_log("[explorer] alt-tab: %d windows, selected %d\n", sw_n, sw_sel);
    } else {
        sw_sel = (sw_sel + dir + sw_n) % sw_n;
        switch_draw();
        ui_log("[explorer] alt-tab: selected %d\n", sw_sel);
    }
    InvalidateRect(hSwitch, NULL, FALSE);
}
static LRESULT CALLBACK SwitchProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); cv_show(&cvSwitch, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_TIMER:
        if (!(GetAsyncKeyState(VK_MENU) & 0x8000)) switch_commit(0);
        else if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) switch_commit(1);
        return 0;
    case WM_LBUTTONUP: {
        int i = ((short)LOWORD(l) - 12) / 132;
        if (i >= 0 && i < sw_n) { sw_sel = i; switch_commit(0); }
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}

/* ==== flyouts: volume (1), calendar (2) ========================================= */
static int fly_kind, fly_drag;
static void sound_apply(int pct, int mute) { ui_sound_set(pct, mute); }
static void fly_draw(void)
{
    RECT rc;
    GetClientRect(hFly, &rc);
    cv_size(&cvFly, rc.right, rc.bottom);
    Canvas *c = &cvFly;
    cv_fill(c, 0, 0, rc.right, rc.bottom, T.flyout);
    HFONT f = ui_font(13, 0);
    if (fly_kind == 1) {
        int muted, v = volume_pct(&muted);
        WCHAR t[8];
        ui_icon(c, muted || !v ? IC_MUTE : IC_VOLUME, 18, 22, 20, T.bar_text, NULL);
        int x0 = 54, x1 = rc.right - 56;
        cv_round(c, (float)x0, 30, (float)(x1 - x0), 4, 2, 0x5A4536, 255);
        cv_round(c, (float)x0, 30, (float)((x1 - x0) * v / 100), 4, 2, T.accent, 255);
        cv_circle(c, (float)(x0 + (x1 - x0) * v / 100), 32, 8, T.accent, 255);
        cv_circle(c, (float)(x0 + (x1 - x0) * v / 100), 32, 4, T.flyout, 255);
        wsprintfW(t, L"%d", v);
        cv_text_in(c, f, rc.right - 46, 23, 30, 20, t, T.bar_text, DT_RIGHT | DT_SINGLELINE);
    } else {
        SYSTEMTIME st;
        GetLocalTime(&st);
        static const WCHAR *mon[12] = { L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August", L"September", L"October", L"November", L"December" };
        static const WCHAR *dw[7] = { L"Mo", L"Tu", L"We", L"Th", L"Fr", L"Sa", L"Su" };
        static const WCHAR *dn[7] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday" };
        WCHAR t[64];
        wsprintfW(t, L"%s, %d %s", dn[st.wDayOfWeek], st.wDay, mon[st.wMonth - 1]);
        cv_text(c, ui_font(15, 1), 20, 16, t, T.bar_text);
        wsprintfW(t, L"%s %d", mon[st.wMonth - 1], st.wYear);
        cv_fill(c, 0, 50, rc.right, 1, 0x3E2C20);
        cv_text(c, ui_font(13, 1), 20, 62, t, T.bar_text);
        int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
        if ((st.wYear % 4 == 0 && st.wYear % 100 != 0) || st.wYear % 400 == 0) mdays[1] = 29;
        int first = ((int)st.wDayOfWeek - ((int)st.wDay - 1) % 7 + 7) % 7;        /* weekday of the 1st, Sunday = 0 */
        int col0 = (first + 6) % 7, cw = (rc.right - 40) / 7;
        for (int i = 0; i < 7; i++) cv_text_in(c, ui_font(12, 0), 20 + i * cw, 92, cw, 18, dw[i], T.bar_dim, DT_CENTER | DT_SINGLELINE);
        for (int d = 1; d <= mdays[st.wMonth - 1]; d++) {
            int k = col0 + d - 1, x = 20 + (k % 7) * cw, y = 116 + (k / 7) * 34;
            if (d == st.wDay) cv_circle(c, x + cw / 2.0f, y + 10.0f, 14, T.accent, 255);
            wsprintfW(t, L"%d", d);
            cv_text_in(c, f, x, y + 1, cw, 18, t, d == st.wDay ? T.accent_text : T.bar_text, DT_CENTER | DT_SINGLELINE);
        }
    }
}
static void fly_toggle(int kind, int anchor_x)
{
    if (IsWindowVisible(hFly) && (fly_kind == kind || !kind)) { ShowWindow(hFly, SW_HIDE); return; }
    if (!kind) return;
    fly_kind = kind;
    int w = kind == 1 ? 320 : 330, h = kind == 1 ? 64 : 340;
    int x = anchor_x - w / 2;
    if (x + w > SW - 12) x = SW - 12 - w;
    SetWindowPos(hFly, HWND_TOPMOST, x, SH - BAR_H - 12 - h, w, h, SWP_NOACTIVATE);
    ShowWindow(hFly, SW_SHOW);
    SetForegroundWindow(hFly);
    InvalidateRect(hFly, NULL, FALSE);
    ui_log("[explorer] flyout %s open at %d,%d size %dx%d\n", kind == 1 ? "volume" : "calendar", x, SH - BAR_H - 12 - h, w, h);
}
static void fly_volume_at(int x)
{
    RECT rc;
    GetClientRect(hFly, &rc);
    int x0 = 54, x1 = rc.right - 56, v = (x - x0) * 100 / (x1 - x0);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    sound_apply(v, 0);
    InvalidateRect(hFly, NULL, FALSE);
    InvalidateRect(hBar, NULL, FALSE);
}
static LRESULT CALLBACK FlyProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); fly_draw(); cv_show(&cvFly, dc, 0, 0); EndPaint(h, &ps); return 0; }
    case WM_ACTIVATE: if (LOWORD(w) == WA_INACTIVE) { fly_drag = 0; ShowWindow(h, SW_HIDE); } return 0;
    case WM_LBUTTONDOWN:
        if (fly_kind == 1) {
            if ((short)LOWORD(l) < 46) { int muted, v = volume_pct(&muted); sound_apply(v, !muted); InvalidateRect(h, NULL, FALSE); InvalidateRect(hBar, NULL, FALSE); }
            else { fly_drag = 1; SetCapture(h); fly_volume_at((short)LOWORD(l)); }
        }
        return 0;
    case WM_MOUSEMOVE: if (fly_drag) fly_volume_at((short)LOWORD(l)); return 0;
    case WM_LBUTTONUP: if (fly_drag) { fly_drag = 0; ReleaseCapture(); int muted; ui_log("[explorer] volume %d\n", volume_pct(&muted)); } return 0;
    case WM_KEYDOWN: if (w == VK_ESCAPE) ShowWindow(h, SW_HIDE); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ==== start-up ================================================================== */
static void screen_changed(void)
{
    SW = GetSystemMetrics(SM_CXSCREEN); SH = GetSystemMetrics(SM_CYSCREEN);
    wallpaper_render();
    SetWindowPos(hDesk, NULL, 0, 0, SW, SH, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(hBar, HWND_TOPMOST, 0, SH - BAR_H, SW, BAR_H, SWP_NOACTIVATE);
    RECT wa = { 0, 0, SW, SH - BAR_H };
    SystemParametersInfoW(SPI_SETWORKAREA, 0, &wa, 0);
    start_toggle(0);
    ShowWindow(hSwitch, SW_HIDE);
    ShowWindow(hFly, SW_HIDE);
    desk_scan();
    bar_layout();
    InvalidateRect(hDesk, NULL, FALSE);
    InvalidateRect(hBar, NULL, FALSE);
    ui_log("[explorer] screen %dx%d, work area %dx%d\n", SW, SH, SW, SH - BAR_H);
    bar_log();
}

static LRESULT CALLBACK DeskProcOuter(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DISPLAYCHANGE) { screen_changed(); return 0; }
    if (m == WM_SETTINGCHANGE && w != SPI_SETWORKAREA) {
        theme_load();
        theme_push();
        wallpaper_render();
        desk_dirty = 1;
        InvalidateRect(hDesk, NULL, FALSE);
        InvalidateRect(hBar, NULL, FALSE);
        ui_log("[explorer] settings changed: accent %06X, %s\n", T.accent, T.dark ? "dark" : "light");
        return 0;
    }
    return DeskProc(h, m, w, l);
}

/* the window manager draws menu bars, popup menus and focus marks in the user's colours too */
static void theme_push(void)
{
    typedef DWORD (WINAPI *theme_fn)(DWORD, int);
    theme_fn f = (theme_fn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PortalsSetTheme");
    if (f) f(T.accent, T.dark);
}
static void reg_class(const WCHAR *name, WNDPROC proc, UINT style)
{
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.lpfnWndProc = proc; wc.hInstance = hInst; wc.lpszClassName = name; wc.style = style;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassW(&wc);
}

int shell_main(HINSTANCE inst, HINSTANCE prev, LPSTR cmdl, int show)
{
    (void)prev; (void)show; (void)cmdl;
    hInst = inst;
    theme_load();
    SW = GetSystemMetrics(SM_CXSCREEN); SH = GetSystemMetrics(SM_CYSCREEN);
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_DESKTOPDIRECTORY | CSIDL_FLAG_CREATE, NULL, 0, desk_dir)) || !desk_dir[0]) lstrcpyW(desk_dir, L"C:\\Users\\User\\Desktop");
    CreateDirectoryW(desk_dir, NULL);
    WM_SHELLHOOKMSG = RegisterWindowMessageW(L"SHELLHOOK");
    reg_class(L"Progman", DeskProcOuter, CS_DBLCLKS);
    reg_class(L"Shell_TrayWnd", BarProc, CS_DBLCLKS);
    reg_class(L"PortalsStart", StartProc, 0);
    reg_class(L"PortalsSwitcher", SwitchProc, 0);
    reg_class(L"PortalsFlyout", FlyProc, 0);

    CoInitialize(NULL);
    pins_load();
    make_shortcuts();
    scan_apps();
    wallpaper_render();
    hDesk = CreateWindowExW(WS_EX_TOOLWINDOW, L"Progman", L"Program Manager", WS_POPUP, 0, 0, SW, SH, NULL, NULL, inst, NULL);
    SetShellWindow(hDesk);
    desk_scan();
    ShowWindow(hDesk, SW_SHOW);
    hBar = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"Shell_TrayWnd", L"", WS_POPUP, 0, SH - BAR_H, SW, BAR_H, NULL, NULL, inst, NULL);
    SetPropW(hBar, L"PortalsShellStart", (HANDLE)(ULONG_PTR)GetTickCount());
    hStart = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"PortalsStart", L"Start", WS_POPUP, (SW - ST_W) / 2, SH - BAR_H - 12 - ST_H, ST_W, ST_H, NULL, NULL, inst, NULL);
    hSwitch = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"PortalsSwitcher", L"", WS_POPUP, 0, 0, 300, 150, NULL, NULL, inst, NULL);
    hFly = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"PortalsFlyout", L"", WS_POPUP, 0, 0, 320, 64, NULL, NULL, inst, NULL);
    ui_round_window(hStart); ui_round_window(hSwitch); ui_round_window(hFly);

    SetTaskmanWindow(hBar);
    RegisterShellHookWindow(hBar);
    RECT wa = { 0, 0, SW, SH - BAR_H };
    SystemParametersInfoW(SPI_SETWORKAREA, 0, &wa, 0);
    RegisterHotKey(hBar, HK_ALTTAB, MOD_ALT, VK_TAB);
    RegisterHotKey(hBar, HK_ALTSHIFTTAB, MOD_ALT | MOD_SHIFT, VK_TAB);
    RegisterHotKey(hBar, HK_WIN_E, MOD_WIN, 'E');
    RegisterHotKey(hBar, HK_WIN_R, MOD_WIN, 'R');
    RegisterHotKey(hBar, HK_WIN_D, MOD_WIN, 'D');
    RegisterHotKey(hBar, HK_WIN_I, MOD_WIN, 'I');
    RegisterHotKey(hBar, HK_TASKMGR, MOD_CONTROL | MOD_SHIFT, VK_ESCAPE);
    int muted, vol = volume_pct(&muted);
    sound_apply(vol, muted);
    tray_refresh();
    tasks_refresh();
    bar_layout();
    ShowWindow(hBar, SW_SHOWNOACTIVATE);
    clock_timer();
    CloseHandle(CreateThread(NULL, 0, desk_watch, NULL, 0, NULL));
    {   /* what closing the lid does (Settings > Power keeps it per user) */
        typedef int (WINAPI *lid_fn)(int);
        lid_fn lf = (lid_fn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "PortalsLidAction");
        DWORD la;
        if (lf && reg_get_dw(HKEY_CURRENT_USER, L"Software\\Portals\\Power", L"LidAction", &la) && la <= 1) lf((int)la);
    }
    theme_push();
    ui_log("[explorer] theme: accent %06X, %s\n", T.accent, T.dark ? "dark" : "light");
    ui_log("[explorer] shell ready: %dx%d, %d programs, desktop %d icons\n", SW, SH, napps, nditems);
    bar_log();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
