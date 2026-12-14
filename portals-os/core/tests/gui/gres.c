/* gres.c - GUI test: resources. A string table (LoadString), VERSIONINFO
 * (version.dll), an icon and a bitmap (LoadIcon, LoadBitmap, SS_ICON and
 * SS_BITMAP controls), a menu (LoadMenu; the dialog's menu bar, a popup with
 * a submenu) and a dialog template (DialogBoxParam with an edit box, a check
 * box and OK/Cancel). tests/gui/gui-test.py clicks the menu, types a name,
 * ticks the box and presses OK. */
#include <windows.h>
#include <stdio.h>
#include "gres.h"

static HINSTANCE inst;
static int hello_count;
static wchar_t name[64];
static int remember;

static void center(HWND dlg, int id, const char *what)
{
    RECT r;
    GetWindowRect(GetDlgItem(dlg, id), &r);
    printf("GUITEST res ctl %s at %ld,%ld size %ldx%ld\n", what, (r.left + r.right) / 2, (r.top + r.bottom) / 2,
           r.right - r.left, r.bottom - r.top);
}

static INT_PTR CALLBACK dlg_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG: {
        wchar_t s[64];
        LoadStringW(inst, IDS_GREETING, s, 64);
        SetDlgItemTextW(h, IDC_GREETING, s);
        RECT wr, cr;
        GetWindowRect(h, &wr);
        GetClientRect(h, &cr);
        POINT o = { 0, 0 };
        ClientToScreen(h, &o);
        HMENU m = GetMenu(h);
        printf("GUITEST res dialog init param=%d window %ld,%ld size %ldx%ld client at %ld,%ld size %ldx%ld menu=%d items=%d\n",
               (int)lp, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, o.x, o.y, cr.right, cr.bottom,
               m != NULL, m ? GetMenuItemCount(m) : 0);
        center(h, IDC_APPICON, "icon");
        center(h, IDC_LOGO, "logo");
        center(h, IDC_NAME, "name");
        center(h, IDC_REMEMBER, "remember");
        center(h, IDOK, "ok");
        fflush(stdout);
        return TRUE;
    }
    case WM_INITMENUPOPUP:
        printf("GUITEST res initmenupopup items=%d\n", GetMenuItemCount((HMENU)wp)); fflush(stdout);
        return FALSE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_HELLO: {
            wchar_t s[64];
            LoadStringW(inst, IDS_HELLO, s, 64);
            SetDlgItemTextW(h, IDC_STATUS, s);
            hello_count++;
            printf("GUITEST res menu hello %d\n", hello_count); fflush(stdout);
            return TRUE;
        }
        case IDM_DEEP: printf("GUITEST res menu deep\n"); fflush(stdout); return TRUE;
        case IDOK:
            GetDlgItemTextW(h, IDC_NAME, name, 64);
            remember = IsDlgButtonChecked(h, IDC_REMEMBER) == BST_CHECKED;
            EndDialog(h, IDOK);
            return TRUE;
        case IDCANCEL: EndDialog(h, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    inst = hi;
    /* string table */
    wchar_t s[64];
    char a[64];
    const wchar_t *ro = NULL;
    int n1 = LoadStringW(inst, IDS_TITLE, s, 64), n2 = LoadStringA(inst, IDS_GREETING, a, 64);
    int n3 = LoadStringW(inst, IDS_HELLO, (LPWSTR)&ro, 0);
    printf("GUITEST res strings %d [%ls] %d [%s] %d %s\n", n1, s, n2, a, n3, ro && !wcsncmp(ro, L"Hello, menu!", 12) ? "pointer-ok" : "pointer-bad");

    /* raw resources */
    HRSRC r = FindResourceW(inst, MAKEINTRESOURCEW(IDD_MAIN), (LPCWSTR)RT_DIALOG);
    DWORD dsize = r ? SizeofResource(inst, r) : 0;
    const WORD *tmpl = r ? LockResource(LoadResource(inst, r)) : NULL;
    printf("GUITEST res dialog template %lu bytes, DLGTEMPLATEEX=%d\n", dsize, tmpl && tmpl[0] == 1 && tmpl[1] == 0xFFFF);

    /* version information of this file */
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    DWORD hnd, vsize = GetFileVersionInfoSizeW(path, &hnd);
    void *vi = vsize ? malloc(vsize) : NULL;
    VS_FIXEDFILEINFO *ffi = NULL;
    wchar_t *prod = NULL;
    char *desc = NULL;
    UINT len = 0, len2 = 0, len3 = 0;
    if (vi && GetFileVersionInfoW(path, 0, vsize, vi)) {
        VerQueryValueW(vi, L"\\", (void **)&ffi, &len);
        VerQueryValueW(vi, L"\\StringFileInfo\\040904B0\\ProductName", (void **)&prod, &len2);
        VerQueryValueA(vi, "\\StringFileInfo\\040904b0\\FileDescription", (void **)&desc, &len3);
    }
    if (ffi && len == sizeof *ffi && ffi->dwSignature == 0xFEEF04BD)
        printf("GUITEST res version=%lu.%lu.%lu.%lu product=[%ls] description=[%s]\n", HIWORD(ffi->dwFileVersionMS),
               LOWORD(ffi->dwFileVersionMS), HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS),
               prod ? prod : L"?", desc ? desc : "?");
    else printf("GUITEST res version=none (size %lu)\n", vsize);

    /* icon, bitmap, menu */
    HICON ic = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    ICONINFO ii = { 0 };
    BITMAP bm = { 0 };
    if (ic && GetIconInfo(ic, &ii) && ii.hbmColor) GetObjectW(ii.hbmColor, sizeof bm, &bm);
    HBITMAP logo = LoadBitmapW(inst, MAKEINTRESOURCEW(IDB_LOGO));
    BITMAP lb = { 0 };
    if (logo) GetObjectW(logo, sizeof lb, &lb);
    HMENU menu = LoadMenuW(inst, MAKEINTRESOURCEW(IDR_MENU));
    wchar_t ms[64] = L"";
    GetMenuStringW(GetSubMenu(menu, 0), IDM_HELLO, ms, 64, MF_BYCOMMAND);
    printf("GUITEST res icon %ldx%ld bitmap %ldx%ld menu %d/%d [%ls] checked=%d grayed=%d\n", bm.bmWidth, bm.bmHeight,
           lb.bmWidth, lb.bmHeight, GetMenuItemCount(menu), GetMenuItemCount(GetSubMenu(menu, 0)), ms,
           (GetMenuState(menu, IDM_CHECK, MF_BYCOMMAND) & MF_CHECKED) != 0,
           (GetMenuState(menu, IDM_DISABLED, MF_BYCOMMAND) & MF_GRAYED) != 0);
    DestroyMenu(menu);
    fflush(stdout);

    INT_PTR res = DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, dlg_proc, 42);
    printf("GUITEST res dialog result=%d name=[%ls] remember=%d hello=%d\n", (int)res, name, remember, hello_count);
    fflush(stdout);
    return 0;
}
