/* gdropt.c - GUI test: drop targets in their own process ("Drop target").
 *   left zone:  RegisterDragDrop with an IDropTarget (OLE): DragEnter lists
 *               the formats, Drop reads CF_HDROP (DragQueryFileW on the
 *               HGLOBAL) and CF_UNICODETEXT through the data object;
 *   right zone: DragAcceptFiles -> WM_DROPFILES -> DragQueryFileW/A,
 *               DragQueryPoint, DragFinish.
 * Reports over stdout ("GUITEST drop ..."). */
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define say(...) do { printf("GUITEST drop " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
static char *u8(const wchar_t *w) { static char b[4][600]; static int k; k = (k + 1) & 3; WideCharToMultiByte(CP_UTF8, 0, w, -1, b[k], 600, NULL, NULL); return b[k]; }
static HWND zone_ole, zone_files;
static wchar_t ole_text[300] = L"OLE drop target\n(RegisterDragDrop)", files_text[300] = L"WM_DROPFILES\n(DragAcceptFiles)";
static int ole_hot;

static const char *fname(UINT f)
{
    static char b[64];
    switch (f) { case CF_UNICODETEXT: return "CF_UNICODETEXT"; case CF_HDROP: return "CF_HDROP"; case CF_TEXT: return "CF_TEXT"; }
    if (!GetClipboardFormatNameA(f, b, sizeof b)) sprintf(b, "#%u", f);
    return b;
}

typedef struct { IDropTarget i; LONG refs; } tgt;
static HRESULT STDMETHODCALLTYPE t_qi(IDropTarget *t, REFIID iid, void **o)
{
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDropTarget)) { *o = t; IDropTarget_AddRef(t); return S_OK; }
    *o = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE t_addref(IDropTarget *t) { return InterlockedIncrement(&((tgt *)t)->refs); }
static ULONG STDMETHODCALLTYPE t_release(IDropTarget *t) { return InterlockedDecrement(&((tgt *)t)->refs); }
static HRESULT STDMETHODCALLTYPE t_enter(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
    (void)t;
    IEnumFORMATETC *en = NULL;
    char list[256] = "";
    if (SUCCEEDED(IDataObject_EnumFormatEtc(d, DATADIR_GET, &en))) {
        FORMATETC f; ULONG got;
        while (IEnumFORMATETC_Next(en, 1, &f, &got) == S_OK) { if (list[0]) strcat(list, ","); strcat(list, fname(f.cfFormat)); }
        IEnumFORMATETC_Release(en);
    }
    FORMATETC f = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    int files = IDataObject_QueryGetData(d, &f) == S_OK;
    say("ole enter formats=%s keys=%lu at %ld,%ld allowed=%lu", list, keys, pt.x, pt.y, *eff);
    *eff = files ? (*eff & DROPEFFECT_COPY) : DROPEFFECT_NONE;
    ole_hot = 1; InvalidateRect(zone_ole, NULL, TRUE);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE t_over(IDropTarget *t, DWORD keys, POINTL pt, DWORD *eff) { (void)t; (void)keys; (void)pt; *eff &= DROPEFFECT_COPY; return S_OK; }
static HRESULT STDMETHODCALLTYPE t_leave(IDropTarget *t) { (void)t; say("ole leave"); ole_hot = 0; InvalidateRect(zone_ole, NULL, TRUE); return S_OK; }
static HRESULT STDMETHODCALLTYPE t_drop(IDropTarget *t, IDataObject *d, DWORD keys, POINTL pt, DWORD *eff)
{
    (void)t; (void)keys;
    FORMATETC f = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM m = { 0 };
    wchar_t name[MAX_PATH] = L"";
    UINT n = 0;
    if (SUCCEEDED(IDataObject_GetData(d, &f, &m))) {
        n = DragQueryFileW((HDROP)m.hGlobal, 0xFFFFFFFF, NULL, 0);
        DragQueryFileW((HDROP)m.hGlobal, 0, name, MAX_PATH);
        ReleaseStgMedium(&m);
    }
    f.cfFormat = CF_UNICODETEXT;
    wchar_t text[300] = L"";
    if (SUCCEEDED(IDataObject_GetData(d, &f, &m))) { lstrcpynW(text, GlobalLock(m.hGlobal), 300); GlobalUnlock(m.hGlobal); ReleaseStgMedium(&m); }
    *eff &= DROPEFFECT_COPY;
    say("ole drop files=%u [%s] text=[%s] at %ld,%ld effect=%lu", n, u8(name), u8(text), pt.x, pt.y, *eff);
    lstrcpyW(ole_text, L"Dropped (OLE):\n"); lstrcatW(ole_text, name);
    ole_hot = 0; InvalidateRect(zone_ole, NULL, TRUE);
    return S_OK;
}
static IDropTargetVtbl tvt = { t_qi, t_addref, t_release, t_enter, t_over, t_leave, t_drop };
static tgt target = { { &tvt }, 1 };

static LRESULT CALLBACK zone_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        HBRUSH b = CreateSolidBrush(h == zone_ole && ole_hot ? RGB(0xFB, 0xE3, 0xCF) : RGB(0xFA, 0xF6, 0xF2));
        FillRect(dc, &r, b); DeleteObject(b);
        HBRUSH fr = CreateSolidBrush(RGB(0xE8, 0x73, 0x1A));
        FrameRect(dc, &r, fr); DeleteObject(fr);
        SetBkMode(dc, TRANSPARENT);
        SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        InflateRect(&r, -10, -10);
        DrawTextW(dc, h == zone_ole ? ole_text : files_text, -1, &r, DT_CENTER | DT_WORDBREAK);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DROPFILES: {
        HDROP d = (HDROP)wp;
        UINT n = DragQueryFileW(d, 0xFFFFFFFF, NULL, 0);
        wchar_t name[MAX_PATH] = L"";
        char aname[MAX_PATH] = "";
        DragQueryFileW(d, 0, name, MAX_PATH);
        DragQueryFileA(d, 0, aname, MAX_PATH);
        POINT pt = { 0, 0 };
        BOOL client = DragQueryPoint(d, &pt);
        say("files n=%u [%s] ansi=[%s] pt=%ld,%ld client=%d", n, u8(name), aname, pt.x, pt.y, client);
        DragFinish(d);
        lstrcpyW(files_text, L"Dropped (WM_DROPFILES):\n"); lstrcatW(files_text, name);
        InvalidateRect(h, NULL, TRUE);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_DESTROY) { RevokeDragDrop(zone_ole); say("closed"); PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    OleInitialize(NULL);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsDropTest";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
    wc.lpfnWndProc = zone_proc; wc.lpszClassName = L"PortalsDropZone";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, L"PortalsDropTest", L"Drop target", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 700, 90, 520, 300, NULL, NULL, inst, NULL);
    zone_ole = CreateWindowExW(0, L"PortalsDropZone", NULL, WS_CHILD | WS_VISIBLE, 16, 16, 230, 220, w, NULL, inst, NULL);
    zone_files = CreateWindowExW(0, L"PortalsDropZone", NULL, WS_CHILD | WS_VISIBLE, 262, 16, 230, 220, w, NULL, inst, NULL);
    HRESULT hr = RegisterDragDrop(zone_ole, &target.i);
    DragAcceptFiles(zone_files, TRUE);
    RECT a, b;
    GetWindowRect(zone_ole, &a); GetWindowRect(zone_files, &b);
    say("ready register=%08lx ole zone %ld,%ld files zone %ld,%ld again=%08lx", hr, (a.left + a.right) / 2, (a.top + a.bottom) / 2,
        (b.left + b.right) / 2, (b.top + b.bottom) / 2, RegisterDragDrop(zone_ole, &target.i));
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) { TranslateMessage(&m); DispatchMessageW(&m); }
    OleUninitialize();
    return 0;
}
