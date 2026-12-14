/*
 * gcontrols.c - the GUI test of the newer controls (tests/gui/gui-test.py):
 * user32's ListBox (with its standard vertical scroll bar), ComboBox
 * (drop-down list), ScrollBar control, a multi-line EDIT with WS_VSCROLL,
 * and comctl32's progress bar, trackbar, up-down (with a buddy edit), tab
 * control, list view (report view, columns, small icons from an image
 * list), tree view and status bar. It prints where the parts are on the
 * screen ("GUITEST controls at NAME x,y") and what happens
 * ("GUITEST controls listbox sel=3 [Item 4]"...). F2 opens a dialog from a
 * DIALOGEX template (gcontrols.rc) with LISTBOX, COMBOBOX, SCROLLBAR and
 * common controls in it.
 */
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include "gcontrols.h"

static HWND lb, cb, sb, pb, tb, ud, udedit, tab, lv, tv, st, ed;
static HTREEITEM tv_docs, tv_pics;
static int sbpos = 20, lbtop = -1;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("GUITEST controls ");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
static void at(const char *name, HWND h, int x, int y)          /* a point in h's client area, on the screen */
{
    POINT p = { x, y };
    ClientToScreen(h, &p);
    say("at %s %ld,%ld", name, p.x, p.y);
}
static int CALLBACK by_name(LPARAM a, LPARAM b, LPARAM lp)       /* LVM_SORTITEMSEX: item indexes */
{
    wchar_t x[64], y[64];
    ListView_GetItemText(lv, (int)a, 0, x, 64);
    ListView_GetItemText(lv, (int)b, 0, y, 64);
    return lp ? wcscmp(y, x) : wcscmp(x, y);
}
static HIMAGELIST make_images(void)
{
    HIMAGELIST il = ImageList_Create(16, 16, ILC_COLOR32, 3, 1);
    static const COLORREF cols[3] = { RGB(232, 115, 26), RGB(90, 140, 200), RGB(80, 160, 80) };
    for (int i = 0; i < 3; i++) {
        BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), 16, -16, 1, 32, BI_RGB } };
        void *bits;
        HBITMAP bm = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        DWORD *px = bits;
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
            int dx = x - 8, dy = y - 8;
            DWORD c = cols[i];
            px[y * 16 + x] = (dx * dx + dy * dy <= 49) ? 0xFF000000 | ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF) : 0;
        }
        ImageList_Add(il, bm, NULL);
        DeleteObject(bm);
    }
    return il;
}

static void report(HWND h)
{
    RECT r;
    at("listbox_item3", lb, 60, (int)SendMessageW(lb, LB_GETITEMHEIGHT, 0, 0) * 3 + 10);
    GetWindowRect(lb, &r);
    say("at listbox_down %ld,%ld", r.right - 9, r.bottom - 9);
    GetWindowRect(cb, &r);
    say("at combo %ld,%ld", (r.left + r.right) / 2, (r.top + r.bottom) / 2);
    GetWindowRect(sb, &r);
    say("at scroll_right %ld,%ld", r.right - 8, (r.top + r.bottom) / 2);
    say("at scroll_page %ld,%ld", r.right - 40, (r.top + r.bottom) / 2);
    GetWindowRect(pb, &r);
    say("at progress %ld,%ld fill %ld,%ld", r.left, r.top, r.left + (r.right - r.left) / 4, (r.top + r.bottom) / 2);
    GetWindowRect(tb, &r);
    say("at trackbar_right %ld,%ld", r.right - 20, (r.top + r.bottom) / 2);
    GetWindowRect(ud, &r);
    say("at updown_up %ld,%ld", (r.left + r.right) / 2, r.top + 6);
    RECT ir;
    TabCtrl_GetItemRect(tab, 1, &ir);
    at("tab1", tab, (ir.left + ir.right) / 2, (ir.top + ir.bottom) / 2);
    ListView_GetItemRect(lv, 2, &ir, LVIR_BOUNDS);
    at("listview_item2", lv, 60, (ir.top + ir.bottom) / 2);
    at("listview_header0", lv, 40, 10);
    *(HTREEITEM *)&ir = tv_docs;
    SendMessageW(tv, TVM_GETITEMRECT, TRUE, (LPARAM)&ir);
    at("tree_docs_button", tv, ir.left - 12, (ir.top + ir.bottom) / 2);
    *(HTREEITEM *)&ir = tv_docs;
    SendMessageW(tv, TVM_GETITEMRECT, TRUE, (LPARAM)&ir);
    at("tree_docs", tv, ir.left + 10, (ir.top + ir.bottom) / 2);
    at("tree_docs_child", tv, ir.left + 30, (ir.top + ir.bottom) / 2 + (ir.bottom - ir.top));
    GetWindowRect(ed, &r);
    say("at edit_down %ld,%ld", r.right - 9, r.bottom - 9);
    GetWindowRect(st, &r);
    say("at status %ld,%ld", r.left + 10, (r.top + r.bottom) / 2);
    (void)h;
}

static INT_PTR CALLBACK dlgproc(HWND d, UINT m, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (m == WM_INITDIALOG) {
        static const char *names[] = { "First", "Second", "Third" };
        for (int i = 0; i < 3; i++) {
            SendDlgItemMessageA(d, IDC_DLB, LB_ADDSTRING, 0, (LPARAM)names[i]);
            SendDlgItemMessageA(d, IDC_DCB, CB_ADDSTRING, 0, (LPARAM)names[i]);
        }
        SendDlgItemMessageA(d, IDC_DCB, CB_SETCURSEL, 1, 0);
        SendDlgItemMessageA(d, IDC_DLB, LB_SETCURSEL, 2, 0);
        SendDlgItemMessageA(d, IDC_DPB, PBM_SETPOS, 70, 0);
        SCROLLINFO si = { sizeof si, SIF_ALL, 0, 50, 10, 25, 0 };
        SetScrollInfo(GetDlgItem(d, IDC_DSB), SB_CTL, &si, TRUE);
        char c1[32], c2[32], c3[32], c4[32], t[32];
        GetClassNameA(GetDlgItem(d, IDC_DLB), c1, 32); GetClassNameA(GetDlgItem(d, IDC_DCB), c2, 32);
        GetClassNameA(GetDlgItem(d, IDC_DSB), c3, 32); GetClassNameA(GetDlgItem(d, IDC_DPB), c4, 32);
        SendDlgItemMessageA(d, IDC_DLB, LB_GETTEXT, 2, (LPARAM)t);
        say("dialog classes %s %s %s %s listbox=%d [%s] combo=%d", c1, c2, c3, c4, (int)SendDlgItemMessageA(d, IDC_DLB, LB_GETCOUNT, 0, 0), t,
            (int)SendDlgItemMessageA(d, IDC_DCB, CB_GETCURSEL, 0, 0));
        RECT r;
        GetWindowRect(d, &r);
        say("dialog at %ld,%ld size %ldx%ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
        return TRUE;
    }
    if (m == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)) {
        char t[32] = "";
        int i = (int)SendDlgItemMessageA(d, IDC_DCB, CB_GETCURSEL, 0, 0);
        SendDlgItemMessageA(d, IDC_DCB, CB_GETLBTEXT, i, (LPARAM)t);
        say("dialog closed %d combo [%s]", LOWORD(wp), t);
        EndDialog(d, LOWORD(wp));
        return TRUE;
    }
    return FALSE;
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CREATE: {
        HINSTANCE inst = ((CREATESTRUCTW *)lp)->hInstance;
        lb = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY, 12, 12, 180, 150, h, (HMENU)10, inst, NULL);
        for (int i = 1; i <= 14; i++) { wchar_t t[32]; swprintf(t, 32, L"Item %d", i); SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)t); }
        cb = CreateWindowExW(0, L"COMBOBOX", NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 210, 12, 180, 200, h, (HMENU)11, inst, NULL);
        static const char *fruit[] = { "Apple", "Banana", "Cherry", "Date", "Elderberry", "Fig" };
        for (int i = 0; i < 6; i++) SendMessageA(cb, CB_ADDSTRING, 0, (LPARAM)fruit[i]);       /* ANSI strings through SendMessageA */
        SendMessageW(cb, CB_SETCURSEL, 0, 0);
        sb = CreateWindowExW(0, L"SCROLLBAR", NULL, WS_CHILD | WS_VISIBLE | SBS_HORZ, 210, 56, 180, 17, h, (HMENU)12, inst, NULL);
        SCROLLINFO si = { sizeof si, SIF_ALL, 0, 100, 10, sbpos, 0 };
        SetScrollInfo(sb, SB_CTL, &si, TRUE);
        pb = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | WS_VISIBLE, 210, 84, 180, 16, h, (HMENU)13, inst, NULL);
        SendMessageW(pb, PBM_SETRANGE32, 0, 100);
        SendMessageW(pb, PBM_SETPOS, 60, 0);
        tb = CreateWindowExW(0, TRACKBAR_CLASSW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_AUTOTICKS, 210, 108, 180, 36, h, (HMENU)14, inst, NULL);
        SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(0, 10));
        SendMessageW(tb, TBM_SETPOS, TRUE, 3);
        SendMessageW(tb, TBM_SETPAGESIZE, 0, 2);
        udedit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"0", WS_CHILD | WS_VISIBLE | ES_NUMBER, 410, 12, 100, 28, h, (HMENU)15, inst, NULL);
        ud = CreateWindowExW(0, UPDOWN_CLASSW, NULL, WS_CHILD | WS_VISIBLE | UDS_SETBUDDYINT | UDS_ALIGNRIGHT | UDS_ARROWKEYS | UDS_AUTOBUDDY,
                             0, 0, 0, 0, h, (HMENU)16, inst, NULL);
        SendMessageW(ud, UDM_SETRANGE32, 0, 10);
        SendMessageW(ud, UDM_SETPOS32, 0, 0);
        tab = CreateWindowExW(0, WC_TABCONTROLW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP, 410, 52, 290, 92, h, (HMENU)17, inst, NULL);
        static const wchar_t *tabs[] = { L"General", L"Details", L"Advanced" };
        for (int i = 0; i < 3; i++) { TCITEMW ti = { TCIF_TEXT }; ti.pszText = (wchar_t *)tabs[i]; TabCtrl_InsertItem(tab, i, &ti); }
        lv = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS,
                             12, 176, 380, 180, h, (HMENU)18, inst, NULL);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
        ListView_SetImageList(lv, make_images(), LVSIL_SMALL);
        static const wchar_t *cols[] = { L"Name", L"Size", L"Kind" };
        for (int i = 0; i < 3; i++) { LVCOLUMNW c = { LVCF_TEXT | LVCF_WIDTH | LVCF_FMT }; c.pszText = (wchar_t *)cols[i]; c.cx = i ? 90 : 160; c.fmt = i == 1 ? LVCFMT_RIGHT : LVCFMT_LEFT; ListView_InsertColumn(lv, i, &c); }
        static const wchar_t *names[] = { L"report.txt", L"photo.png", L"notes.md", L"budget.xls", L"song.mp3", L"zeta.doc", L"alpha.bin", L"movie.mkv" };
        for (int i = 0; i < 8; i++) {
            LVITEMW it = { LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM };
            it.iItem = i; it.pszText = (wchar_t *)names[i]; it.iImage = i % 3; it.lParam = i;
            ListView_InsertItem(lv, &it);
            wchar_t sz[16]; swprintf(sz, 16, L"%d KB", (i + 1) * 12);
            ListView_SetItemText(lv, i, 1, sz);
            ListView_SetItemText(lv, i, 2, i % 2 ? L"Media" : L"Document");
        }
        tv = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS,
                             410, 176, 290, 180, h, (HMENU)19, inst, NULL);
        TVINSERTSTRUCTW ins = { TVI_ROOT, TVI_LAST };
        ins.item.mask = TVIF_TEXT;
        ins.item.pszText = L"This PC";
        HTREEITEM root = TreeView_InsertItem(tv, &ins);
        ins.hParent = root;
        ins.item.pszText = L"Documents"; tv_docs = TreeView_InsertItem(tv, &ins);
        ins.item.pszText = L"Pictures"; tv_pics = TreeView_InsertItem(tv, &ins);
        ins.item.pszText = L"Music"; TreeView_InsertItem(tv, &ins);
        ins.hParent = tv_docs;
        ins.item.pszText = L"Letters"; TreeView_InsertItem(tv, &ins);
        ins.item.pszText = L"Reports"; TreeView_InsertItem(tv, &ins);
        ins.hParent = tv_pics;
        ins.item.pszText = L"Holidays"; TreeView_InsertItem(tv, &ins);
        TreeView_Expand(tv, root, TVE_EXPAND);
        ed = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"Line 1\r\nLine 2\r\nLine 3\r\nLine 4\r\nLine 5\r\nLine 6\r\nLine 7\r\nLine 8\r\nLine 9\r\nLine 10",
                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE, 410, 364, 290, 80, h, (HMENU)20, inst, NULL);
        st = CreateStatusWindowW(WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, L"Ready", h, 21);
        int parts[2] = { 300, -1 };
        SendMessageW(st, SB_SETPARTS, 2, (LPARAM)parts);
        SendMessageW(st, SB_SETTEXTW, 1, (LPARAM)L"Portals common controls");
        HWND tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, h, NULL, inst, NULL);
        TOOLINFOW ti = { sizeof ti, TTF_IDISHWND | TTF_SUBCLASS, h, (UINT_PTR)tb };
        ti.lpszText = L"Drag to choose a value";
        SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
        SetTimer(h, 1, 250, NULL);
        say("created");
        return 0;
    }
    case WM_SIZE: SendMessageW(st, WM_SIZE, 0, 0); return 0;
    case WM_APP: report(h); return 0;
    case WM_TIMER: {
        int t = (int)SendMessageW(lb, LB_GETTOPINDEX, 0, 0);
        if (t != lbtop) { if (lbtop >= 0) say("listbox top=%d", t); lbtop = t; }
        static int edtop = 0;
        int e = (int)SendMessageW(ed, EM_GETFIRSTVISIBLELINE, 0, 0);
        if (e != edtop) { say("edit top=%d", e); edtop = e; }
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == 10 && HIWORD(wp) == LBN_SELCHANGE) {
            int i = (int)SendMessageW(lb, LB_GETCURSEL, 0, 0);
            char t[32] = "";
            SendMessageA(lb, LB_GETTEXT, i, (LPARAM)t);
            say("listbox sel=%d [%s]", i, t);
        }
        if (LOWORD(wp) == 11 && HIWORD(wp) == CBN_SELCHANGE) {
            int i = (int)SendMessageW(cb, CB_GETCURSEL, 0, 0);
            char t[32] = "";
            SendMessageA(cb, CB_GETLBTEXT, i, (LPARAM)t);
            say("combo sel=%d [%s] len=%d", i, t, (int)SendMessageA(cb, CB_GETLBTEXTLEN, i, 0));
        }
        if (LOWORD(wp) == 11 && HIWORD(wp) == CBN_DROPDOWN) say("combo dropdown");
        return 0;
    case WM_HSCROLL:
        if ((HWND)lp == sb) {
            switch (LOWORD(wp)) {
            case SB_LINERIGHT: sbpos += 1; break;
            case SB_LINELEFT: sbpos -= 1; break;
            case SB_PAGERIGHT: sbpos += 10; break;
            case SB_PAGELEFT: sbpos -= 10; break;
            case SB_THUMBTRACK: case SB_THUMBPOSITION: sbpos = HIWORD(wp); break;
            default: return 0;
            }
            SCROLLINFO si = { sizeof si, SIF_POS, 0, 0, 0, sbpos, 0 };
            sbpos = SetScrollInfo(sb, SB_CTL, &si, TRUE);
            say("scroll pos=%d", sbpos);
        } else if ((HWND)lp == tb && LOWORD(wp) == TB_ENDTRACK) say("trackbar pos=%d", (int)SendMessageW(tb, TBM_GETPOS, 0, 0));
        return 0;
    case WM_VSCROLL:
        if ((HWND)lp == ud && LOWORD(wp) == SB_THUMBPOSITION) {
            wchar_t t[16]; GetWindowTextW(udedit, t, 16);
            say("updown pos=%d buddy=[%ls]", (int)SendMessageW(ud, UDM_GETPOS32, 0, 0), t);
        }
        return 0;
    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm->hwndFrom == tab && nm->code == TCN_SELCHANGE) say("tab=%d", TabCtrl_GetCurSel(tab));
        if (nm->hwndFrom == lv && nm->code == LVN_ITEMCHANGED) {
            NMLISTVIEW *l = (NMLISTVIEW *)lp;
            if ((l->uNewState & LVIS_SELECTED) && !(l->uOldState & LVIS_SELECTED)) {
                wchar_t t[64]; ListView_GetItemText(lv, l->iItem, 0, t, 64);
                say("listview sel=%d [%ls] selected=%d", l->iItem, t, ListView_GetSelectedCount(lv));
            }
        }
        if (nm->hwndFrom == lv && nm->code == LVN_COLUMNCLICK) {
            ListView_SortItemsEx(lv, by_name, 0);
            wchar_t t[64], u[64]; ListView_GetItemText(lv, 0, 0, t, 64); ListView_GetItemText(lv, 7, 0, u, 64);
            say("listview column %d clicked, sorted [%ls] .. [%ls]", ((NMLISTVIEW *)lp)->iSubItem, t, u);
        }
        if (nm->hwndFrom == tv && nm->code == TVN_ITEMEXPANDEDW) {
            NMTREEVIEWW *t = (NMTREEVIEWW *)lp;
            wchar_t s[64]; TVITEMW it = { TVIF_TEXT | TVIF_HANDLE, t->itemNew.hItem }; it.pszText = s; it.cchTextMax = 64; TreeView_GetItem(tv, &it);
            say("tree %s [%ls]", t->action == TVE_EXPAND ? "expanded" : "collapsed", s);
        }
        if (nm->hwndFrom == tv && nm->code == TVN_SELCHANGEDW) {
            NMTREEVIEWW *t = (NMTREEVIEWW *)lp;
            wchar_t s[64]; TVITEMW it = { TVIF_TEXT | TVIF_HANDLE, t->itemNew.hItem }; it.pszText = s; it.cchTextMax = 64; TreeView_GetItem(tv, &it);
            HTREEITEM p = TreeView_GetParent(tv, t->itemNew.hItem);
            wchar_t ps[64] = L""; TVITEMW pi = { TVIF_TEXT | TVIF_HANDLE, p }; pi.pszText = ps; pi.cchTextMax = 64; if (p) TreeView_GetItem(tv, &pi);
            say("tree sel [%ls] parent [%ls]", s, ps);
        }
        if (nm->hwndFrom == ud && nm->code == UDN_DELTAPOS) say("updown delta %d", ((NMUPDOWN *)lp)->iDelta);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_F2) { INT_PTR r = DialogBoxParamW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_CONTROLS), h, dlgproc, 0); say("dialog result=%d", (int)r); }
        return 0;
    case WM_DESTROY: say("closed"); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsControls";
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    RECT r = { 0, 0, 712, 480 };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND h = CreateWindowW(L"PortalsControls", L"Controls", WS_OVERLAPPEDWINDOW, 100, 60, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    UpdateWindow(h);
    PostMessageW(h, WM_APP, 0, 0);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_F2) m.hwnd = h;     /* F2 belongs to the window, whatever has the focus */
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
