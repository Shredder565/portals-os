/* gclip.c - GUI test: the system clipboard between two processes.
 * The first instance is "A" (its EDIT holds non-ASCII text), the second
 * one "B" (empty EDIT), found with FindWindow. Keys (caught in the message
 * loop, whichever control has the focus):
 *   F2  read everything: the formats (EnumClipboardFormats), CF_UNICODETEXT,
 *       CF_TEXT and CF_OEMTEXT (synthesized: UTF-8 on Portals), CF_LOCALE,
 *       the registered format, CF_DIB / CF_BITMAP
 *   F3  set CF_TEXT (UTF-8), "Portals.Test" and a CF_BITMAP
 *   F5  delayed rendering: SetClipboardData(CF_UNICODETEXT / Portals.Test, NULL)
 *   F6  A: OleSetClipboard(our IDataObject); B: OleGetClipboard + EnumFormatEtc + GetData
 *   F7  OleIsCurrentClipboard, OleFlushClipboard
 * Reports over stdout ("GUITEST clip A|B ...").
 */
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>

static char role;
static HWND win, edit;
static UINT cf_test;
static const wchar_t *TEXT_A = L"Gr\u00fc\u00dfe \u2713 \u65e5\u672c \U0001D670";

#define say(...) do { printf("GUITEST clip %c ", role); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static char *u8(const wchar_t *w) { static char b[4][512]; static int k; k = (k + 1) & 3; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 512, NULL, NULL); return b[k]; }
static const char *fname(UINT f)
{
    static char b[64];
    switch (f) {
    case CF_TEXT: return "CF_TEXT"; case CF_BITMAP: return "CF_BITMAP"; case CF_OEMTEXT: return "CF_OEMTEXT"; case CF_DIB: return "CF_DIB";
    case CF_UNICODETEXT: return "CF_UNICODETEXT"; case CF_HDROP: return "CF_HDROP"; case CF_LOCALE: return "CF_LOCALE"; case CF_DIBV5: return "CF_DIBV5";
    }
    if (!GetClipboardFormatNameA(f, b, sizeof b)) sprintf(b, "#%u", f);
    return b;
}
static HGLOBAL gdup(const void *p, size_t n) { HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n); memcpy(GlobalLock(h), p, n); GlobalUnlock(h); return h; }

static void read_all(void)
{
    if (!OpenClipboard(win)) { say("open failed %lu", GetLastError()); return; }
    char list[512] = "";
    for (UINT f = EnumClipboardFormats(0); f; f = EnumClipboardFormats(f)) { if (list[0]) strcat(list, ","); strcat(list, fname(f)); }
    say("formats %s seq=%lu count=%d owner_set=%d", list, GetClipboardSequenceNumber(), CountClipboardFormats(), GetClipboardOwner() != NULL);
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    wchar_t uni[256] = L"";
    if (h) { lstrcpynW(uni, GlobalLock(h), 256); GlobalUnlock(h); }
    char ansi[512] = "", oem[512] = "";
    if ((h = GetClipboardData(CF_TEXT))) { lstrcpynA(ansi, GlobalLock(h), 512); GlobalUnlock(h); }
    if ((h = GetClipboardData(CF_OEMTEXT))) { lstrcpynA(oem, GlobalLock(h), 512); GlobalUnlock(h); }
    DWORD lcid = 0;
    if ((h = GetClipboardData(CF_LOCALE))) { lcid = *(DWORD *)GlobalLock(h); GlobalUnlock(h); }
    char hex[64] = "";
    for (int i = 0; ansi[i] && i < 8; i++) sprintf(hex + strlen(hex), "%02x", (unsigned char)ansi[i]);
    say("unicode=[%s] text=[%s] oem=[%s] text_hex=%s acp=%u locale=%04lx text_matches_unicode=%d", u8(uni), ansi, oem, hex, GetACP(), lcid,
        strcmp(ansi, u8(uni)) == 0 && strcmp(oem, ansi) == 0);
    if ((h = GetClipboardData(cf_test))) { say("Portals.Test=[%s] size=%lu", (char *)GlobalLock(h), (unsigned long)GlobalSize(h)); GlobalUnlock(h); }
    if ((h = GetClipboardData(CF_DIB))) {
        BITMAPINFOHEADER *bh = GlobalLock(h);
        DWORD *px = (DWORD *)(bh + 1);
        say("CF_DIB %ldx%ld bpp=%d first_pixel=%06lx", bh->biWidth, bh->biHeight, bh->biBitCount, px[(bh->biHeight - 1) * bh->biWidth] & 0xFFFFFF);
        GlobalUnlock(h);
        HBITMAP b = GetClipboardData(CF_BITMAP);
        BITMAP bm = { 0 };
        if (b) GetObjectW(b, sizeof bm, &bm);
        HDC dc = CreateCompatibleDC(NULL);
        HGDIOBJ o = SelectObject(dc, b);
        COLORREF c = GetPixel(dc, 0, 0);
        SelectObject(dc, o); DeleteDC(dc);
        say("CF_BITMAP %ldx%ld pixel0=%06lx", bm.bmWidth, bm.bmHeight, (unsigned long)c);
    }
    CloseClipboard();
}

static void set_text_bitmap(void)
{
    if (!OpenClipboard(win)) return;
    EmptyClipboard();
    const char *utf8 = "B says Gr\xc3\xbc\xc3\x9f" "e \xe2\x9c\x93 \xe6\x97\xa5\xe6\x9c\xac";
    SetClipboardData(CF_TEXT, gdup(utf8, strlen(utf8) + 1));
    SetClipboardData(cf_test, gdup("private bytes", 14));
    HDC sdc = GetDC(NULL), dc = CreateCompatibleDC(sdc);
    HBITMAP b = CreateCompatibleBitmap(sdc, 16, 8);
    HGDIOBJ o = SelectObject(dc, b);
    RECT r = { 0, 0, 16, 8 };
    HBRUSH br = CreateSolidBrush(RGB(0xE8, 0x73, 0x1A));
    FillRect(dc, &r, br);
    DeleteObject(br);
    SelectObject(dc, o); DeleteDC(dc); ReleaseDC(NULL, sdc);
    SetClipboardData(CF_BITMAP, b);
    CloseClipboard();
    say("set CF_TEXT, Portals.Test, CF_BITMAP seq=%lu", GetClipboardSequenceNumber());
}

/* ---- a small IDataObject for OleSetClipboard ---- */
typedef struct { IDataObject i; LONG refs; } dobj;
static HRESULT STDMETHODCALLTYPE d_qi(IDataObject *t, REFIID iid, void **o)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDataObject)) { *o = t; IDataObject_AddRef(t); return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE d_addref(IDataObject *t) { return InterlockedIncrement(&((dobj *)t)->refs); }
static ULONG STDMETHODCALLTYPE d_release(IDataObject *t) { LONG r = InterlockedDecrement(&((dobj *)t)->refs); if (!r) HeapFree(GetProcessHeap(), 0, t); return r; }
static HRESULT STDMETHODCALLTYPE d_getdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
    (void)t;
    if (!(f->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
    if (f->cfFormat == CF_UNICODETEXT) { const wchar_t *s = L"OLE data from A \u2713"; m->hGlobal = gdup(s, (lstrlenW(s) + 1) * 2); }
    else if (f->cfFormat == cf_test) m->hGlobal = gdup("ole private", 12);
    else return DV_E_FORMATETC;
    m->tymed = TYMED_HGLOBAL; m->pUnkForRelease = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE d_getdatahere(IDataObject *t, FORMATETC *f, STGMEDIUM *m) { (void)t; (void)f; (void)m; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_query(IDataObject *t, FORMATETC *f) { (void)t; return (f->cfFormat == CF_UNICODETEXT || f->cfFormat == cf_test) ? S_OK : DV_E_FORMATETC; }
static HRESULT STDMETHODCALLTYPE d_canon(IDataObject *t, FORMATETC *a, FORMATETC *b) { (void)t; (void)a; b->ptd = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_setdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL r) { (void)t; (void)f; (void)m; (void)r; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_enum(IDataObject *t, DWORD dir, IEnumFORMATETC **o)
{
    (void)t;
    if (dir != DATADIR_GET) return E_NOTIMPL;
    FORMATETC f[2] = { { CF_UNICODETEXT, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL }, { (CLIPFORMAT)cf_test, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL } };
    return SHCreateStdEnumFmtEtc(2, f, o);
}
static HRESULT STDMETHODCALLTYPE d_dadvise(IDataObject *t, FORMATETC *f, DWORD a, IAdviseSink *s, DWORD *c) { (void)t; (void)f; (void)a; (void)s; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_dunadvise(IDataObject *t, DWORD c) { (void)t; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_enumdadvise(IDataObject *t, IEnumSTATDATA **e) { (void)t; (void)e; return OLE_E_ADVISENOTSUPPORTED; }
static IDataObjectVtbl dvt = { d_qi, d_addref, d_release, d_getdata, d_getdatahere, d_query, d_canon, d_setdata, d_enum, d_dadvise, d_dunadvise, d_enumdadvise };
static IDataObject *ole_obj;

static void ole_get(void)
{
    IDataObject *d = NULL;
    HRESULT hr = OleGetClipboard(&d);
    if (FAILED(hr) || !d) { say("OleGetClipboard hr=%08lx", hr); return; }
    IEnumFORMATETC *en = NULL;
    char list[256] = "";
    if (SUCCEEDED(IDataObject_EnumFormatEtc(d, DATADIR_GET, &en))) {
        FORMATETC f; ULONG got;
        while (IEnumFORMATETC_Next(en, 1, &f, &got) == S_OK) { if (list[0]) strcat(list, ","); strcat(list, fname(f.cfFormat)); }
        IEnumFORMATETC_Release(en);
    }
    FORMATETC f = { CF_UNICODETEXT, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM m = { 0 };
    char text[256] = "";
    if (SUCCEEDED(IDataObject_GetData(d, &f, &m))) { strcpy(text, u8(GlobalLock(m.hGlobal))); GlobalUnlock(m.hGlobal); ReleaseStgMedium(&m); }
    f.cfFormat = (CLIPFORMAT)cf_test;
    char priv[64] = "";
    if (SUCCEEDED(IDataObject_GetData(d, &f, &m))) { lstrcpynA(priv, GlobalLock(m.hGlobal), 64); GlobalUnlock(m.hGlobal); ReleaseStgMedium(&m); }
    say("OleGetClipboard formats %s text=[%s] private=[%s] querygetdata=%d", list, text, priv, IDataObject_QueryGetData(d, &f) == S_OK);
    IDataObject_Release(d);
}

static void key(UINT vk)
{
    switch (vk) {
    case VK_F2: read_all(); break;
    case VK_F3: set_text_bitmap(); break;
    case VK_F5:
        if (OpenClipboard(win)) {
            EmptyClipboard();
            SetClipboardData(CF_UNICODETEXT, NULL);
            SetClipboardData(cf_test, NULL);
            CloseClipboard();
            say("delayed formats set, owner=%d", GetClipboardOwner() == win);
        }
        break;
    case VK_F6:
        if (role == 'A') {
            dobj *d = HeapAlloc(GetProcessHeap(), 0, sizeof *d);
            d->i.lpVtbl = &dvt; d->refs = 1;
            ole_obj = &d->i;
            HRESULT hr = OleSetClipboard(ole_obj);
            say("OleSetClipboard hr=%08lx current=%d", hr, OleIsCurrentClipboard(ole_obj) == S_OK);
        } else ole_get();
        break;
    case VK_F7:
        say("OleIsCurrentClipboard=%d", ole_obj && OleIsCurrentClipboard(ole_obj) == S_OK);
        OleFlushClipboard();
        if (OpenClipboard(win)) { say("after flush unicode=%d", IsClipboardFormatAvailable(CF_UNICODETEXT)); CloseClipboard(); }
        break;
    }
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        HWND lbl = CreateWindowExW(0, L"STATIC", role == 'A' ? L"Copy from here:" : L"Paste here:", WS_CHILD | WS_VISIBLE, 16, 20, 110, 22, h, NULL, NULL, NULL);
        edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", role == 'A' ? TEXT_A : L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                               130, 14, 330, 30, h, (HMENU)100, NULL, NULL);
        (void)lbl;
        AddClipboardFormatListener(h);
        return 0;
    }
    case WM_CLIPBOARDUPDATE: say("update seq=%lu", GetClipboardSequenceNumber()); return 0;
    case WM_RENDERFORMAT: {
        if (wp == CF_UNICODETEXT) { const wchar_t *s = L"delayed text from A \u2713"; SetClipboardData(CF_UNICODETEXT, gdup(s, (lstrlenW(s) + 1) * 2)); }
        else if (wp == cf_test) SetClipboardData(cf_test, gdup("delayed private", 16));
        say("WM_RENDERFORMAT %s", fname((UINT)wp));
        return 0;
    }
    case WM_RENDERALLFORMATS: say("WM_RENDERALLFORMATS"); return 0;
    case WM_DESTROYCLIPBOARD: say("WM_DESTROYCLIPBOARD"); return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == 100 && HIWORD(wp) == EN_CHANGE) {
            wchar_t t[256];
            GetWindowTextW(edit, t, 256);
            say("edit=[%s] len=%d", u8(t), lstrlenW(t));
        }
        return 0;
    case WM_DESTROY:
        RemoveClipboardFormatListener(h);
        say("closed");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    role = FindWindowW(L"PortalsClipTest", NULL) ? 'B' : 'A';
    OleInitialize(NULL);
    cf_test = RegisterClipboardFormatW(L"Portals.Test");
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsClipTest";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
    win = CreateWindowExW(0, L"PortalsClipTest", role == 'A' ? L"Clipboard A" : L"Clipboard B", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                          role == 'A' ? 60 : 600, 120, 500, 120, NULL, NULL, inst, NULL);
    RECT r;
    GetWindowRect(edit, &r);
    say("ready edit at %ld,%ld format Portals.Test=%u same_as_message=%d", (r.left + r.right) / 2, (r.top + r.bottom) / 2, cf_test,
        RegisterWindowMessageW(L"Portals.Test") == cf_test);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) {
        if (m.message == WM_KEYDOWN && m.wParam >= VK_F2 && m.wParam <= VK_F9) { key((UINT)m.wParam); continue; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    OleUninitialize();
    return 0;
}
