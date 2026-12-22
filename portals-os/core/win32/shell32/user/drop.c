/*
 * drop.c - shell32's file drag and drop: DragAcceptFiles (WS_EX_ACCEPTFILES),
 * DragQueryFile(A/W), DragQueryPoint, DragFinish on the HDROP that user32
 * hands to WM_DROPFILES (a DROPFILES block: offset of the names, the drop
 * point in client coordinates, fNC, fWide, then the names, each
 * 0-terminated, an empty name at the end), and SHCreateDataObject (ole32's
 * data object; the ID lists are not used: the caller sets formats with
 * SetData). DoDragDrop and the drop target side are in ole32 (oledd.c).
 */
#include "../../gui/user/u.h"
#include "../../ole32/com.h"

typedef LONG_PTR (WINAPI *getlong_fn)(HWND, int);
typedef LONG_PTR (WINAPI *setlong_fn)(HWND, int, LONG_PTR);

static void WINAPI DragAcceptFiles(HWND h, BOOL accept)
{
    getlong_fn get = (getlong_fn)find_export(find_dll("user32.dll"), "GetWindowLongPtrW");
    setlong_fn set = (setlong_fn)find_export(find_dll("user32.dll"), "SetWindowLongPtrW");
    if (!get || !set) return;
    LONG_PTR ex = get(h, -20);                                         /* GWL_EXSTYLE */
    set(h, -20, accept ? (ex | WS_EX_ACCEPTFILES) : (ex & ~(LONG_PTR)WS_EX_ACCEPTFILES));
}

/* the i-th name (0-based) of a DROPFILES block as UTF-16 into out (n units); returns its length, or the count for i = 0xFFFFFFFF */
static UINT drop_name(void *drop, UINT i, wchar *out, UINT n)
{
    const u8 *p = clip_glock(drop);
    if (!p) return 0;
    size_t size = clip_gsize(drop);
    DWORD off = *(const DWORD *)p;
    int wide = *(const int *)(p + 16);
    UINT k = 0, len = 0, found = 0;
    if (off >= size) { clip_gunlock(drop); return 0; }
    if (wide) {
        const wchar *s = (const wchar *)(p + off), *end = (const wchar *)(p + size);
        while (s < end && *s) {
            const wchar *e = s;
            while (e < end && *e) e++;
            if (k == i) {
                len = (UINT)(e - s);
                if (out && n) { UINT c = len < n - 1 ? len : n - 1; memcpy(out, s, (size_t)c * 2); out[c] = 0; len = c; }
                found = 1;
                break;
            }
            k++;
            s = e + 1;
        }
    } else {
        const char *s = (const char *)(p + off), *end = (const char *)(p + size);
        while (s < end && *s) {
            const char *e = s;
            while (e < end && *e) e++;
            if (k == i) {
                char tmp[1024];
                size_t c = (size_t)(e - s) < sizeof tmp - 1 ? (size_t)(e - s) : sizeof tmp - 1;
                memcpy(tmp, s, c); tmp[c] = 0;
                wchar w[1024];
                a2w(tmp, w, 1024);
                len = (UINT)wlen(w);
                if (out && n) { UINT cc = len < n - 1 ? len : n - 1; memcpy(out, w, (size_t)cc * 2); out[cc] = 0; len = cc; }
                found = 1;
                break;
            }
            k++;
            s = e + 1;
        }
    }
    clip_gunlock(drop);
    if (i == 0xFFFFFFFF) return k;
    return found ? len : 0;
}

static UINT WINAPI DragQueryFileW(void *drop, UINT i, wchar *out, UINT n)
{
    if (!drop) return 0;
    if (i == 0xFFFFFFFF) return drop_name(drop, i, NULL, 0);
    return drop_name(drop, i, out, out ? n : 0);
}
static UINT WINAPI DragQueryFileA(void *drop, UINT i, char *out, UINT n)
{
    if (!drop) return 0;
    if (i == 0xFFFFFFFF) return drop_name(drop, i, NULL, 0);
    wchar w[1024];
    UINT len = drop_name(drop, i, w, 1024);
    if (!len && !w[0]) return 0;
    char a[3072];
    w2a(w, a, sizeof a);
    UINT al = (UINT)strlen(a);
    if (out && n) { UINT c = al < n - 1 ? al : n - 1; memcpy(out, a, c); out[c] = 0; return c; }
    return al;
}
static BOOL WINAPI DragQueryPoint(void *drop, POINT *pt)
{
    const u8 *p = clip_glock(drop);
    if (!p || !pt) return FALSE;
    memcpy(pt, p + 4, 8);
    BOOL client = !*(const int *)(p + 12);
    clip_gunlock(drop);
    return client;
}
static void WINAPI DragFinish(void *drop) { if (drop) clip_gfree(drop); }

/* SHCreateDataObject(pidlFolder, cidl, apidl, inner, riid, ppv): an empty data object (ole32) */
void *portals_data_object_new(void);
static HRESULT WINAPI SHCreateDataObject(const void *folder, UINT n, const void **items, IUnknown *inner, const IID *iid, void **out)
{
    (void)folder; (void)n; (void)items; (void)inner;
    if (!out) return E_POINTER;
    IUnknown *o = portals_data_object_new();
    if (!o) return E_OUTOFMEMORY;
    HRESULT hr = o->lpVtbl->QueryInterface(o, iid, out);
    o->lpVtbl->Release(o);
    return hr;
}

#define E(n) { #n, (void *)n }
static const export_t shell32_drop_exports[] = {
    E(DragAcceptFiles), E(DragFinish), E(DragQueryFileA), E(DragQueryFileW), E(DragQueryPoint),
    { "DragQueryFile", (void *)DragQueryFileA }, E(SHCreateDataObject),
    { NULL, NULL }
};
USER_DLL(shell32drop, "shell32.dll", shell32_drop_exports);
