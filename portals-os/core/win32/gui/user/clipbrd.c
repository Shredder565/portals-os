/*
 * clipbrd.c - user32's clipboard (on the kernel's clipboard object,
 * kernel/clipbrd.c), RegisterWindowMessage, DragDetect, and the user32 end
 * of drag and drop between processes (WM_PORTALS_DRAG to ole32's hook,
 * WM_DROPFILES tokens turned into HDROPs).
 *
 *   OpenClipboard / CloseClipboard / EmptyClipboard / SetClipboardData /
 *   GetClipboardData: the data is copied into the kernel (HGLOBAL contents)
 *   when it is set and copied into a new HGLOBAL of the reader when it is
 *   read (valid until the clipboard changes, like Windows' own handles).
 *   Synthesized formats, as on Windows: CF_UNICODETEXT <-> CF_TEXT <->
 *   CF_OEMTEXT (the ANSI/OEM code page is UTF-8 on Portals: GetACP() =
 *   65001), CF_LOCALE with text, CF_BITMAP <-> CF_DIB (CF_BITMAP is stored
 *   as a 32-bit CF_DIB so any process can read it).
 *   Delayed rendering: SetClipboardData(fmt, NULL); the owner gets
 *   WM_RENDERFORMAT when someone reads fmt, WM_RENDERALLFORMATS before its
 *   window is destroyed, WM_DESTROYCLIPBOARD when the clipboard is emptied.
 *   IsClipboardFormatAvailable, EnumClipboardFormats, CountClipboardFormats,
 *   GetClipboardSequenceNumber, GetClipboardOwner, GetOpenClipboardWindow,
 *   RegisterClipboardFormat(A/W), GetClipboardFormatName(A/W),
 *   GetPriorityClipboardFormat, AddClipboardFormatListener /
 *   RemoveClipboardFormatListener (WM_CLIPBOARDUPDATE), SetClipboardViewer /
 *   ChangeClipboardChain / GetClipboardViewer (WM_DRAWCLIPBOARD; every
 *   viewer is told directly, the chain is not walked).
 */
#include "u.h"

GUI_SYSCALL(NtClipboard, 0x10D0);
GUI_SYSCALL(NtDragDrop, 0x10D1);

typedef khandle HGLOBAL;
#define GMEM_MOVEABLE 2
#define GMEM_ZEROINIT 0x40
typedef HGLOBAL (WINAPI *galloc_fn)(UINT, size_t);
typedef void *(WINAPI *glock_fn)(HGLOBAL);
typedef BOOL (WINAPI *gunlock_fn)(HGLOBAL);
typedef size_t (WINAPI *gsize_fn)(HGLOBAL);
typedef HGLOBAL (WINAPI *gfree_fn)(HGLOBAL);
static void *fn(const char *dll, const char *name) { return find_export(find_dll(dll), name); }
#define FN(var, dll, name, type) static type var; if (!var) var = (type)fn(dll, name)

HGLOBAL clip_galloc(size_t n) { FN(f, "kernel32.dll", "GlobalAlloc", galloc_fn); return f ? f(GMEM_MOVEABLE | GMEM_ZEROINIT, n ? n : 1) : NULL; }
void *clip_glock(HGLOBAL h) { FN(f, "kernel32.dll", "GlobalLock", glock_fn); return f && h ? f(h) : NULL; }
void clip_gunlock(HGLOBAL h) { FN(f, "kernel32.dll", "GlobalUnlock", gunlock_fn); if (f && h) f(h); }
size_t clip_gsize(HGLOBAL h) { FN(f, "kernel32.dll", "GlobalSize", gsize_fn); return f && h ? f(h) : 0; }
void clip_gfree(HGLOBAL h) { FN(f, "kernel32.dll", "GlobalFree", gfree_fn); if (f && h) f(h); }

/* ---- text conversions through kernel32 (code pages) ---- */
typedef int (WINAPI *w2mb_fn)(UINT, DWORD, const wchar *, int, char *, int, const char *, BOOL *);
typedef int (WINAPI *mb2w_fn)(UINT, DWORD, const char *, int, wchar *, int);
#define CP_ACP 0
#define CP_OEMCP 1

/* ==== the handles this process got or gave ================================ */
typedef struct { UINT fmt; HGLOBAL h; u32 seq; } held_t;
static held_t got[32];              /* GetClipboardData results, valid until the clipboard changes */
static HGLOBAL given[64];           /* SetClipboardData handles: the system owns them (freed at the next EmptyClipboard here) */
static HBITMAP got_bmp; static u32 got_bmp_seq;

static void forget_stale(void)
{
    u32 seq = (u32)SYS(NtClipboard, CB_SEQ);
    for (int i = 0; i < 32; i++) if (got[i].h && got[i].seq != seq) { clip_gfree(got[i].h); got[i].h = NULL; }
}

static BOOL WINAPI OpenClipboard(HWND h)
{
    for (int tries = 0; tries < 20; tries++) {           /* another program may have it open for a moment */
        if (SYS(NtClipboard, CB_OPEN, h)) { forget_stale(); return TRUE; }
        if (tries < 19) sys_sleep(10);
    }
    TEB_LAST_ERROR(teb()) = 5;                           /* ERROR_ACCESS_DENIED */
    return FALSE;
}
static BOOL WINAPI CloseClipboard(void)
{
    if (!SYS(NtClipboard, CB_CLOSE)) { TEB_LAST_ERROR(teb()) = 1418; return FALSE; }   /* ERROR_CLIPBOARD_NOT_OPEN */
    return TRUE;
}
static BOOL WINAPI EmptyClipboard(void)
{
    if (!SYS(NtClipboard, CB_EMPTY)) { TEB_LAST_ERROR(teb()) = 1418; return FALSE; }
    for (int i = 0; i < 64; i++) if (given[i]) { clip_gfree(given[i]); given[i] = NULL; }
    return TRUE;
}
static DWORD WINAPI GetClipboardSequenceNumber(void) { return (DWORD)SYS(NtClipboard, CB_SEQ); }
static HWND WINAPI GetClipboardOwner(void) { return (HWND)SYS(NtClipboard, CB_OWNER); }
static HWND WINAPI GetOpenClipboardWindow(void) { return (HWND)SYS(NtClipboard, CB_OPENWND); }

static UINT WINAPI RegisterClipboardFormatW(const wchar *name) { return name && *name ? (UINT)SYS(NtClipboard, CB_REGISTER, name) : 0; }
static UINT WINAPI RegisterClipboardFormatA(const char *name)
{
    wchar w[128];
    a2w(name, w, 128);
    return RegisterClipboardFormatW(w);
}
/* registered window messages share the clipboard formats' names and numbers, as on Windows */
static UINT WINAPI RegisterWindowMessageW(const wchar *name) { return RegisterClipboardFormatW(name); }
static UINT WINAPI RegisterWindowMessageA(const char *name) { return RegisterClipboardFormatA(name); }

static const char *const std_names[] = { NULL, "CF_TEXT", "CF_BITMAP", "CF_METAFILEPICT", "CF_SYLK", "CF_DIF", "CF_TIFF",
    "CF_OEMTEXT", "CF_DIB", "CF_PALETTE", "CF_PENDATA", "CF_RIFF", "CF_WAVE", "CF_UNICODETEXT", "CF_ENHMETAFILE",
    "CF_HDROP", "CF_LOCALE", "CF_DIBV5" };
static int WINAPI GetClipboardFormatNameW(UINT f, wchar *buf, int n)
{
    if (!buf || n <= 0) return 0;
    if (f < 0xC000) { TEB_LAST_ERROR(teb()) = 87; return 0; }       /* standard formats have no name here (Windows: 0) */
    return (int)SYS(NtClipboard, CB_FMTNAME, f, buf, n);
}
static int WINAPI GetClipboardFormatNameA(UINT f, char *buf, int n)
{
    wchar w[128];
    int r = GetClipboardFormatNameW(f, w, 128);
    if (!r || !buf || n <= 0) return 0;
    w2a(w, buf, n);
    return (int)strlen(buf);
}
const char *clip_format_name(UINT f, char *buf, int n)        /* for logs: "CF_TEXT", "Portals.Test" */
{
    if (f < sizeof std_names / sizeof std_names[0] && std_names[f]) return std_names[f];
    if (f >= 0xC000 && GetClipboardFormatNameA(f, buf, n)) return buf;
    fmt_snprintf(buf, (size_t)n, "#%u", f);
    return buf;
}

/* ---- what is there, with the synthesized formats ---- */
static int has_real(UINT f) { return (int)SYS(NtClipboard, CB_HAS, f); }
static int is_text(UINT f) { return f == CF_TEXT || f == CF_UNICODETEXT || f == CF_OEMTEXT; }
static BOOL WINAPI IsClipboardFormatAvailable(UINT f)
{
    if (has_real(f)) return TRUE;
    if (is_text(f) || f == CF_LOCALE) return has_real(CF_UNICODETEXT) || has_real(CF_TEXT) || has_real(CF_OEMTEXT);
    if (f == CF_BITMAP || f == CF_DIB) return has_real(CF_DIB) || has_real(CF_BITMAP);
    return FALSE;
}

static int real_formats(UINT *out, int max)
{
    int n = 0;
    for (int i = 0; n < max; i++) { UINT f = (UINT)SYS(NtClipboard, CB_ENUM, i); if (!f) break; out[n++] = f; }
    return n;
}
static int all_formats(UINT *out, int max)
{
    int n = real_formats(out, max - 8), real = n;
    int text = 0, dib = 0;
    for (int i = 0; i < real; i++) { if (is_text(out[i])) text = 1; if (out[i] == CF_DIB || out[i] == CF_BITMAP) dib = 1; }
    UINT syn[6]; int ns = 0;
    if (text) { syn[ns++] = CF_UNICODETEXT; syn[ns++] = CF_TEXT; syn[ns++] = CF_OEMTEXT; syn[ns++] = CF_LOCALE; }
    if (dib) { syn[ns++] = CF_BITMAP; syn[ns++] = CF_DIB; }
    for (int k = 0; k < ns; k++) {
        int dup = 0;
        for (int i = 0; i < n; i++) if (out[i] == syn[k]) dup = 1;
        if (!dup) out[n++] = syn[k];
    }
    return n;
}
static UINT WINAPI EnumClipboardFormats(UINT prev)
{
    if (!SYS(NtClipboard, CB_ISOPEN)) { TEB_LAST_ERROR(teb()) = 1418; return 0; }
    UINT f[72];
    int n = all_formats(f, 72);
    if (!prev) return n ? f[0] : 0;
    for (int i = 0; i + 1 < n; i++) if (f[i] == prev) return f[i + 1];
    TEB_LAST_ERROR(teb()) = 0;
    return 0;
}
static int WINAPI CountClipboardFormats(void) { UINT f[72]; return all_formats(f, 72); }
static int WINAPI GetPriorityClipboardFormat(const UINT *list, int n)
{
    if (!CountClipboardFormats()) return 0;
    for (int i = 0; i < n; i++) if (IsClipboardFormatAvailable(list[i])) return (int)list[i];
    return -1;
}
static BOOL WINAPI AddClipboardFormatListener(HWND h) { return (BOOL)SYS(NtClipboard, CB_LISTENER, h, 1); }
static BOOL WINAPI RemoveClipboardFormatListener(HWND h) { return (BOOL)SYS(NtClipboard, CB_LISTENER, h, 0); }
static HWND viewer_me;
static HWND WINAPI SetClipboardViewer(HWND h) { viewer_me = h; return (HWND)SYS(NtClipboard, CB_VIEWER, h, 1); }
static BOOL WINAPI ChangeClipboardChain(HWND remove, HWND next) { (void)next; return (BOOL)SYS(NtClipboard, CB_VIEWER, remove, 0); }
static HWND WINAPI GetClipboardViewer(void) { return viewer_me; }

/* ---- reading ---- */
/* the raw bytes of a real format (delayed rendering is asked for); proc_alloc'd, NULL if none */
static u8 *read_real(UINT f, size_t *size)
{
    u64 n = SYS(NtClipboard, CB_GET, f, 0, 0);
    if (n == CBR_SELF) {                                  /* we are the owner: render it ourselves */
        HWND o = GetClipboardOwner();
        send_msg(o, WM_RENDERFORMAT, f, 0);
        n = SYS(NtClipboard, CB_GET, f, 0, 0);
    }
    if ((s64)n < 0) return NULL;
    u8 *b = proc_alloc(n + 4);
    if (!b) return NULL;
    if (SYS(NtClipboard, CB_GET, f, b, n) != n) { proc_free(b); return NULL; }
    memset(b + n, 0, 4);
    *size = n;
    return b;
}

static HGLOBAL to_global(const void *p, size_t n)
{
    HGLOBAL h = clip_galloc(n);
    void *d = clip_glock(h);
    if (!d) { clip_gfree(h); return NULL; }
    memcpy(d, p, n);
    clip_gunlock(h);
    return h;
}

/* CF_UNICODETEXT, made from whichever text format is there */
static wchar *read_unicode(size_t *chars)
{
    size_t n;
    u8 *b = read_real(CF_UNICODETEXT, &n);
    if (b) { *chars = wlen((wchar *)b); return (wchar *)b; }
    UINT src = has_real(CF_TEXT) ? CF_TEXT : CF_OEMTEXT;
    b = read_real(src, &n);
    if (!b) return NULL;
    FN(mb2w, "kernel32.dll", "MultiByteToWideChar", mb2w_fn);
    int len = (int)strlen((char *)b);
    int need = mb2w ? mb2w(src == CF_OEMTEXT ? CP_OEMCP : CP_ACP, 0, (char *)b, len, NULL, 0) : len;
    wchar *w = proc_alloc((size_t)(need + 1) * 2);
    if (w) {
        if (mb2w) mb2w(src == CF_OEMTEXT ? CP_OEMCP : CP_ACP, 0, (char *)b, len, w, need);
        else for (int i = 0; i < len; i++) w[i] = (u8)b[i];
        w[need] = 0;
        *chars = (size_t)need;
    }
    proc_free(b);
    return w;
}

typedef int (WINAPI *getdibits_fn)(HDC, HBITMAP, UINT, UINT, void *, BITMAPINFO *, UINT);
typedef int (WINAPI *setdibits_fn)(HDC, HBITMAP, UINT, UINT, const void *, const BITMAPINFO *, UINT);
typedef HBITMAP (WINAPI *ccb_fn)(HDC, int, int);

static void remember(UINT f, HGLOBAL h)
{
    u32 seq = (u32)SYS(NtClipboard, CB_SEQ);
    for (int i = 0; i < 32; i++) if (got[i].h && got[i].fmt == f) { clip_gfree(got[i].h); got[i].h = NULL; }
    for (int i = 0; i < 32; i++) if (!got[i].h) { got[i].fmt = f; got[i].h = h; got[i].seq = seq; return; }
}

static HANDLE WINAPI GetClipboardData(UINT f)
{
    if (!SYS(NtClipboard, CB_ISOPEN)) { TEB_LAST_ERROR(teb()) = 1418; return NULL; }
    forget_stale();
    if (f == CF_BITMAP) {                                 /* a bitmap of this process from the DIB */
        u32 seq = (u32)SYS(NtClipboard, CB_SEQ);
        if (got_bmp && got_bmp_seq == seq) return got_bmp;
        size_t n;
        u8 *b = read_real(CF_DIB, &n);
        if (!b) b = read_real(CF_BITMAP, &n);
        if (!b || n < sizeof(BITMAPINFOHEADER)) { proc_free(b); return NULL; }
        BITMAPINFOHEADER *bh = (BITMAPINFOHEADER *)b;
        FN(ccb, "gdi32.dll", "CreateCompatibleBitmap", ccb_fn);
        FN(sdb, "gdi32.dll", "SetDIBits", setdibits_fn);
        int h = bh->biHeight < 0 ? -bh->biHeight : bh->biHeight;
        HBITMAP bmp = ccb && sdb ? ccb(NULL, bh->biWidth, h) : NULL;
        int colors = bh->biBitCount <= 8 ? (bh->biClrUsed ? (int)bh->biClrUsed : 1 << bh->biBitCount) : (bh->biCompression == 3 ? 3 : 0);
        if (bmp) sdb(NULL, bmp, 0, (UINT)h, b + bh->biSize + colors * 4, (BITMAPINFO *)b, 0);
        proc_free(b);
        got_bmp = bmp; got_bmp_seq = seq;
        return bmp;
    }
    size_t n;
    u8 *b = NULL;
    HGLOBAL h = NULL;
    if (has_real(f)) {
        b = read_real(f, &n);
        if (b) h = to_global(b, n);
    } else if (f == CF_UNICODETEXT) {
        size_t chars;
        wchar *w = read_unicode(&chars);
        if (w) { h = to_global(w, (chars + 1) * 2); b = (u8 *)w; }
    } else if (f == CF_TEXT || f == CF_OEMTEXT) {
        size_t chars;
        wchar *w = read_unicode(&chars);
        if (w) {
            FN(w2mb, "kernel32.dll", "WideCharToMultiByte", w2mb_fn);
            UINT cp = f == CF_OEMTEXT ? CP_OEMCP : CP_ACP;
            int need = w2mb ? w2mb(cp, 0, w, (int)chars, NULL, 0, NULL, NULL) : (int)chars * 3;
            char *a = proc_alloc((size_t)need + 1);
            if (a) {
                if (w2mb) w2mb(cp, 0, w, (int)chars, a, need, NULL, NULL); else w2a(w, a, need + 1);
                a[need] = 0;
                h = to_global(a, (size_t)need + 1);
                proc_free(a);
            }
            b = (u8 *)w;
        }
    } else if (f == CF_LOCALE && IsClipboardFormatAvailable(CF_TEXT)) {
        u32 lcid = 0x0409;
        h = to_global(&lcid, 4);
    } else if (f == CF_DIB && has_real(CF_BITMAP)) {
        b = read_real(CF_BITMAP, &n);
        if (b) h = to_global(b, n);
    }
    proc_free(b);
    if (h) remember(f, h);
    return h;
}

/* ---- writing ---- */
static void give(HGLOBAL h)
{
    for (int i = 0; i < 64; i++) if (given[i] == h) return;
    for (int i = 0; i < 64; i++) if (!given[i]) { given[i] = h; return; }
}

static HANDLE WINAPI SetClipboardData(UINT f, HANDLE h)
{
    if (!f) return NULL;
    if (!h) return SYS(NtClipboard, CB_SET, f, 0, 0) ? (HANDLE)NULL : NULL;     /* delayed rendering */
    if (f == CF_BITMAP) {                                 /* stored as a 32-bit bottom-up CF_DIB */
        BITMAP bm;
        if (!GetObjectW(h, sizeof bm, &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return NULL;
        size_t px = (size_t)bm.bmWidth * bm.bmHeight * 4;
        u8 *dib = proc_alloc(sizeof(BITMAPINFOHEADER) + px);
        if (!dib) return NULL;
        BITMAPINFOHEADER *bh = (BITMAPINFOHEADER *)dib;
        memset(bh, 0, sizeof *bh);
        bh->biSize = sizeof *bh; bh->biWidth = bm.bmWidth; bh->biHeight = bm.bmHeight; bh->biPlanes = 1; bh->biBitCount = 32;
        bh->biSizeImage = (DWORD)px;
        FN(gdb, "gdi32.dll", "GetDIBits", getdibits_fn);
        HDC dc = GetDC(NULL);
        int ok = gdb && gdb(dc, h, 0, (UINT)bm.bmHeight, dib + sizeof *bh, (BITMAPINFO *)bh, 0);
        ReleaseDC(NULL, dc);
        u64 r = ok ? SYS(NtClipboard, CB_SET, CF_DIB, dib, sizeof *bh + px) : 0;
        proc_free(dib);
        return r ? h : NULL;
    }
    size_t n = clip_gsize(h);
    void *p = clip_glock(h);
    if (!p) return NULL;
    if (is_text(f)) {                                     /* text stops at its terminator (GlobalSize may be larger) */
        size_t k = 0;
        if (f == CF_UNICODETEXT) { while (k + 1 < n && ((wchar *)p)[k / 2]) k += 2; k += 2; }
        else { while (k < n && ((char *)p)[k]) k++; k++; }
        if (k < n) n = k;
    }
    u64 r = SYS(NtClipboard, CB_SET, f, p, n);
    clip_gunlock(h);
    if (!r) return NULL;
    give(h);
    return h;
}

/* WM_RENDERALLFORMATS before the owner's window goes (user32 DestroyWindow) */
void clip_window_destroying(HWND h)
{
    if (!h || GetClipboardOwner() != h) return;
    for (int i = 0; ; i++) {
        UINT f = (UINT)SYS(NtClipboard, CB_ENUM, i);
        if (!f) break;
        if (SYS(NtClipboard, CB_DELAYED, f)) { send_msg(h, WM_RENDERALLFORMATS, 0, 0); break; }
    }
}

/* ==== helpers for the built-in controls (EDIT) ============================ */
int clip_put_text(HWND owner, const wchar *t, int n)
{
    if (!OpenClipboard(owner)) return 0;
    EmptyClipboard();
    HGLOBAL h = clip_galloc((size_t)(n + 1) * 2);
    wchar *d = clip_glock(h);
    int ok = 0;
    if (d) {
        memcpy(d, t, (size_t)n * 2); d[n] = 0;
        clip_gunlock(h);
        ok = SetClipboardData(CF_UNICODETEXT, h) != NULL;
    }
    CloseClipboard();
    return ok;
}

wchar *clip_get_text(HWND owner, int *n)          /* proc_alloc'd; NULL if no text */
{
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(owner)) return NULL;
    size_t chars = 0;
    wchar *w = read_unicode(&chars);
    CloseClipboard();
    if (w) *n = (int)chars;
    return w;
}

/* ==== DragDetect ========================================================== */
static BOOL WINAPI DragDetect(HWND h, POINT pt)
{
    int cx = GetSystemMetrics(68), cy = GetSystemMetrics(69);    /* SM_CXDRAG, SM_CYDRAG */
    if (cx <= 0) cx = 4;
    if (cy <= 0) cy = 4;
    POINT sp = pt;
    SYS(NtMapPoints, h, 0, &sp, 1);
    SetCapture(h);
    BOOL r = FALSE;
    for (;;) {
        MSG m;
        if (!GetMessageW(&m, NULL, 0, 0)) { PostQuitMessage((int)m.wParam); break; }
        if (m.message == WM_LBUTTONUP || m.message == WM_RBUTTONUP || (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE)) break;
        if (m.message == WM_MOUSEMOVE) {
            POINT p;
            SYS(NtCursor, 1, 0, &p);
            if (p.x < sp.x - cx || p.x > sp.x + cx || p.y < sp.y - cy || p.y > sp.y + cy) { r = TRUE; break; }
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    ReleaseCapture();
    return r;
}

/* ==== drag and drop glue ================================================== */
/* ole32 (oledd.c) installs this: WM_PORTALS_DRAG for a registered drop target
 * of this process, sent by the kernel broker on behalf of another process. */
LRESULT (*user_dd_hook)(HWND h, WPARAM wp, LPARAM lp);

LRESULT clip_portals_drag(HWND h, WPARAM wp, LPARAM lp)
{
    if (user_dd_hook) return user_dd_hook(h, wp, lp);
    SYS(NtDragDrop, DD_REPLY, 0);                        /* no OLE here: no drop */
    return 0;
}

/* WM_DROPFILES travels as a kernel token; GetMessage / PeekMessage(PM_REMOVE)
 * replace it with an HDROP (a DROPFILES block in an HGLOBAL of this process) */
void clip_fix_message(MSG *m)
{
    if (m->message != WM_DROPFILES || (m->wParam >> 24) != 0x5D) return;
    u64 n = SYS(NtDragDrop, DD_TAKEFILES, m->wParam, 0, 0);
    if (!n) return;
    HGLOBAL h = clip_galloc(n);
    void *p = clip_glock(h);
    if (!p) { clip_gfree(h); return; }
    if (SYS(NtDragDrop, DD_TAKEFILES, m->wParam, p, n) != n) { clip_gunlock(h); clip_gfree(h); return; }
    clip_gunlock(h);
    m->wParam = (WPARAM)h;
}

#define E(n) { #n, (void *)n }
static const export_t user32_clip_exports[] = {
    E(AddClipboardFormatListener), E(ChangeClipboardChain), E(CloseClipboard), E(CountClipboardFormats), E(DragDetect),
    E(EmptyClipboard), E(EnumClipboardFormats), E(GetClipboardData), E(GetClipboardFormatNameA), E(GetClipboardFormatNameW),
    E(GetClipboardOwner), E(GetClipboardSequenceNumber), E(GetClipboardViewer), E(GetOpenClipboardWindow),
    E(GetPriorityClipboardFormat), E(IsClipboardFormatAvailable), E(OpenClipboard), E(RegisterClipboardFormatA),
    E(RegisterClipboardFormatW), E(RegisterWindowMessageA), E(RegisterWindowMessageW), E(RemoveClipboardFormatListener),
    E(SetClipboardData), E(SetClipboardViewer),
    { NULL, NULL }
};
USER_DLL(user32clip, "user32.dll", user32_clip_exports);
