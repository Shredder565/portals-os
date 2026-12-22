/* gdrags.c - GUI test: a drag source ("Files"): a list box of the programs in
 * C:\PORTALS\APPS; dragging an item calls DoDragDrop with our own
 * IDataObject (CF_HDROP with the file's path, CF_UNICODETEXT) and
 * IDropSource. The window also has a drop zone of its own (an IDropTarget
 * in the same process). Reports over stdout ("GUITEST drag ..."). */
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define say(...) do { printf("GUITEST drag " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static char *u8(const wchar_t *w) { static char b[4][600]; static int k; k = (k + 1) & 3; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 600, NULL, NULL); return b[k]; }
static HWND list, zone;
static WNDPROC list_orig;
static int pressed, px, py;
static wchar_t dragged[MAX_PATH];
static wchar_t zone_text[300] = L"Drop here\n(same process)";

static HGLOBAL hdrop_of(const wchar_t *path)
{
    size_t n = lstrlenW(path);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (n + 2) * 2);
    DROPFILES *df = GlobalLock(h);
    df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
    memcpy(df + 1, path, n * 2);
    GlobalUnlock(h);
    return h;
}

/* ---- IDataObject ---- */
typedef struct { IDataObject i; LONG refs; wchar_t path[MAX_PATH]; } dobj;
static HRESULT STDMETHODCALLTYPE d_qi(IDataObject *t, REFIID iid, void **o)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDataObject)) { *o = t; IDataObject_AddRef(t); return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE d_addref(IDataObject *t) { return InterlockedIncrement(&((dobj *)t)->refs); }
static ULONG STDMETHODCALLTYPE d_release(IDataObject *t) { LONG r = InterlockedDecrement(&((dobj *)t)->refs); if (!r) HeapFree(GetProcessHeap(), 0, t); return r; }
static HRESULT STDMETHODCALLTYPE d_getdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m)
{
    dobj *d = (dobj *)t;
    if (!(f->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
    if (f->cfFormat == CF_HDROP) m->hGlobal = hdrop_of(d->path);
    else if (f->cfFormat == CF_UNICODETEXT) {
        size_t n = (lstrlenW(d->path) + 1) * 2;
        m->hGlobal = GlobalAlloc(GMEM_MOVEABLE, n);
        memcpy(GlobalLock(m->hGlobal), d->path, n); GlobalUnlock(m->hGlobal);
    } else return DV_E_FORMATETC;
    m->tymed = TYMED_HGLOBAL; m->pUnkForRelease = NULL;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE d_getdatahere(IDataObject *t, FORMATETC *f, STGMEDIUM *m) { (void)t; (void)f; (void)m; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_query(IDataObject *t, FORMATETC *f) { (void)t; return (f->cfFormat == CF_HDROP || f->cfFormat == CF_UNICODETEXT) && (f->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC; }
static HRESULT STDMETHODCALLTYPE d_canon(IDataObject *t, FORMATETC *a, FORMATETC *b) { (void)t; (void)a; b->ptd = NULL; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_setdata(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL r) { (void)t; (void)f; (void)m; (void)r; return E_NOTIMPL; }
static HRESULT STDMETHODCALLTYPE d_enum(IDataObject *t, DWORD dir, IEnumFORMATETC **o)
{
    (void)t;
    if (dir != DATADIR_GET) return E_NOTIMPL;
    FORMATETC f[2] = { { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL }, { CF_UNICODETEXT, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL } };
    return SHCreateStdEnumFmtEtc(2, f, o);
}
static HRESULT STDMETHODCALLTYPE d_dadvise(IDataObject *t, FORMATETC *f, DWORD a, IAdviseSink *s, DWORD *c) { (void)t; (void)f; (void)a; (void)s; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_dunadvise(IDataObject *t, DWORD c) { (void)t; (void)c; return OLE_E_ADVISENOTSUPPORTED; }
static HRESULT STDMETHODCALLTYPE d_enumdadvise(IDataObject *t, IEnumSTATDATA **e) { (void)t; (void)e; return OLE_E_ADVISENOTSUPPORTED; }
static IDataObjectVtbl dvt = { d_qi, d_addref, d_release, d_getdata, d_getdatahere, d_query, d_canon, d_setdata, d_enum, d_dadvise, d_dunadvise, d_enumdadvise };

/* ---- IDropSource ---- */
static int feedback_calls;
static HRESULT STDMETHODCALLTYPE s_qi(IDropSource *t, REFIID iid, void **o)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDropSource)) { *o = t; return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE s_addref(IDropSource *t) { (void)t; return 2; }
static ULONG STDMETHODCALLTYPE s_release(IDropSource *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE s_continue(IDropSource *t, BOOL esc, DWORD keys)
{
    (void)t;
    if (esc) return DRAGDROP_S_CANCEL;
    if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE s_feedback(IDropSource *t, DWORD eff) { (void)t; (void)eff; feedback_calls++; return DRAGDROP_S_USEDEFAULTCURSORS; }
static IDropSourceVtbl svt = { s_qi, s_addref, s_release, s_continue, s_feedback };
static IDropSource source = { &svt };

/* ---- a drop target in this process ---- */
static HRESULT STDMETHODCALLTYPE t_qi(IDropTarget *t, REFIID iid, void **o) { if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDropTarget)) { *o = t; return S_OK; } *o = NULL; return E_NOINTERFACE; }
static ULONG STDMETHODCALLTYPE t_addref(IDropTarget *t) { (void)t; return 2; }
static ULONG STDMETHODCALLTYPE t_release(IDropTarget *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE t_enter(IDropTarget *t, IDataObject *d, DWORD k, POINTL pt, DWORD *eff) { (void)t; (void)d; (void)k; (void)pt; *eff &= DROPEFFECT_COPY; say("local enter"); return S_OK; }
static HRESULT STDMETHODCALLTYPE t_over(IDropTarget *t, DWORD k, POINTL pt, DWORD *eff) { (void)t; (void)k; (void)pt; *eff &= DROPEFFECT_COPY; return S_OK; }
static HRESULT STDMETHODCALLTYPE t_leave(IDropTarget *t) { (void)t; say("local leave"); return S_OK; }
static HRESULT STDMETHODCALLTYPE t_drop(IDropTarget *t, IDataObject *d, DWORD k, POINTL pt, DWORD *eff)
{
    (void)t; (void)k;
    FORMATETC f = { CF_UNICODETEXT, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM m = { 0 };
    wchar_t text[300] = L"";
    if (SUCCEEDED(IDataObject_GetData(d, &f, &m))) { lstrcpynW(text, GlobalLock(m.hGlobal), 300); GlobalUnlock(m.hGlobal); ReleaseStgMedium(&m); }
    *eff &= DROPEFFECT_COPY;
    say("local drop text=[%s] at %ld,%ld", u8(text), pt.x, pt.y);
    lstrcpyW(zone_text, L"Dropped here:\n"); lstrcatW(zone_text, text);
    InvalidateRect(zone, NULL, TRUE);
    return S_OK;
}
static IDropTargetVtbl tvt = { t_qi, t_addref, t_release, t_enter, t_over, t_leave, t_drop };
static IDropTarget local_target = { &tvt };

static void start_drag(int item)
{
    wchar_t name[MAX_PATH];
    if (SendMessageW(list, LB_GETTEXT, item, (LPARAM)name) <= 0) return;
    lstrcpyW(dragged, L"C:\\PORTALS\\APPS\\");
    lstrcatW(dragged, name);
    dobj *d = HeapAlloc(GetProcessHeap(), 0, sizeof *d);
    d->i.lpVtbl = &dvt; d->refs = 1;
    lstrcpyW(d->path, dragged);
    say("start [%s]", u8(dragged));
    DWORD eff = 0;
    feedback_calls = 0;
    HRESULT hr = DoDragDrop(&d->i, &source, DROPEFFECT_COPY | DROPEFFECT_LINK, &eff);
    say("result hr=%08lx effect=%lu feedback=%d", hr, eff, feedback_calls > 0);
    IDataObject_Release(&d->i);
}

static LRESULT CALLBACK list_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_LBUTTONDOWN) { pressed = 1; px = (short)LOWORD(lp); py = (short)HIWORD(lp); }
    if (msg == WM_LBUTTONUP) pressed = 0;
    if (msg == WM_MOUSEMOVE && pressed && (wp & MK_LBUTTON) && (abs((short)LOWORD(lp) - px) > 4 || abs((short)HIWORD(lp) - py) > 4)) {
        pressed = 0;
        LRESULT r = CallWindowProcW(list_orig, h, msg, wp, lp);
        int sel = (int)SendMessageW(h, LB_GETCURSEL, 0, 0);
        if (sel >= 0) start_drag(sel);
        return r;
    }
    return CallWindowProcW(list_orig, h, msg, wp, lp);
}

static LRESULT CALLBACK zone_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(RGB(0xFA, 0xF6, 0xF2)); FillRect(dc, &r, b); DeleteObject(b);
        HBRUSH fr = CreateSolidBrush(RGB(0xE8, 0x73, 0x1A)); FrameRect(dc, &r, fr); DeleteObject(fr);
        SetBkMode(dc, TRANSPARENT);
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        InflateRect(&r, -8, -8);
        DrawTextW(dc, zone_text, -1, &r, DT_CENTER | DT_WORDBREAK);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_DESTROY) { RevokeDragDrop(zone); say("closed"); PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    OleInitialize(NULL);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsDragTest";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
    wc.lpfnWndProc = zone_proc; wc.lpszClassName = L"PortalsDragZone";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, L"PortalsDragTest", L"Files", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 60, 90, 440, 420, NULL, NULL, inst, NULL);
    list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", NULL, WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY, 12, 12, 250, 350, w, (HMENU)1, inst, NULL);
    zone = CreateWindowExW(0, L"PortalsDragZone", NULL, WS_CHILD | WS_VISIBLE, 276, 12, 140, 350, w, NULL, inst, NULL);
    list_orig = (WNDPROC)SetWindowLongPtrW(list, GWLP_WNDPROC, (LONG_PTR)list_proc);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(L"C:\\PORTALS\\APPS\\g*.exe", &fd);
    if (f != INVALID_HANDLE_VALUE) { do SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)fd.cFileName); while (FindNextFileW(f, &fd)); FindClose(f); }
    RegisterDragDrop(zone, &local_target);
    int n = (int)SendMessageW(list, LB_GETCOUNT, 0, 0);
    for (int i = 0; i < n && i < 6; i++) {
        RECT r; wchar_t name[MAX_PATH];
        SendMessageW(list, LB_GETITEMRECT, i, (LPARAM)&r);
        SendMessageW(list, LB_GETTEXT, i, (LPARAM)name);
        POINT p = { r.left + 40, (r.top + r.bottom) / 2 };
        ClientToScreen(list, &p);
        say("item %d [%s] at %ld,%ld", i, u8(name), p.x, p.y);
    }
    RECT zr; GetWindowRect(zone, &zr);
    say("ready items=%d zone %ld,%ld", n, (zr.left + zr.right) / 2, (zr.top + zr.bottom) / 2);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) { TranslateMessage(&m); DispatchMessageW(&m); }
    OleUninitialize();
    return 0;
}
