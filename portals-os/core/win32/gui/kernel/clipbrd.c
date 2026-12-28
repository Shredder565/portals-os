/*
 * clipbrd.c - the system clipboard and the drag and drop broker (the
 * win32k half; user mode: user/clipbrd.c, ../ole32/user/oledd.c,
 * ../shell32/user/drop.c).
 *
 * The clipboard is one object for the session: a list of formats, each a
 * blob of bytes copied out of the program that set it (HGLOBAL contents;
 * CF_BITMAP travels as CF_DIB) or "delayed" (SetClipboardData(fmt, NULL):
 * the owner renders it on WM_RENDERFORMAT when someone asks); the owner
 * window, the window/thread that has it open, a sequence number that
 * changes with every change, registered format names (0xC100..; shared
 * with RegisterWindowMessage like on Windows), format listeners
 * (AddClipboardFormatListener: WM_CLIPBOARDUPDATE) and viewers
 * (SetClipboardViewer: WM_DRAWCLIPBOARD). Text conversions (CF_TEXT <->
 * CF_UNICODETEXT <-> CF_OEMTEXT) and CF_BITMAP <-> CF_DIB are synthesized
 * in user mode, as on Windows.
 *
 * Delayed rendering: GetClipboardData of a delayed format sends
 * WM_RENDERFORMAT to the owner (a queued "sent" message; when the owner is
 * the caller's own thread, user mode sends it itself: CBR_SELF) and waits up
 * to 3 s; the owner calls SetClipboardData without opening the clipboard,
 * which is allowed for the delayed format while a render is pending.
 *
 * Drag and drop between processes: the source (DoDragDrop, in its own
 * modal loop) uploads the dragged data's formats here (DD_BEGIN /
 * DD_SETDATA). For a target window of another thread it asks the broker
 * (DD_SEND), which sends WM_PORTALS_DRAG to the target's thread and waits
 * for its answer (DD_REPLY, the DROPEFFECT); the target's ole32 calls its
 * IDropTarget with a data object that reads the formats from here
 * (DD_GETDATA). WM_DROPFILES carries a token that the target's user32
 * turns into an HDROP in its own memory (DD_TAKEFILES).
 */
#include "gui.h"

typedef struct cfmt { struct cfmt *next; UINT fmt; u8 *data; u64 size; int delayed; } cfmt;
static struct {
    cfmt *fmts;
    HWND  owner, open_wnd;
    u32   open_tid, open_pid;
    int   changed;
    u32   seq;
    UINT  rendering;               /* a WM_RENDERFORMAT is pending for this format */
    kevent_t render_ev;
} cb;
#define MAXLISTEN 32
static HWND listeners[MAXLISTEN], viewers[MAXLISTEN];
#define MAXREG 512
static wchar *regnames[MAXREG];    /* RegisterClipboardFormat / RegisterWindowMessage: id 0xC100 + i */
#define CB_MAX_FORMAT (64u << 20)

/* Who may use the clipboard (see README "Users, security and services"): the programs of the interactive
 * logon session, and nobody while a secure desktop is up (the logon / lock / Ctrl+Alt+Del screens, the
 * consent prompt). When another user signs in the clipboard starts empty. w32_lock is not held. */
int se_session_member(u32 *session) __attribute__((weak));    /* src/se.c */
int uipi_secure_blocks(const char *what);                     /* uipi.c */
u32 current_pid(void);
static u32 cb_session;
static void free_all(void);
static int cb_denied(void)
{
    u32 sess = 0;
    if (!current_pid()) return 0;
    if (uipi_secure_blocks("use the clipboard")) return 1;
    int member = se_session_member ? se_session_member(&sess) : 1;
    W32_LOCK();
    if (sess != cb_session) {                                 /* someone else signed in (or the user signed out) */
        if (cb_session && cb.fmts) kg_log("[gui] clipboard: emptied, the session changed\n");
        if (cb_session) { free_all(); cb.owner = NULL; cb.seq++; }
        cb_session = sess;
    }
    W32_UNLOCK();
    if (!member) {
        static u32 logged;
        if (logged++ < 8) kg_log("[gui] clipboard: process %u is not in the interactive logon session: refused\n", current_pid());
        return 1;
    }
    return 0;
}

static void notify_change(void)
{
    cb.seq++;
    for (int i = 0; i < MAXLISTEN; i++) {
        wnd *w = wnd_get(listeners[i]);
        if (w) wnd_post(w, WM_CLIPBOARDUPDATE, 0, 0); else listeners[i] = NULL;
        wnd *v = wnd_get(viewers[i]);
        if (v) wnd_post(v, WM_DRAWCLIPBOARD, (WPARAM)cb.owner, 0); else viewers[i] = NULL;
    }
}

static cfmt *find_fmt(UINT f) { for (cfmt *c = cb.fmts; c; c = c->next) if (c->fmt == f) return c; return NULL; }

static void free_all(void)
{
    while (cb.fmts) { cfmt *c = cb.fmts; cb.fmts = c->next; kg_free(c->data); kg_free(c); }
}

static int is_open_by_me(void) { return cb.open_tid && cb.open_tid == current_tid(); }

/* the owner's window is gone: delayed formats it never rendered go too */
void clip_window_destroyed(wnd *w)
{
    if (!w) return;
    for (int i = 0; i < MAXLISTEN; i++) {
        if (listeners[i] == w->hwnd) listeners[i] = NULL;
        if (viewers[i] == w->hwnd) viewers[i] = NULL;
    }
    if (cb.open_wnd == w->hwnd) cb.open_wnd = NULL;
    if (cb.owner == w->hwnd) {
        for (cfmt **pp = &cb.fmts; *pp; ) {
            if ((*pp)->delayed) { cfmt *c = *pp; *pp = c->next; kg_free(c); }
            else pp = &(*pp)->next;
        }
        cb.owner = NULL;
        if (cb.rendering) { cb.rendering = 0; kevent_set(&cb.render_ev); }
    }
}

void clip_thread_exit(u32 tid, u32 pid)
{
    (void)pid;
    if (cb.open_tid == tid) {                       /* it ended with the clipboard open: close it */
        cb.open_tid = 0; cb.open_wnd = NULL;
        if (cb.changed) { cb.changed = 0; notify_change(); }
    }
}

static u64 cb_get(UINT f, u8 *ubuf, u64 bufsize)
{
    if (!is_open_by_me()) return CBR_DENIED;
    cfmt *c = find_fmt(f);
    if (!c) return CBR_NONE;
    if (c->delayed) {
        wnd *o = wnd_get(cb.owner);
        if (!o) return CBR_NONE;
        if (o->tid == current_tid()) return CBR_SELF;
        cb.rendering = f;
        kevent_reset(&cb.render_ev);
        wnd_post_sent(o, WM_RENDERFORMAT, f, 0);
        u64 end = kg_ms() + 3000;
        while ((c = find_fmt(f)) && c->delayed && cb.rendering == f && kg_ms() < end) {
            W32_UNLOCK();
            int r = kevent_wait(&cb.render_ev, 100);
            W32_LOCK();
            if (r < 0) break;
        }
        cb.rendering = 0;
        c = find_fmt(f);
        if (!c || c->delayed) return CBR_NONE;
    }
    u64 size = c->size;
    if (ubuf && bufsize >= size) {
        /* copy outside the lock (the user buffer may fault in): take a private copy first */
        u8 *tmp = size ? kg_alloc(size) : NULL;
        if (size && !tmp) return CBR_NONE;
        if (size) memcpy(tmp, c->data, size);
        W32_UNLOCK();
        int bad = size && copy_to_user(ubuf, tmp, size) != 0;
        W32_LOCK();
        kg_free(tmp);
        if (bad) return CBR_NONE;
    }
    return size;
}

static u64 cb_set(UINT f, const u8 *udata, u64 size)
{
    int rendering = cb.rendering == f && !is_open_by_me();
    if (!is_open_by_me() && !rendering) {
        /* WM_RENDERFORMAT / WM_RENDERALLFORMATS: the owner may set a delayed format without opening */
        wnd *o = wnd_get(cb.owner);
        cfmt *c = find_fmt(f);
        if (!o || o->tid != current_tid() || !c || !c->delayed) return 0;
        rendering = 1;
    }
    if (size > CB_MAX_FORMAT) return 0;
    u8 *data = NULL;
    if (udata) {
        data = kg_alloc(size ? size : 1);
        if (!data) return 0;
        W32_UNLOCK();
        int bad = size && copy_from_user(data, udata, size) != 0;
        W32_LOCK();
        if (bad) { kg_free(data); return 0; }
    }
    cfmt *c = find_fmt(f);
    if (!c) {
        c = kg_zalloc(sizeof *c);
        if (!c) { kg_free(data); return 0; }
        c->fmt = f;
        cfmt **pp = &cb.fmts;                       /* keep the order they were set in (EnumClipboardFormats) */
        while (*pp) pp = &(*pp)->next;
        *pp = c;
    }
    kg_free(c->data);
    c->data = data; c->size = udata ? size : 0; c->delayed = udata == NULL;
    if (rendering) { if (cb.rendering == f) kevent_set(&cb.render_ev); }
    else cb.changed = 1;
    return 1;
}

static int reg_format(const wchar *name)
{
    int free_slot = -1;
    for (int i = 0; i < MAXREG; i++) {
        if (!regnames[i]) { if (free_slot < 0) free_slot = i; continue; }
        if (!wstricmp(regnames[i], name)) return 0xC100 + i;
    }
    if (free_slot < 0) return 0;
    regnames[free_slot] = wdup(name);
    return regnames[free_slot] ? 0xC100 + free_slot : 0;
}
/* the name an atom was registered with (window properties: win32k.c), 0 if there is none; under the lock */
int clip_name(u32 id, wchar *out, int n)
{
    if (id < 0xC100 || id >= 0xC100 + MAXREG || !regnames[id - 0xC100]) return 0;
    wstrcpyn(out, regnames[id - 0xC100], n);
    return 1;
}

static u64 k_Clipboard(int op, u64 a, u64 b, u64 c, u64 d)
{
    (void)d;
    u64 r = 0;
    if (op == CB_REGISTER) {
        wchar name[128];
        if (ucopy_w(name, (const wchar *)a, 128) < 0 || !name[0]) return 0;
        W32_LOCK();
        r = (u64)reg_format(name);
        W32_UNLOCK();
        return r;
    }
    if (op == CB_FMTNAME) {
        wchar name[128];
        int n = (int)c, len = 0;
        W32_LOCK();
        int i = (int)a - 0xC100;
        if (i >= 0 && i < MAXREG && regnames[i]) { wstrcpyn(name, regnames[i], 128); len = wstrlen(name); }
        W32_UNLOCK();
        if (!len || n <= 0) return 0;
        if (len >= n) len = n - 1;
        name[len] = 0;
        if (copy_to_user((void *)b, name, (size_t)(len + 1) * 2) != 0) return 0;
        return (u64)len;
    }
    if (cb_denied()) return 0;
    W32_LOCK();
    switch (op) {
    case CB_OPEN: {
        u32 tid = current_tid();
        HWND h = (HWND)a;
        if (h && !wnd_get(h)) break;
        if (cb.open_tid && cb.open_tid != tid) break;          /* someone else has it open */
        cb.open_tid = tid; cb.open_pid = current_pid(); cb.open_wnd = h;
        r = 1;
        break;
    }
    case CB_CLOSE:
        if (!is_open_by_me()) break;
        cb.open_tid = 0; cb.open_wnd = NULL;
        if (cb.changed) { cb.changed = 0; notify_change(); }
        r = 1;
        break;
    case CB_EMPTY: {
        if (!is_open_by_me()) break;
        wnd *old = wnd_get(cb.owner);
        if (old) wnd_post_sent(old, WM_DESTROYCLIPBOARD, 0, 0);
        free_all();
        cb.owner = cb.open_wnd;
        cb.changed = 1;
        r = 1;
        break;
    }
    case CB_SET: r = cb_set((UINT)a, (const u8 *)b, c); if (r) { extern void uipi_clip_written(void); uipi_clip_written(); } break;
    case CB_GET: r = cb_get((UINT)a, (u8 *)b, c); break;
    case CB_HAS: r = find_fmt((UINT)a) != NULL; break;
    case CB_DELAYED: { cfmt *f = find_fmt((UINT)a); r = f && f->delayed; break; }
    case CB_ENUM: { int i = (int)a; for (cfmt *f = cb.fmts; f; f = f->next) if (i-- == 0) { r = f->fmt; break; } break; }
    case CB_SEQ: r = cb.seq; break;
    case CB_OWNER: r = (u64)cb.owner; break;
    case CB_OPENWND: r = (u64)cb.open_wnd; break;
    case CB_ISOPEN: r = is_open_by_me(); break;
    case CB_LISTENER: case CB_VIEWER: {
        HWND *list = op == CB_LISTENER ? listeners : viewers;
        HWND h = (HWND)a;
        if (!wnd_get(h)) break;
        HWND prev = NULL;
        for (int i = 0; i < MAXLISTEN; i++) if (list[i] && list[i] != h) prev = list[i];
        int at = -1;
        for (int i = 0; i < MAXLISTEN; i++) if (list[i] == h) { at = i; break; }
        if (b) {
            if (at < 0) for (int i = 0; i < MAXLISTEN; i++) if (!list[i]) { list[i] = h; at = i; break; }
            r = op == CB_LISTENER ? (at >= 0) : (u64)prev;
            if (op == CB_VIEWER && at >= 0) wnd_post(wnd_get(h), WM_DRAWCLIPBOARD, (WPARAM)cb.owner, 0);
        } else {
            if (at >= 0) list[at] = NULL;
            r = 1;
        }
        break;
    }
    }
    W32_UNLOCK();
    return r;
}

/* ==== drag and drop broker ================================================ */
static struct {
    u32   id, src_tid;
    cfmt *fmts;                    /* the dragged data, rendered by the source */
    int   waiting;                 /* a DD_SEND is waiting for the target's answer */
    u32   target_tid;
    u64   reply;
    kevent_t ev;
} dd;
typedef struct dropblob { struct dropblob *next; u32 token, pid; u8 *data; u64 size; u64 when; } dropblob;
static dropblob *drops;
static u32 next_token = 0x5D000001;

static void dd_free_data(void)
{
    while (dd.fmts) { cfmt *c = dd.fmts; dd.fmts = c->next; kg_free(c->data); kg_free(c); }
}

static u64 k_DragDrop(int op, u64 a, u64 b, u64 c, u64 d)
{
    u64 r = 0;
    switch (op) {
    case DD_BEGIN: {
        wchar label[64];
        if (!a || ucopy_w(label, (const wchar *)a, 64) < 0) label[0] = 0;
        W32_LOCK();
        dd_free_data();
        dd.id++; dd.src_tid = current_tid();
        if (label[0]) wm_drag_image(label, 1, 0);
        r = dd.id;
        W32_UNLOCK();
        return r;
    }
    case DD_SETDATA: {
        if (c > CB_MAX_FORMAT) return 0;
        u8 *data = kg_alloc(c ? c : 1);
        if (!data) return 0;
        if (c && copy_from_user(data, (const void *)b, c) != 0) { kg_free(data); return 0; }
        W32_LOCK();
        cfmt *f = kg_zalloc(sizeof *f);
        if (f && dd.src_tid == current_tid()) {
            f->fmt = (UINT)a; f->data = data; f->size = c;
            cfmt **pp = &dd.fmts;
            while (*pp) pp = &(*pp)->next;
            *pp = f;
            r = 1;
        } else { kg_free(f); kg_free(data); }
        W32_UNLOCK();
        return r;
    }
    case DD_GETDATA: {
        W32_LOCK();
        cfmt *f = dd.fmts;
        while (f && f->fmt != (UINT)a) f = f->next;
        if (!f) { W32_UNLOCK(); return CBR_NONE; }
        u64 size = f->size;
        u8 *tmp = NULL;
        if (b && c >= size && size) { tmp = kg_alloc(size); if (tmp) memcpy(tmp, f->data, size); }
        W32_UNLOCK();
        if (tmp) { int bad = copy_to_user((void *)b, tmp, size) != 0; kg_free(tmp); if (bad) return CBR_NONE; }
        return size;
    }
    case DD_ENUM: {
        W32_LOCK();
        int i = (int)a;
        for (cfmt *f = dd.fmts; f; f = f->next) if (i-- == 0) { r = f->fmt; break; }
        W32_UNLOCK();
        return r;
    }
    case DD_SEND: {                                 /* (hwnd, op, keys | allowed << 32, x | y << 32) */
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        if (!w || w->tid == current_tid()) { W32_UNLOCK(); return 0; }
        int ddo = (int)b;
        u32 keys = (u32)c & 0xFF, allowed = (u32)(c >> 32) & 0xFFFF;
        int x = (int)(s32)(u32)d, y = (int)(s32)(u32)(d >> 32);
        dd.waiting = 1; dd.reply = 0; dd.target_tid = w->tid;
        kevent_reset(&dd.ev);
        wnd_post_sent(w, WM_PORTALS_DRAG, (WPARAM)(ddo | keys << 8 | (u64)allowed << 16), (LPARAM)((u32)(u16)x | (u64)(u16)y << 16));
        u64 end = kg_ms() + (ddo == DDO_DROP ? 8000 : 1000);
        while (dd.waiting && kg_ms() < end) {
            W32_UNLOCK();
            int k = kevent_wait(&dd.ev, 50);
            W32_LOCK();
            if (k < 0) break;
        }
        r = dd.waiting ? 0 : dd.reply;
        dd.waiting = 0;
        W32_UNLOCK();
        return r;
    }
    case DD_REPLY:
        W32_LOCK();
        if (dd.waiting && dd.target_tid == current_tid()) { dd.reply = a; dd.waiting = 0; kevent_set(&dd.ev); r = 1; }
        W32_UNLOCK();
        return r;
    case DD_DROPFILES: {                            /* (hwnd, x | y << 32, nc): WM_DROPFILES with the drag's CF_HDROP */
        W32_LOCK();
        wnd *w = wnd_get((HWND)a);
        cfmt *f = dd.fmts;
        while (f && f->fmt != CF_HDROP) f = f->next;
        if (!w || !f || f->size < 20) { W32_UNLOCK(); return 0; }
        dropblob *db = kg_zalloc(sizeof *db);
        u8 *data = db ? kg_alloc(f->size) : NULL;
        if (!data) { kg_free(db); W32_UNLOCK(); return 0; }
        memcpy(data, f->data, f->size);
        /* DROPFILES.pt in the target's client coordinates, fNC */
        int x = (int)(s32)(u32)b, y = (int)(s32)(u32)(b >> 32), cx, cy;
        wnd_client_screen(w, &cx, &cy);
        s32 pt[2] = { x - cx, y - cy };
        memcpy(data + 4, pt, 8);
        u32 nc = (u32)c; memcpy(data + 12, &nc, 4);
        db->token = next_token++; db->pid = w->pid; db->data = data; db->size = f->size; db->when = kg_ms();
        for (dropblob **pp = &drops; *pp; ) {        /* never taken in a minute: gone */
            if (kg_ms() - (*pp)->when > 60000) { dropblob *o = *pp; *pp = o->next; kg_free(o->data); kg_free(o); }
            else pp = &(*pp)->next;
        }
        db->next = drops; drops = db;
        wnd_post(w, WM_DROPFILES, db->token, 0);
        r = 1;
        W32_UNLOCK();
        return r;
    }
    case DD_TAKEFILES: {                            /* (token, buf, size) -> size; taken (freed) when the buffer is big enough */
        W32_LOCK();
        dropblob **pp = &drops;
        while (*pp && ((*pp)->token != (u32)a || (*pp)->pid != current_pid())) pp = &(*pp)->next;
        if (!*pp) { W32_UNLOCK(); return 0; }
        dropblob *db = *pp;
        r = db->size;
        if (b && c >= db->size) *pp = db->next; else db = NULL;
        W32_UNLOCK();
        if (db) {
            int bad = copy_to_user((void *)b, db->data, db->size) != 0;
            kg_free(db->data); kg_free(db);
            if (bad) return 0;
        }
        return r;
    }
    case DD_IMAGE: {
        wchar label[64];
        int has = c && ucopy_w(label, (const wchar *)c, 64) >= 0;
        W32_LOCK();
        wm_drag_image(has ? label : NULL, (int)a, (int)b);
        W32_UNLOCK();
        return 1;
    }
    case DD_END:
        W32_LOCK();
        wm_drag_image(NULL, 0, 0);
        dd.src_tid = 0;
        W32_UNLOCK();
        return 1;
    }
    return 0;
}

void clip_syscalls_register(void)
{
    kevent_init(&cb.render_ev, 0, 0);
    kevent_init(&dd.ev, 0, 0);
    ksyscall_register(NR_Clipboard, (ksyscall_fn)(void *)k_Clipboard);
    ksyscall_register(NR_DragDrop, (ksyscall_fn)(void *)k_DragDrop);
}
