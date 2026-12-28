/*
 * taskdialog.c - TaskDialog and TaskDialogIndirect (comctl32 v6), styled like
 * our MessageBox (gui/user/controls.c): a white body with the icon, the main
 * instruction (larger, in the theme's dark accent) and the content, then a
 * footer band with the verification check box and the buttons. Supported:
 * common buttons (OK, Yes, No, Cancel, Retry, Close), custom buttons (also
 * TDF_USE_COMMAND_LINKS, drawn as wide buttons), radio buttons, the
 * verification check box, the footer text, the standard icons, string
 * resources (MAKEINTRESOURCE) for every text, the callback (TDN_CREATED,
 * TDN_BUTTON_CLICKED - returning S_FALSE keeps the dialog open -,
 * TDN_RADIO_BUTTON_CLICKED, TDN_VERIFICATION_CLICKED, TDN_DESTROYED) and
 * TDM_CLICK_BUTTON / TDM_ENABLE_BUTTON. Not yet: progress bar, expanded
 * information, hyperlinks, timers.
 */
#include "cc.h"

#define TDF_ALLOW_DIALOG_CANCELLATION 0x8
#define TDF_USE_COMMAND_LINKS 0x10
#define TDF_USE_COMMAND_LINKS_NO_ICON 0x20
#define TDF_VERIFICATION_FLAG_CHECKED 0x100
#define TDF_NO_DEFAULT_RADIO_BUTTON 0x4000
#define TDCBF_OK 1
#define TDCBF_YES 2
#define TDCBF_NO 4
#define TDCBF_CANCEL 8
#define TDCBF_RETRY 0x10
#define TDCBF_CLOSE 0x20
#define TDN_CREATED 0
#define TDN_BUTTON_CLICKED 2
#define TDN_RADIO_BUTTON_CLICKED 6
#define TDN_DIALOG_CONSTRUCTED 7
#define TDN_VERIFICATION_CLICKED 8
#define TDN_DESTROYED 5
#define TDM_CLICK_BUTTON (0x400 + 102)
#define TDM_ENABLE_BUTTON (0x400 + 111)
#define TDM_CLICK_RADIO_BUTTON (0x400 + 110)
#define TDM_CLICK_VERIFICATION (0x400 + 113)
#define TDM_SET_ELEMENT_TEXT (0x400 + 108)
#define ID_VERIFY 0x7F00
#define ID_RADIO0 0x7E00
typedef long HRESULT_;
typedef HRESULT_ (WINAPI *TDCALLBACK)(HWND, UINT, WPARAM, LPARAM, LONG_PTR);

/* TASKDIALOGCONFIG and TASKDIALOG_BUTTON are packed (pshpack1) */
typedef struct __attribute__((packed)) { int id; const void *text; } TDBUTTON;
typedef struct __attribute__((packed)) {
    UINT cb; HWND owner; HINSTANCE inst; DWORD flags, common; const void *title, *icon, *main, *content; UINT ncb; const TDBUTTON *cbtn; int defbtn;
    UINT nrb; const TDBUTTON *rbtn; int defradio; const void *vtext, *expanded, *open_text, *closed_text, *footer_icon, *footer; TDCALLBACK cb_; LONG_PTR cbdata; UINT width;
} TDCONFIG;
_Static_assert(sizeof(TDCONFIG) == ON64(160, 96), "TASKDIALOGCONFIG");

typedef struct {
    int result, radio, verify, done;
    TDCALLBACK cb; LONG_PTR cbdata;
    wchar *main, *content, *footer;
    int icon;
    RECT main_r, content_r, footer_r;
    int body_h, cw;
    HWND buttons[16]; int ids[16], nb;
    HWND radios[16]; int rids[16], nr;
    HWND verify_box;
    int allow_cancel;
    HFONT bold;                                   /* the main instruction */
} td_t;
typedef HFONT (WINAPI *cf_fn)(int, int, int, int, int, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, const wchar *);
typedef BOOL (WINAPI *del_fn)(HGDIOBJ);

static wchar *td_str(HINSTANCE inst, const void *p)
{
    if (!p) return NULL;
    if (IS_INTRES(p)) { wchar b[512]; b[0] = 0; rsrc_load_string(inst, (u32)(ULONG_PTR)p, b, 512); return cc_wdup(b); }
    return cc_wdup((const wchar *)p);
}

static int td_notify(HWND h, td_t *t, UINT n, WPARAM wp, LPARAM lp)
{
    return t->cb ? (int)t->cb(h, n, wp, lp, t->cbdata) : 0;
}
static void td_click(HWND h, td_t *t, int id)
{
    if (td_notify(h, t, TDN_BUTTON_CLICKED, (WPARAM)id, 0) == 1) return;      /* S_FALSE: stay open */
    t->result = id;
    t->done = 1;
}

static LRESULT WINAPI TaskDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    td_t *t = (td_t *)SYS(NtGetLong, h, KA((s64)-21), 8);
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        if (t && dc) {
            pd_fill(dc, 0, 0, rc.right, t->body_h, 0xFFFFFF);
            pd_fill(dc, 0, t->body_h, rc.right, rc.bottom, TH_FACE);
            pd_fill(dc, 0, t->body_h, rc.right, t->body_h + 1, 0xE6DED6);
            if (t->icon >= 0) pd_icon(dc, 24, 24, 32, t->icon, NULL);
            SetBkMode(dc, 1);
            if (t->main) {
                HGDIOBJ old = t->bold ? SelectObject(dc, t->bold) : NULL;
                SetTextColor(dc, px2cref(0x6B3A12));
                RECT r = t->main_r;
                DrawTextW(dc, t->main, -1, &r, 0x10 | 0x800);
                if (old) SelectObject(dc, old);
            }
            SetTextColor(dc, px2cref(TH_CTRL_TEXT));
            if (t->content) { RECT r = t->content_r; DrawTextW(dc, t->content, -1, &r, 0x10 | 0x800); }
            if (t->footer) { SetTextColor(dc, px2cref(0x6B5D52)); RECT r = t->footer_r; DrawTextW(dc, t->footer, -1, &r, 0x10 | 0x800); }
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND: {
        if (!t) return 0;
        int id = (int)(wp & 0xFFFF);
        if (id == ID_VERIFY) { t->verify = (int)send_msg(t->verify_box, 0xF0, 0, 0); td_notify(h, t, TDN_VERIFICATION_CLICKED, (WPARAM)t->verify, 0); return 0; }
        for (int i = 0; i < t->nr; i++) if (id == ID_RADIO0 + i) { t->radio = t->rids[i]; td_notify(h, t, TDN_RADIO_BUTTON_CLICKED, (WPARAM)t->radio, 0); return 0; }
        if (id == 2 && !t->allow_cancel) { int has = 0; for (int i = 0; i < t->nb; i++) if (t->ids[i] == 2) has = 1; if (!has) return 0; }
        td_click(h, t, id);
        return 0;
    }
    case WM_CLOSE: if (t && t->allow_cancel) td_click(h, t, 2); return 0;
    case TDM_CLICK_BUTTON: if (t) td_click(h, t, (int)wp); return 0;
    case TDM_ENABLE_BUTTON: if (t) for (int i = 0; i < t->nb; i++) if (t->ids[i] == (int)wp) EnableWindow(t->buttons[i], lp != 0); return 0;
    case TDM_CLICK_RADIO_BUTTON: if (t) for (int i = 0; i < t->nr; i++) if (t->rids[i] == (int)wp) { send_msg(t->radios[i], 0xF5, 0, 0); } return 0;
    case TDM_CLICK_VERIFICATION: if (t && t->verify_box) { send_msg(t->verify_box, 0xF1, wp != 0, 0); t->verify = wp != 0; } return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static int text_height(HDC dc, const wchar *s, int w, RECT *out)
{
    RECT r = { 0, 0, w, 0 };
    if (!s) { *out = r; return 0; }
    DrawTextW(dc, s, -1, &r, 0x10 | 0x400 | 0x800);
    *out = r;
    return r.bottom;
}

int WINAPI TaskDialogIndirect(const void *cfg, int *button, int *radio_out, BOOL *verify_out)
{
    const TDCONFIG *c = cfg;
    if (!c || c->cb < sizeof *c) return (int)0x80070057;
    proc_flush_stdout();
    ctl_register_classes();
    static int reg;
    if (!reg) { reg = 1; cc_register((const wchar *)L"PortalsTaskDialog", TaskDlgProc, 0, 32512); }
    HWND owner = (HWND)c->owner;
    HINSTANCE inst = (HINSTANCE)c->inst;
    DWORD flags = c->flags, common = c->common;
    td_t t;
    memset(&t, 0, sizeof t);
    wchar *title = td_str(inst, c->title);
    const void *icon = c->icon;
    t.main = td_str(inst, c->main);
    t.content = td_str(inst, c->content);
    UINT ncb = c->ncb;
    const TDBUTTON *cbtn = c->cbtn;
    int defbtn = (int)c->defbtn;
    UINT nrb = c->nrb;
    const TDBUTTON *rbtn = c->rbtn;
    int defradio = (int)c->defradio;
    wchar *vtext = td_str(inst, c->vtext);
    t.footer = td_str(inst, c->footer);
    t.cb = (TDCALLBACK)c->cb_; t.cbdata = (LONG_PTR)c->cbdata;
    t.allow_cancel = (flags & TDF_ALLOW_DIALOG_CANCELLATION) || (common & TDCBF_CANCEL);
    long ic = (long)(LONG_PTR)icon;
    t.icon = !icon ? -1 : ic == -1 ? ICON_WARN : ic == -2 ? ICON_ERROR : ic == -3 ? ICON_INFO : ic == -4 ? ICON_QUESTION :
             (ic == 32513 ? ICON_ERROR : ic == 32514 ? ICON_QUESTION : ic == 32515 ? ICON_WARN : ic == 32516 ? ICON_INFO : ICON_APP);
    int links = (flags & (TDF_USE_COMMAND_LINKS | TDF_USE_COMMAND_LINKS_NO_ICON)) != 0;

    /* buttons: custom first, then the common ones (Windows' order) */
    wchar *labels[16];
    int nb = 0;
    for (UINT i = 0; i < ncb && nb < 16 && cbtn; i++) { t.ids[nb] = cbtn[i].id; labels[nb] = td_str(inst, cbtn[i].text); nb++; }
    int ncustom = nb;
    static const struct { DWORD f; int id; const char *name; } cm[] = {
        { TDCBF_OK, 1, "OK" }, { TDCBF_YES, 6, "Yes" }, { TDCBF_NO, 7, "No" }, { TDCBF_RETRY, 4, "Retry" }, { TDCBF_CANCEL, 2, "Cancel" }, { TDCBF_CLOSE, 8, "Close" },
    };
    for (int i = 0; i < 6 && nb < 16; i++) if (common & cm[i].f) { t.ids[nb] = cm[i].id; labels[nb] = a2w_dup(cm[i].name); nb++; }
    if (!nb) { t.ids[0] = 1; labels[0] = a2w_dup("OK"); nb = 1; }
    t.nb = nb;
    if (!defbtn) defbtn = t.ids[0];

    /* layout */
    HDC sdc = GetDC(NULL);
    int tx = t.icon >= 0 ? 72 : 24, tw = 420;
    RECT mr, cr, fr;
    cf_fn cfn = (cf_fn)gdi_fn("CreateFontW");
    t.bold = cfn ? cfn(-16, 0, 0, 0, 700, 0, 0, 0, 0, 0, 0, 0, 0, (const wchar *)L"Segoe UI") : NULL;
    HGDIOBJ oldf = t.bold ? SelectObject(sdc, t.bold) : NULL;
    int mh = text_height(sdc, t.main, tw, &mr) * (t.main ? 1 : 0);
    if (oldf) SelectObject(sdc, oldf);
    int ch = text_height(sdc, t.content, tw, &cr);
    ReleaseDC(NULL, sdc);
    int y = 24;
    t.main_r.left = tx; t.main_r.top = y; t.main_r.right = tx + tw + 30; t.main_r.bottom = y + mh;
    if (t.main) y += mh + 10;
    t.content_r.left = tx; t.content_r.top = y; t.content_r.right = tx + tw + 8; t.content_r.bottom = y + ch + 4;
    if (t.content) y += ch + 12;
    int link_y = y;
    if (links) y += ncustom * 52 + 8;
    int radio_y = y;
    y += (int)nrb * 28 + (nrb ? 8 : 0);
    if (y < (t.icon >= 0 ? 80 : 40)) y = t.icon >= 0 ? 80 : 40;
    t.body_h = y + 12;
    int cw = tx + tw + 36;
    int row_buttons = links ? nb - ncustom : nb;
    if (cw < row_buttons * 108 + 48 + (vtext ? 180 : 0)) cw = row_buttons * 108 + 48 + (vtext ? 180 : 0);
    int foot = 64;
    int fth = 0;
    if (t.footer) { HDC d2 = GetDC(NULL); fth = text_height(d2, t.footer, cw - 48, &fr); ReleaseDC(NULL, d2); }
    int chh = t.body_h + foot + (t.footer ? fth + 16 : 0);
    if (t.footer) { t.footer_r.left = 24; t.footer_r.top = t.body_h + foot; t.footer_r.right = cw - 24; t.footer_r.bottom = chh; }
    t.cw = cw;
    int l, tp, r, b;
    nc_metrics(WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, &l, &tp, &r, &b);
    int ww = cw + l + r, wh = chh + tp + b;
    HWND ow = owner ? (HWND)SYS(NtQuery, Q_GETANCESTOR, owner) : NULL;
    RECT orc, wa;
    SYS(NtMetrics, 1, 0, &wa);
    int wx, wy;
    wx = (wa.right - ww) / 2; wy = (wa.bottom - wh) / 2;
    if (ow && SYS(NtQuery, Q_ISVISIBLE, ow) && SYS(NtGetRect, ow, 1, &orc)) {     /* over the owner if it fits there */
        int ox = orc.left + (orc.right - orc.left - ww) / 2, oy = orc.top + (orc.bottom - orc.top - wh) / 2;
        if (ox >= wa.left && oy >= wa.top && ox + ww <= wa.right && oy + wh <= wa.bottom) { wx = ox; wy = oy; }
    }
    if (wx < 0) wx = 0;
    if (wy < 0) wy = 0;
    HWND dlg = CreateWindowExW(0, (const wchar *)L"PortalsTaskDialog", title ? title : (const wchar *)L"", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                               wx, wy, ww, wh, ow, NULL, inst, NULL);
    if (!dlg) return (int)0x80004005;
    SYS(NtSetLong, dlg, KA((s64)-21), &t, 8, 1);
    HWND first = NULL;
    int bx = cw - 24 - row_buttons * 108 + 8, li = 0;
    for (int i = 0; i < nb; i++) {
        int def = t.ids[i] == defbtn;
        if (links && i < ncustom) {
            t.buttons[i] = CreateWindowExW(0, (const wchar *)L"BUTTON", labels[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? 1 : 0),
                                           tx, link_y + li * 52, tw, 44, dlg, (HMENU)(ULONG_PTR)t.ids[i], NULL, NULL);
            li++;
        } else {
            t.buttons[i] = CreateWindowExW(0, (const wchar *)L"BUTTON", labels[i], WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? 1 : 0),
                                           bx, t.body_h + 16, 100, 32, dlg, (HMENU)(ULONG_PTR)t.ids[i], NULL, NULL);
            bx += 108;
        }
        if (def) first = t.buttons[i];
    }
    for (UINT i = 0; i < nrb && i < 16 && rbtn; i++) {
        wchar *lbl = td_str(inst, rbtn[i].text);
        t.rids[i] = rbtn[i].id;
        t.radios[i] = CreateWindowExW(0, (const wchar *)L"BUTTON", lbl, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 9 /* BS_AUTORADIOBUTTON */,
                                      tx, radio_y + (int)i * 28, tw, 24, dlg, (HMENU)(ULONG_PTR)(ID_RADIO0 + i), NULL, NULL);
        proc_free(lbl);
        t.nr++;
    }
    if (t.nr) {
        int pick = 0;
        for (int i = 0; i < t.nr; i++) if (t.rids[i] == defradio) pick = i;
        if (!(flags & TDF_NO_DEFAULT_RADIO_BUTTON)) { send_msg(t.radios[pick], 0xF1, 1, 0); t.radio = t.rids[pick]; }
    }
    if (vtext) {
        t.verify_box = CreateWindowExW(0, (const wchar *)L"BUTTON", vtext, WS_CHILD | WS_VISIBLE | WS_TABSTOP | 3 /* BS_AUTOCHECKBOX */,
                                       24, t.body_h + 20, 200, 24, dlg, (HMENU)ID_VERIFY, NULL, NULL);
        if (flags & TDF_VERIFICATION_FLAG_CHECKED) { send_msg(t.verify_box, 0xF1, 1, 0); t.verify = 1; }
    }
    int owner_was_enabled = 0;
    if (ow && SYS(NtQuery, Q_ISENABLED, ow)) { EnableWindow(ow, FALSE); owner_was_enabled = 1; }
    td_notify(dlg, &t, TDN_DIALOG_CONSTRUCTED, 0, 0);
    ShowWindow(dlg, SW_SHOW);
    if (first) SetFocus(first);
    td_notify(dlg, &t, TDN_CREATED, 0, 0);
    char ta[160];
    w2a(t.main ? t.main : t.content ? t.content : (const wchar *)L"", ta, sizeof ta);
    gui_log("[gui] TaskDialog open: %s (%d buttons, %d radio buttons)\n", ta, nb, t.nr);

    int quit = 0, quit_code = 0;
    while (!t.done && IsWindow(dlg)) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { quit = 1; quit_code = (int)m.wParam; break; }
        if (m.message == WM_KEYDOWN && (m.hwnd == dlg || SYS(NtQuery, Q_ISCHILD, dlg, m.hwnd))) {
            if (m.wParam == VK_ESCAPE) { if (t.allow_cancel) td_click(dlg, &t, 2); continue; }
            if (m.wParam == VK_RETURN) {
                HWND f = GetFocus();
                int id = defbtn, is_btn = 0;
                for (int i = 0; i < nb; i++) if (t.buttons[i] == f) { id = t.ids[i]; is_btn = 1; }
                if (!is_btn && f && (f == t.verify_box)) { send_msg(f, 0xF5, 0, 0); continue; }
                td_click(dlg, &t, id);
                continue;
            }
            if (m.wParam == VK_TAB) {
                HWND all[40]; int k = 0, cur = 0;
                for (int i = 0; i < t.nr; i++) all[k++] = t.radios[i];
                if (t.verify_box) all[k++] = t.verify_box;
                for (int i = 0; i < nb; i++) all[k++] = t.buttons[i];
                HWND f = GetFocus();
                for (int i = 0; i < k; i++) if (all[i] == f) cur = i;
                int back = (SYS(NtKeyState, 0, VK_SHIFT) & 0x8000) != 0;
                SetFocus(all[(cur + (back ? k - 1 : 1)) % k]);
                continue;
            }
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    td_notify(dlg, &t, TDN_DESTROYED, 0, 0);
    if (owner_was_enabled && IsWindow(ow)) EnableWindow(ow, TRUE);
    if (IsWindow(dlg)) { SYS(NtSetLong, dlg, KA((s64)-21), 0, 8, 1); DestroyWindow(dlg); }
    if (ow && IsWindow(ow)) { SYS(NtFocus, FOC_SETACTIVE, ow); deliver_sent(); }
    if (quit) SYS(NtPostMessage, 0, WM_QUIT, KA((s64)quit_code), 0, 2);
    int res = t.done ? t.result : (t.allow_cancel ? 2 : t.ids[0]);
    gui_log("[gui] TaskDialog closed: button %d radio %d verification %d\n", res, t.radio, t.verify);
    if (button) *button = res;
    if (radio_out) *radio_out = t.radio;
    if (verify_out) *verify_out = t.verify;
    for (int i = 0; i < nb; i++) proc_free(labels[i]);
    if (t.bold) { del_fn d = (del_fn)gdi_fn("DeleteObject"); if (d) d(t.bold); }
    proc_free(title); proc_free(t.main); proc_free(t.content); proc_free(t.footer); proc_free(vtext);
    return 0;
}

int WINAPI TaskDialog(HWND owner, HINSTANCE inst, const wchar *title, const wchar *main, const wchar *content, DWORD buttons, const wchar *icon, int *button)
{
    u8 c[160];
    memset(c, 0, sizeof c);
    u32 size = 160;
    memcpy(c, &size, 4);
    memcpy(c + 4, &owner, 8); memcpy(c + 12, &inst, 8);
    memcpy(c + 24, &buttons, 4);
    memcpy(c + 28, &title, 8); memcpy(c + 36, &icon, 8); memcpy(c + 44, &main, 8); memcpy(c + 52, &content, 8);
    return TaskDialogIndirect(c, button, NULL, NULL);
}
