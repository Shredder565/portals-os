/*
 * dialog.c - dialog boxes from templates (user32): DialogBoxParam,
 * DialogBoxIndirectParam, CreateDialogParam, CreateDialogIndirectParam (A
 * and W), EndDialog, DefDlgProc, MapDialogRect, GetDialogBaseUnits,
 * GetNextDlgTabItem / GetNextDlgGroupItem.
 *
 * A template is a DLGTEMPLATE or DLGTEMPLATEEX resource (what rc/windres
 * make of DIALOG / DIALOGEX): the dialog's style, size in dialog units,
 * menu, class, caption and font, then one entry per control. Dialog units
 * are converted with the base units of our UI font (average character
 * width / 4 and height / 8, like Windows). The dialog window is of class
 * "#32770" (DefDlgProc) unless the template names another; it keeps the
 * dialog procedure in its extra bytes (DWLP_DLGPROC, DWLP_MSGRESULT,
 * DWLP_USER at 8, 0, 16, like Windows x64). Controls: BUTTON, EDIT,
 * STATIC (with SS_ICON / SS_BITMAP from resources), LISTBOX, COMBOBOX,
 * SCROLLBAR (controls2.c), the common controls (win32/comctl32) and every
 * class the program registered; a class that does not exist becomes an
 * empty frame with the same id, so the dialog still opens. Modal dialogs disable their owner and run a message
 * loop with IsDialogMessage (Tab, Enter = default button, Esc = IDCANCEL)
 * until EndDialog.
 */
#include "u.h"

#define DS_ABSALIGN 0x01
#define DS_SETFONT 0x40
#define DS_CENTER 0x0800
#define DS_CENTERMOUSE 0x1000
#define DS_CONTROL 0x0400
#define DWLP_MSGRESULT 0
#define DWLP_DLGPROC 8
#define DWLP_USER 16
#define DLGWINDOWEXTRA 30
#define WM_NEXTDLGCTL 0x0028
#define DM_GETDEFID 0x0400
#define DM_SETDEFID 0x0401
#define IDOK 1
#define IDCANCEL 2
#define BS_DEFPUSHBUTTON 1
#define STM_SETICON 0x0170
#define STM_SETIMAGE 0x0172
typedef INT_PTR (WINAPI *DLGPROC)(HWND, UINT, WPARAM, LPARAM);

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }

/* per dialog: the modal loop's state */
#define MAXDLG 32
static struct { HWND h; int modal, ended; INT_PTR result; } dlgs[MAXDLG];
static int dlg_slot(HWND h, int make)
{
    for (int i = 0; i < MAXDLG; i++) if (dlgs[i].h == h && h) return i;
    if (!make) return -1;
    for (int i = 0; i < MAXDLG; i++) if (!dlgs[i].h || !IsWindow(dlgs[i].h)) { memset(&dlgs[i], 0, sizeof dlgs[i]); dlgs[i].h = h; return i; }
    return -1;
}

static LONG_PTR getl(HWND h, int i) { return (LONG_PTR)SYS(NtGetLong, h, (u64)(s64)i, 8); }
static void setl(HWND h, int i, LONG_PTR v) { SYS(NtSetLong, h, (u64)(s64)i, v, 8, 1); }

/* ---- DefDlgProc ------------------------------------------------------------------- */
static HWND first_tab(HWND dlg);
static int IsIconic_(HWND h) { return (int)SYS(NtQuery, Q_ISICONIC, h); }
static LRESULT dlg_default(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE: send_msg(h, WM_COMMAND, IDCANCEL, (LPARAM)(HWND)SYS(NtQuery, Q_GETDLGITEM, h, IDCANCEL)); return 0;
    case WM_NEXTDLGCTL: {
        HWND t = lp & 0xFFFF ? (HWND)wp : first_tab(h);
        if (t) SetFocus(t);
        return 0;
    }
    case DM_GETDEFID: {
        HWND kids[128];
        int n = (int)SYS(NtListWindows, h, kids, 128);
        for (int i = 0; i < n; i++) {
            wnd_info w;
            if (SYS(NtWndInfo, kids[i], &w) && (w.style & 0xF) == BS_DEFPUSHBUTTON && (w.style & WS_CHILD)) {
                wchar c[16];
                SYS(NtClassLong, kids[i], -0x100, 0, c);
                if (!wicmp(c, (const wchar *)L"BUTTON")) return 0x534B0000 | (u16)w.id;    /* DC_HASDEFID */
            }
        }
        return 0;
    }
    case WM_ACTIVATE:
        if ((wp & 0xFFFF) && !IsIconic_(h)) {
            HWND f = GetFocus();
            if (!f || (f != h && !SYS(NtQuery, Q_ISCHILD, h, f))) { HWND t = first_tab(h); SetFocus(t ? t : h); }
        }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT WINAPI DefDlgProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    DLGPROC proc = (DLGPROC)getl(h, DWLP_DLGPROC);
    if (proc) {
        setl(h, DWLP_MSGRESULT, 0);
        INT_PTR r = proc(h, msg, wp, lp);
        if (r) {
            switch (msg) {                                        /* these return the value itself */
            case WM_CTLCOLOREDIT: case WM_CTLCOLORBTN: case WM_CTLCOLORDLG: case WM_CTLCOLORSTATIC: case 0x0132: case 0x0134:
            case 0x0039: case 0x002E: case 0x002F: case 0x0037: case WM_INITDIALOG:
                return r;
            }
            return getl(h, DWLP_MSGRESULT);
        }
        if (!IsWindow(h)) return 0;
    }
    return dlg_default(h, msg, wp, lp);
}
static LRESULT WINAPI DefDlgProcA(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return DefDlgProcW(h, msg, wp, lp); }

static void dlg_class(void)
{
    static int done;
    if (done) return;
    done = 1;
    WNDCLASSEX_ wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc; wc.style = CS_DBLCLKS; wc.lpfnWndProc = DefDlgProcW; wc.cbWndExtra = DLGWINDOWEXTRA;
    wc.hbrBackground = (HBRUSH)(ULONG_PTR)16;                     /* COLOR_BTNFACE + 1 */
    wc.hCursor = (HCURSOR)(ULONG_PTR)(CURSOR_TAG | 32512);
    wc.lpszClassName = (const wchar *)L"#32770";
    SYS(NtRegisterClass, &wc, 1);
}

/* ---- base units ----------------------------------------------------------------------- */
static void base_units(int *bx, int *by)
{
    static int cx, cy;
    if (!cx) {
        HDC dc = GetDC(NULL);
        static const wchar alpha[] = { 'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O','P','Q','R','S','T','U','V',
                                       'W','X','Y','Z','a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p','q','r',
                                       's','t','u','v','w','x','y','z', 0 };
        RECT r = { 0, 0, 4000, 100 };
        DrawTextW(dc, alpha, 52, &r, 0x20 | 0x400 | 0x800);
        ReleaseDC(NULL, dc);
        cx = (r.right / 26 + 1) / 2;
        cy = r.bottom;
        if (cx <= 0) cx = 7;
        if (cy <= 0) cy = 16;
    }
    *bx = cx; *by = cy;
}
static LONG WINAPI GetDialogBaseUnits(void) { int x, y; base_units(&x, &y); return (LONG)((u32)y << 16 | (u16)x); }
static int dux(int v) { int x, y; base_units(&x, &y); return (v * x + 2) / 4; }
static int duy(int v) { int x, y; base_units(&x, &y); return (v * y + 4) / 8; }
static BOOL WINAPI MapDialogRect(HWND h, RECT *r)
{
    (void)h;
    if (!r) return FALSE;
    r->left = dux(r->left); r->right = dux(r->right); r->top = duy(r->top); r->bottom = duy(r->bottom);
    return TRUE;
}

/* ---- templates --------------------------------------------------------------------------- */
/* sz_Or_Ord: 0 = none, 0xFFFF + ordinal, or a string; returns the pointer after it */
static const u16 *sz_or_ord(const u16 *p, const wchar **out)
{
    if (p[0] == 0) { *out = NULL; return p + 1; }
    if (p[0] == 0xFFFF) { *out = (const wchar *)(ULONG_PTR)p[1]; return p + 2; }
    *out = (const wchar *)p;
    while (*p) p++;
    return p + 1;
}
static const u16 *align4(const u16 *p) { return (const u16 *)(((ULONG_PTR)p + 3) & ~3ull); }

static HWND first_tab(HWND dlg)
{
    HWND kids[128];
    int n = (int)SYS(NtListWindows, dlg, kids, 128);
    for (int i = 0; i < n; i++) {
        wnd_info w;
        if (SYS(NtWndInfo, kids[i], &w) && (w.style & WS_TABSTOP) && (w.style & WS_VISIBLE) && !(w.style & WS_DISABLED)) return kids[i];
    }
    return NULL;
}

static HWND WINAPI GetNextDlgTabItem(HWND dlg, HWND ctl, BOOL prev)
{
    HWND kids[128], list[128];
    int n = (int)SYS(NtListWindows, dlg, kids, 128), k = 0, cur = -1;
    for (int i = 0; i < n; i++) {
        wnd_info w;
        if (!SYS(NtWndInfo, kids[i], &w) || !(w.style & WS_TABSTOP) || !(w.style & WS_VISIBLE) || (w.style & WS_DISABLED)) continue;
        if (kids[i] == ctl) cur = k;
        list[k++] = kids[i];
    }
    if (!k) return ctl;
    if (cur < 0) return list[prev ? k - 1 : 0];
    return list[(cur + (prev ? k - 1 : 1)) % k];
}
static HWND WINAPI GetNextDlgGroupItem(HWND dlg, HWND ctl, BOOL prev) { return GetNextDlgTabItem(dlg, ctl, prev); }

static const wchar *ctl_class(const wchar *c, int *placeholder)
{
    *placeholder = 0;
    if (IS_INTRES(c)) {
        switch ((ULONG_PTR)c) {
        case 0x80: return (const wchar *)L"BUTTON";
        case 0x81: return (const wchar *)L"EDIT";
        case 0x82: return (const wchar *)L"STATIC";
        case 0x83: return (const wchar *)L"ListBox";
        case 0x84: return (const wchar *)L"ScrollBar";
        case 0x85: return (const wchar *)L"ComboBox";
        }
        *placeholder = 1;                                         /* an unknown predefined class */
        return (const wchar *)L"STATIC";
    }
    return c;
}

/* make the dialog window and its controls, send WM_INITDIALOG */
static HWND create_dialog(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC proc, LPARAM param, int modal, HWND *focus_out)
{
    const u16 *p = tmpl;
    if (!p) { set_err(87); return NULL; }
    int ex = p[0] == 1 && p[1] == 0xFFFF;
    DWORD style, exstyle;
    int n, x, y, cx, cy;
    if (ex) {
        exstyle = *(const u32 *)(p + 4); style = *(const u32 *)(p + 6);
        n = p[8]; x = (s16)p[9]; y = (s16)p[10]; cx = (s16)p[11]; cy = (s16)p[12];
        p += 13;
    } else {
        style = *(const u32 *)p; exstyle = *(const u32 *)(p + 2);
        n = p[4]; x = (s16)p[5]; y = (s16)p[6]; cx = (s16)p[7]; cy = (s16)p[8];
        p += 9;
    }
    const wchar *menu, *cls, *title;
    p = sz_or_ord(p, &menu);
    p = sz_or_ord(p, &cls);
    p = sz_or_ord(p, &title);
    if (style & DS_SETFONT) {                                     /* point size [, weight, italic, charset], face: we use our UI font */
        p += ex ? 3 : 1;
        while (*p) p++;
        p++;
    }
    if (IS_INTRES(title)) title = NULL;
    dlg_class();

    /* window rectangle from the client size in dialog units */
    int child = (style & WS_CHILD) != 0;
    int l, t, r, b;
    nc_metrics(style, exstyle, child, &l, &t, &r, &b);
    if (!child && !(style & WS_POPUP)) { nc_metrics(style | WS_CAPTION, exstyle, 0, &l, &t, &r, &b); }
    int menu_h = (menu && (style & WS_CAPTION) == WS_CAPTION) ? MENUBAR_H : 0;
    int ww = dux(cx) + l + r, wh = duy(cy) + t + b + menu_h;
    int px = dux(x), py = duy(y);
    HWND top_owner = owner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, owner) : NULL;
    if (child) { /* relative to the parent's client area */ }
    else if (style & (DS_CENTER | DS_CENTERMOUSE)) {
        RECT orc, wa;
        SYS(NtMetrics, 1, 0, &wa);
        if (top_owner && SYS(NtQuery, Q_ISVISIBLE, top_owner) && SYS(NtGetRect, top_owner, 1, &orc)) {
            px = orc.left + (orc.right - orc.left - ww) / 2; py = orc.top + (orc.bottom - orc.top - wh) / 2;
        } else { px = (wa.right - wa.left - ww) / 2 + wa.left; py = (wa.bottom - wa.top - wh) / 2 + wa.top; }
    } else if (!(style & DS_ABSALIGN) && top_owner) {
        POINT o = { 0, 0 };
        SYS(NtMapPoints, top_owner, 0, &o, 1);
        px += o.x; py += o.y;
    } else if (!top_owner && x == 0 && y == 0) {
        RECT wa;
        SYS(NtMetrics, 1, 0, &wa);
        px = (wa.right - wa.left - ww) / 2 + wa.left; py = (wa.bottom - wa.top - wh) / 2 + wa.top;
    }
    if (!child) {
        RECT wa;
        SYS(NtMetrics, 1, 0, &wa);
        if (px + ww > wa.right) px = wa.right - ww;
        if (py + wh > wa.bottom) py = wa.bottom - wh;
        if (px < wa.left) px = wa.left;
        if (py < wa.top) py = wa.top;
    }
    HWND dlg = CreateWindowExW(exstyle, cls && !IS_INTRES(cls) ? cls : (const wchar *)L"#32770", title,
                               (style & ~WS_VISIBLE) | (child ? 0 : WS_CLIPSIBLINGS), px, py, ww, wh,
                               child ? owner : top_owner, NULL, inst, NULL);
    if (!dlg) return NULL;
    setl(dlg, DWLP_DLGPROC, (LONG_PTR)proc);
    if (menu) {
        typedef HMENU (WINAPI *lm_fn)(HINSTANCE, const wchar *);
        lm_fn lm = (lm_fn)find_export(find_dll("user32.dll"), "LoadMenuW");
        typedef BOOL (WINAPI *sm_fn)(HWND, HMENU);
        sm_fn sm = (sm_fn)find_export(find_dll("user32.dll"), "SetMenu");
        HMENU hm = lm ? lm(inst, menu) : NULL;
        if (hm && sm) sm(dlg, hm);
    }
    int slot = dlg_slot(dlg, 1);
    if (slot >= 0) dlgs[slot].modal = modal;

    /* the controls */
    for (int i = 0; i < n; i++) {
        p = align4(p);
        DWORD cst, cex;
        int ix, iy, icx, icy;
        u32 id;
        if (ex) {
            cex = *(const u32 *)(p + 2); cst = *(const u32 *)(p + 4);
            ix = (s16)p[6]; iy = (s16)p[7]; icx = (s16)p[8]; icy = (s16)p[9]; id = *(const u32 *)(p + 10);
            p += 12;
        } else {
            cst = *(const u32 *)p; cex = *(const u32 *)(p + 2);
            ix = (s16)p[4]; iy = (s16)p[5]; icx = (s16)p[6]; icy = (s16)p[7]; id = p[8];
            p += 9;
        }
        const wchar *ccls, *ctext;
        p = sz_or_ord(p, &ccls);
        p = sz_or_ord(p, &ctext);
        u16 extra = *p++;
        const void *cdata = extra ? (const void *)p : NULL;
        p = (const u16 *)((const u8 *)p + extra);
        int ph;
        const wchar *cname = ctl_class(ccls, &ph);
        DWORD st = (cst | WS_CHILD) & ~(DWORD)0;
        const wchar *txt = IS_INTRES(ctext) ? NULL : ctext;
        if (ph) { st = WS_CHILD | (cst & WS_VISIBLE) | 0x12; txt = NULL; }     /* SS_ETCHEDFRAME placeholder */
        HWND c = CreateWindowExW(cex, cname, txt, st, dux(ix), duy(iy), dux(icx), duy(icy), dlg, (HMENU)(ULONG_PTR)id, inst, (void *)cdata);
        if (!c && !ph) c = CreateWindowExW(cex, (const wchar *)L"STATIC", NULL, WS_CHILD | (cst & WS_VISIBLE) | 0x12,
                                           dux(ix), duy(iy), dux(icx), duy(icy), dlg, (HMENU)(ULONG_PTR)id, inst, NULL);
        if (c && ctext && IS_INTRES(ctext) && !wicmp(cname, (const wchar *)L"STATIC")) {   /* SS_ICON / SS_BITMAP from a resource */
            int type = cst & 0x1F;
            if (type == 3) {
                typedef HICON (WINAPI *li_fn)(HINSTANCE, const wchar *);
                li_fn li = (li_fn)find_export(find_dll("user32.dll"), "LoadIconW");
                HICON ic = li ? li(inst, ctext) : NULL;
                if (ic) send_msg(c, STM_SETICON, (WPARAM)ic, 0);
            } else if (type == 0xE) {
                typedef HBITMAP (WINAPI *lb_fn)(HINSTANCE, const wchar *);
                lb_fn lb = (lb_fn)find_export(find_dll("user32.dll"), "LoadBitmapW");
                HBITMAP bm = lb ? lb(inst, ctext) : NULL;
                if (bm) send_msg(c, STM_SETIMAGE, 0, (LPARAM)bm);
            }
        }
    }

    HWND focus = first_tab(dlg);
    INT_PTR ir = proc ? proc(dlg, WM_INITDIALOG, (WPARAM)focus, param) : TRUE;
    if (!IsWindow(dlg)) return NULL;
    *focus_out = ir ? focus : NULL;
    char ta[96];
    w2a(title ? title : (const wchar *)L"", ta, sizeof ta);
    gui_log("[gui] dialog \"%s\" created: %d controls, %d x %d dialog units = %d x %d pixels\n", ta, n, cx, cy, dux(cx), duy(cy));
    return dlg;
}

static HWND WINAPI CreateDialogIndirectParamW(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC proc, LPARAM param)
{
    HWND focus = NULL;
    HWND d = create_dialog(inst, tmpl, owner, proc, param, 0, &focus);
    if (!d) return NULL;
    const u16 *p = tmpl;
    DWORD style = (p[0] == 1 && p[1] == 0xFFFF) ? *(const u32 *)(p + 6) : *(const u32 *)p;
    if (style & WS_VISIBLE) { ShowWindow(d, SW_SHOWNORMAL); if (focus) SetFocus(focus); }
    return d;
}
static HWND WINAPI CreateDialogIndirectParamA(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC proc, LPARAM param)
{
    return CreateDialogIndirectParamW(inst, tmpl, owner, proc, param);
}
static const void *find_template(HINSTANCE inst, const wchar *name)
{
    u32 size;
    const void *t = rsrc_find(inst, (const wchar *)5, name, 0, &size);          /* RT_DIALOG */
    if (!t) set_err(1814);                                                       /* ERROR_RESOURCE_NAME_NOT_FOUND */
    return t;
}
static HWND WINAPI CreateDialogParamW(HINSTANCE inst, const wchar *name, HWND owner, DLGPROC proc, LPARAM param)
{
    const void *t = find_template(inst, name);
    return t ? CreateDialogIndirectParamW(inst, t, owner, proc, param) : NULL;
}
static HWND WINAPI CreateDialogParamA(HINSTANCE inst, const char *name, HWND owner, DLGPROC proc, LPARAM param)
{
    if (IS_INTRES(name)) return CreateDialogParamW(inst, (const wchar *)name, owner, proc, param);
    wchar *w = a2w_dup(name);
    HWND r = CreateDialogParamW(inst, w, owner, proc, param);
    proc_free(w);
    return r;
}

typedef BOOL (WINAPI *idm_fn)(HWND, MSG *);
static INT_PTR WINAPI DialogBoxIndirectParamW(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC proc, LPARAM param)
{
    proc_flush_stdout();
    HWND focus = NULL;
    HWND top_owner = owner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, owner) : NULL;
    HWND d = create_dialog(inst, tmpl, owner, proc, param, 1, &focus);
    if (!d) return -1;
    int slot = dlg_slot(d, 1);
    int owner_enabled = top_owner && SYS(NtQuery, Q_ISENABLED, top_owner);
    if (owner_enabled) EnableWindow(top_owner, FALSE);
    if (slot >= 0 && !dlgs[slot].ended) {
        ShowWindow(d, SW_SHOWNORMAL);
        if (focus) SetFocus(focus);
    }
    static idm_fn idm;
    if (!idm) idm = (idm_fn)find_export(find_dll("user32.dll"), "IsDialogMessageW");
    int quit = 0;
    WPARAM quit_code = 0;
    while (slot >= 0 && !dlgs[slot].ended && IsWindow(d)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { quit = 1; quit_code = m.wParam; break; }
        if (!idm || !idm(d, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    INT_PTR res = slot >= 0 && dlgs[slot].ended ? dlgs[slot].result : -1;
    if (slot >= 0) dlgs[slot].h = NULL;
    if (owner_enabled && IsWindow(top_owner)) EnableWindow(top_owner, TRUE);
    if (IsWindow(d)) DestroyWindow(d);
    if (top_owner && IsWindow(top_owner)) { SYS(NtFocus, FOC_SETACTIVE, top_owner); deliver_sent(); }
    if (quit) SYS(NtPostMessage, 0, WM_QUIT, quit_code, 0, 2);
    gui_log("[gui] dialog closed: result %lld\n", (long long)res);
    return res;
}
static INT_PTR WINAPI DialogBoxIndirectParamA(HINSTANCE inst, const void *tmpl, HWND owner, DLGPROC proc, LPARAM param)
{
    return DialogBoxIndirectParamW(inst, tmpl, owner, proc, param);
}
static INT_PTR WINAPI DialogBoxParamW(HINSTANCE inst, const wchar *name, HWND owner, DLGPROC proc, LPARAM param)
{
    const void *t = find_template(inst, name);
    return t ? DialogBoxIndirectParamW(inst, t, owner, proc, param) : -1;
}
static INT_PTR WINAPI DialogBoxParamA(HINSTANCE inst, const char *name, HWND owner, DLGPROC proc, LPARAM param)
{
    if (IS_INTRES(name)) return DialogBoxParamW(inst, (const wchar *)name, owner, proc, param);
    wchar *w = a2w_dup(name);
    INT_PTR r = DialogBoxParamW(inst, w, owner, proc, param);
    proc_free(w);
    return r;
}
static BOOL WINAPI EndDialog(HWND h, INT_PTR result)
{
    int s = dlg_slot(h, 0);
    if (s < 0 || !dlgs[s].modal) { if (IsWindow(h)) { ShowWindow(h, SW_HIDE); return TRUE; } return FALSE; }
    dlgs[s].ended = 1;
    dlgs[s].result = result;
    ShowWindow(h, SW_HIDE);
    return TRUE;
}

#define E(n) { #n, (void *)n }
static const export_t dialog_exports[] = {
    E(CreateDialogIndirectParamA), E(CreateDialogIndirectParamW), E(CreateDialogParamA), E(CreateDialogParamW),
    E(DefDlgProcA), E(DefDlgProcW), E(DialogBoxIndirectParamA), E(DialogBoxIndirectParamW), E(DialogBoxParamA),
    E(DialogBoxParamW), E(EndDialog), E(GetDialogBaseUnits), E(GetNextDlgGroupItem), E(GetNextDlgTabItem), E(MapDialogRect),
    { NULL, NULL }
};
USER_DLL(user32_dialog, "user32.dll", dialog_exports);
