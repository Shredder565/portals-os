/*
 * win32k.c - windows, window classes, message queues, painting, timers,
 * focus and activation: the kernel side of user32, reached through the
 * system calls 0x1000.. (see ../shared/w32.h). Like win32k.sys on Windows.
 *
 * Windows. A window is a `wnd` (gui.h). HWNDs are small numbers that index
 * a table, so a stale or bogus handle is detected instead of followed.
 * Top-level windows own a surface (their pixels, frame included); child
 * windows (controls) draw into their top-level window's surface, clipped to
 * their own client area and their parents'.
 *
 * Window procedures run in user mode, in the thread that owns the window:
 * the kernel never calls them. When the kernel itself has to "send" a
 * message (WM_SIZE while the user drags a border, WM_ACTIVATE, WM_SETFOCUS,
 * ...) it queues it as a sent message; the owner's GetMessage/PeekMessage
 * (user/user32.c) delivers those first, and user32 functions that cause
 * them deliver them before returning.
 *
 * Messages. One queue per thread. Input, posted messages and sent messages
 * go into it; WM_PAINT and WM_TIMER are made when it is otherwise empty, as
 * on Windows. GetMessage blocks on the queue's event.
 */
#include "gui.h"

spinlock_t w32_lock = SPINLOCK_INIT;
wnd *g_active, *g_focus, *g_capture;
u8 g_async_keys[256];

/* ==== small helpers ====================================================== */
int wstrlen(const wchar *s) { int n = 0; if (s) while (s[n]) n++; return n; }
void wstrcpyn(wchar *d, const wchar *s, int n)
{
    int i = 0;
    if (n <= 0) return;
    if (s) for (; s[i] && i < n - 1; i++) d[i] = s[i];
    d[i] = 0;
}
static wchar wlower(wchar c) { return (c >= 'A' && c <= 'Z') ? (wchar)(c + 32) : c; }
int wstricmp(const wchar *a, const wchar *b)
{
    for (;; a++, b++) {
        wchar x = wlower(*a), y = wlower(*b);
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
void a2w(const char *s, wchar *d, int n)
{
    if (n <= 0) return;
    if (!s) { d[0] = 0; return; }
    size_t k = utf8_to_utf16(s, strlen(s), d, (size_t)n - 1);
    d[k] = 0;
}
void w2a(const wchar *s, char *d, int n)
{
    if (n <= 0) return;
    if (!s) { d[0] = 0; return; }
    size_t k = utf16_to_utf8(s, (size_t)wstrlen(s), d, (size_t)n - 1);
    d[k] = 0;
}
wchar *wdup(const wchar *s)
{
    int n = wstrlen(s);
    wchar *d = kg_alloc((size_t)(n + 1) * 2);
    if (d) { memcpy(d, s, (size_t)n * 2); d[n] = 0; }
    return d;
}
/* copy a NUL-terminated wide string from user memory (at most n-1 characters) */
int ucopy_w(wchar *d, const wchar *s, int n)
{
    if (n <= 0) return -1;
    d[0] = 0;
    if (!s) return 0;
    int i = 0;
    for (; i < n - 1; i++) {
        if (((u64)(s + i) & 0xFFF) == 0 || i == 0) { if (!user_ok(s + i, 2, 0)) { d[i] = 0; return -1; } }
        if (!(d[i] = s[i])) return i;
    }
    d[i] = 0;
    return i;
}

/* ==== the window table =================================================== */
#define MAXWND 4096
#define HBASE 0x20000
static wnd *wtab[MAXWND];
static int wnext = 1;
#define DESKTOP_HWND ((HWND)(ULONG_PTR)0x10010)

wnd *wnd_get(HWND h)
{
    ULONG_PTR v = (ULONG_PTR)h;
    if (v < HBASE || (v - HBASE) % 4) return NULL;
    ULONG_PTR i = (v - HBASE) / 4;
    if (i >= MAXWND || !wtab[i] || wtab[i]->magic != WND_MAGIC || wtab[i]->hwnd != h) return NULL;
    return wtab[i];
}

static wnd *wnd_alloc(void)
{
    for (int k = 0; k < MAXWND; k++) {
        int i = (wnext + k) % MAXWND;
        if (i == 0 || wtab[i]) continue;
        wnd *w = kg_zalloc(sizeof(wnd));
        if (!w) return NULL;
        w->magic = WND_MAGIC;
        w->hwnd = (HWND)(ULONG_PTR)(HBASE + i * 4);
        wtab[i] = w;
        wnext = i + 1;
        return w;
    }
    return NULL;
}

wnd *wnd_top(wnd *w) { while (w && w->parent) w = w->parent; return w; }

int wnd_visible(wnd *w)
{
    for (; w; w = w->parent) {
        if (!(w->style & WS_VISIBLE)) return 0;
        if (!w->parent && w->minimized) return 0;
    }
    return 1;
}

void wnd_window_screen(wnd *w, int *x, int *y)
{
    if (!w->parent) { *x = w->x; *y = w->y; return; }
    int px, py;
    wnd_client_screen(w->parent, &px, &py);
    *x = px + w->x; *y = py + w->y;
}

void wnd_client_screen(wnd *w, int *x, int *y)
{
    wnd_window_screen(w, x, y);
    *x += w->ncl; *y += w->nct;
}

void wnd_origin_in_top(wnd *w, int *x, int *y)
{
    if (!w->parent) { *x = 0; *y = 0; return; }
    int px, py;
    wnd_origin_in_top(w->parent, &px, &py);
    *x = px + w->parent->ncl + w->x;
    *y = py + w->parent->nct + w->y;
}

rect_t wnd_client_clip_in_top(wnd *w)
{
    int x, y;
    wnd_origin_in_top(w, &x, &y);
    rect_t r = mkrect(x + w->ncl, y + w->nct, x + w->w - w->ncr, y + w->h - w->ncb);
    for (wnd *p = w->parent; p; p = p->parent) {
        int px, py;
        wnd_origin_in_top(p, &px, &py);
        r = r_and(r, mkrect(px + p->ncl, py + p->nct, px + p->w - p->ncr, py + p->h - p->ncb));
    }
    return r;
}

static int client_w(wnd *w) { return rmax(0, w->w - w->ncl - w->ncr); }
static int client_h(wnd *w) { return rmax(0, w->h - w->nct - w->ncb); }
static int is_child_of(wnd *w, wnd *parent) { for (; w; w = w->parent) if (w == parent) return 1; return 0; }

int wnd_min_track(wnd *w, int *minw, int *minh)
{
    *minw = w->minw > 0 ? w->minw : 140;
    *minh = w->minh > 0 ? w->minh : w->nct + 20;
    return 1;
}

/* ==== window classes ===================================================== */
static wclass *classes;
static u16 next_atom = 0xC000;

static wclass *class_find(const wchar *name, u32 pid)
{
    for (wclass *c = classes; c; c = c->next)
        if (c->pid == pid && !wstricmp(c->name, name)) return c;
    return NULL;
}
static wclass *class_by_atom(u16 atom, u32 pid)
{
    for (wclass *c = classes; c; c = c->next) if (c->pid == pid && c->atom == atom) return c;
    return NULL;
}

static u64 k_RegisterClass(const WNDCLASSEX_ *uwc, int unicode)
{
    WNDCLASSEX_ wc;
    if (!UOK(uwc, sizeof wc, 0)) return 0;
    memcpy(&wc, uwc, sizeof wc);
    if (!wc.lpfnWndProc || !wc.lpszClassName || IS_INTRES(wc.lpszClassName)) return 0;
    wchar name[64];
    if (unicode) { if (ucopy_w(name, wc.lpszClassName, 64) < 0) return 0; }
    else {
        char a[64];
        int i = 0;
        for (; i < 63; i++) { if (!UOK((const char *)wc.lpszClassName + i, 1, 0)) return 0; if (!(a[i] = ((const char *)wc.lpszClassName)[i])) break; }
        a[i] = 0;
        a2w(a, name, 64);
    }
    u32 pid = current_pid();
    W32_LOCK();
    if (class_find(name, pid)) { W32_UNLOCK(); return 0; }       /* ERROR_CLASS_ALREADY_EXISTS */
    wclass *c = kg_zalloc(sizeof *c);
    if (!c) { W32_UNLOCK(); return 0; }
    wstrcpyn(c->name, name, 64);
    c->pid = pid; c->atom = next_atom++;
    c->style = wc.style; c->proc = wc.lpfnWndProc; c->unicode = unicode;
    c->cls_extra = wc.cbClsExtra; c->wnd_extra = wc.cbWndExtra;
    c->inst = wc.hInstance; c->icon = wc.hIcon; c->icon_sm = wc.hIconSm;
    c->cursor = wc.hCursor; c->bg = wc.hbrBackground;
    c->next = classes; classes = c;
    u16 atom = c->atom;
    W32_UNLOCK();
    return atom;
}

static u64 k_UnregisterClass(const wchar *uname)
{
    wchar name[64];
    if (IS_INTRES(uname) || ucopy_w(name, uname, 64) < 0) return 0;
    u32 pid = current_pid();
    W32_LOCK();
    for (wclass **pp = &classes; *pp; pp = &(*pp)->next)
        if ((*pp)->pid == pid && !wstricmp((*pp)->name, name)) {
            wclass *c = *pp;
            for (int i = 1; i < MAXWND; i++) if (wtab[i] && wtab[i]->cls == c) { W32_UNLOCK(); return 0; }   /* in use */
            *pp = c->next; kg_free(c);
            W32_UNLOCK();
            return 1;
        }
    W32_UNLOCK();
    return 0;
}

static u64 k_GetClassInfo(const wchar *uname, WNDCLASSEX_ *out)
{
    wchar name[64];
    if (IS_INTRES(uname) || ucopy_w(name, uname, 64) < 0 || !UOK(out, sizeof *out, 1)) return 0;
    W32_LOCK();
    wclass *c = class_find(name, current_pid());
    if (c) {
        out->style = c->style; out->lpfnWndProc = c->proc; out->cbClsExtra = c->cls_extra; out->cbWndExtra = c->wnd_extra;
        out->hInstance = c->inst; out->hIcon = c->icon; out->hCursor = c->cursor; out->hbrBackground = c->bg;
        out->lpszMenuName = NULL; out->hIconSm = c->icon_sm;
    }
    W32_UNLOCK();
    return c ? (c->atom ? c->atom : 1) : 0;
}

/* ==== message queues ===================================================== */
typedef struct { HWND hwnd; UINT msg; WPARAM wp; LPARAM lp; DWORD time; POINT pt; int sent; u32 sender; } qmsg;      /* sender: a SendMessage that waits (sendrec), or 0 */
#define QCAP 512
typedef struct msgq {
    struct msgq *next;
    u32 tid, pid;
    qmsg ring[QCAP];
    u32 head, tail;
    int quit, quit_code;
    DWORD last_time;
    POINT last_pt;
    u8 keys[256];                 /* GetKeyState: the keyboard as the messages taken so far saw it */
    u16 dead;                     /* TranslateMessage: the dead key that waits for its letter */
    kevent_t ev;                  /* set when something arrives */
} msgq;
static msgq *queues;
static u32 queue_drops;

/* SendMessage to a window of another thread. The message goes to its queue as a sent one with the number of a record; the
 * sender waits (UM_WAIT) on its own queue's event, so that it can deliver messages sent to it meanwhile, as on Windows. */
typedef struct sendrec {
    struct sendrec *next;
    u32 id, from, to;                      /* threads */
    int state;                             /* 0 waiting, 1 answered, 2 the receiver is gone, 3 nobody waits any more */
    u64 result;
    u8 *data; u32 size;                    /* what came with it (kernel copy); then the answer */
    void *uback; u32 back;                 /* the sender's buffer for the answer */
} sendrec;
static sendrec *sends;
static u32 send_id;
static sendrec *send_find(u32 id) { sendrec *s = sends; while (s && s->id != id) s = s->next; return id ? s : NULL; }
static void send_free(sendrec *r) { for (sendrec **pp = &sends; *pp; pp = &(*pp)->next) if (*pp == r) { *pp = r->next; break; } kg_free(r->data); kg_free(r); }
static msgq *q_for(u32 tid, int create);
static void send_done(u32 id, int state, u64 result)
{
    sendrec *r = send_find(id);
    if (!r || r->state == 1 || r->state == 2) return;
    if (r->state == 3) { send_free(r); return; }
    r->state = state; r->result = result;
    msgq *q = q_for(r->from, 0);
    if (q) kevent_set(&q->ev);
}

static msgq *q_for(u32 tid, int create)
{
    for (msgq *q = queues; q; q = q->next) if (q->tid == tid) return q;
    if (!create) return NULL;
    msgq *q = kg_zalloc(sizeof *q);
    if (!q) return NULL;
    q->tid = tid;
    kevent_init(&q->ev, 0, 0);
    q->next = queues; queues = q;
    return q;
}

void queue_post(u32 tid, HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, int sent)
{
    msgq *q = q_for(tid, 1);
    if (!q) return;
    if (msg == WM_MOUSEMOVE && q->head != q->tail) {          /* merge mouse moves */
        qmsg *last = &q->ring[(q->head - 1) % QCAP];
        if (last->msg == WM_MOUSEMOVE && last->hwnd == hwnd) { last->wp = wp; last->lp = lp; last->pt.x = g_mouse_x; last->pt.y = g_mouse_y; return; }
    }
    if (q->head - q->tail >= QCAP) { if (!queue_drops++) kg_log("[gui] message queue of thread %u full: dropping messages\n", tid); return; }
    qmsg *m = &q->ring[q->head % QCAP];
    m->hwnd = hwnd; m->msg = msg; m->wp = wp; m->lp = lp; m->sent = sent; m->sender = 0;
    m->time = (DWORD)kg_ms(); m->pt.x = g_mouse_x; m->pt.y = g_mouse_y;
    q->head++;
    kevent_set(&q->ev);
}

void wnd_post(wnd *w, UINT msg, WPARAM wp, LPARAM lp) { queue_post(w->tid, w->hwnd, msg, wp, lp, 0); }
void wnd_post_sent(wnd *w, UINT msg, WPARAM wp, LPARAM lp) { if (w && !w->destroying) queue_post(w->tid, w->hwnd, msg, wp, lp, 1); }

static int matches(const qmsg *m, HWND hwnd, UINT lo, UINT hi)
{
    if (hwnd && hwnd != (HWND)-1) {
        wnd *f = wnd_get(hwnd), *w = wnd_get(m->hwnd);
        if (!f || !w || !is_child_of(w, f)) return 0;
    }
    if (hwnd == (HWND)-1 && m->hwnd) return 0;
    if (lo || hi) { if (m->msg < lo || m->msg > hi) return 0; }
    return 1;
}

static void q_remove_at(msgq *q, u32 i)
{
    for (u32 j = i; j + 1 != q->head; j++) q->ring[j % QCAP] = q->ring[(j + 1) % QCAP];
    q->head--;
}

/* ==== timers ============================================================= */
typedef struct { u32 tid; HWND hwnd; UINT_PTR id; UINT interval; u64 next; TIMERPROC proc; int used; } utimer;
#define MAXTIMERS 256
static utimer timers[MAXTIMERS];
static UINT_PTR next_timer_id = 0x7F00;

static u64 k_Timer(int op, HWND h, UINT_PTR id, UINT ms, TIMERPROC proc)
{
    u64 r = 0;
    W32_LOCK();
    if (op == 1) {
        for (int i = 0; i < MAXTIMERS; i++)
            if (timers[i].used && timers[i].hwnd == h && timers[i].id == id && (h || timers[i].tid == current_tid())) { timers[i].used = 0; r = 1; break; }
        W32_UNLOCK();
        return r;
    }
    wnd *w = wnd_get(h);
    if (h && !w) { W32_UNLOCK(); return 0; }
    if (ms < 10) ms = 10;
    if (ms > 0x7FFFFFFF) ms = 0x7FFFFFFF;
    utimer *t = NULL;
    if (h) for (int i = 0; i < MAXTIMERS; i++) if (timers[i].used && timers[i].hwnd == h && timers[i].id == id) { t = &timers[i]; break; }
    if (!t) for (int i = 0; i < MAXTIMERS; i++) if (!timers[i].used) { t = &timers[i]; break; }
    if (t) {
        if (!h) id = next_timer_id++;
        t->used = 1; t->tid = w ? w->tid : current_tid(); t->hwnd = h; t->id = id; t->interval = ms; t->proc = proc;
        t->next = kg_ms() + ms;
        r = id ? id : 1;
        msgq *q = q_for(t->tid, 0);
        if (q) kevent_set(&q->ev);              /* a GetMessage waiting must learn the new deadline */
    }
    W32_UNLOCK();
    return r;
}

static int timer_due(u32 tid, MSG *m, HWND hwnd, UINT lo, UINT hi, int remove, u64 *next_due)
{
    if ((lo || hi) && (WM_TIMER < lo || WM_TIMER > hi)) return 0;
    u64 now = kg_ms();
    for (int i = 0; i < MAXTIMERS; i++) {
        utimer *t = &timers[i];
        if (!t->used || t->tid != tid) continue;
        if (t->hwnd && !wnd_get(t->hwnd)) { t->used = 0; continue; }
        if (now < t->next) { if (next_due && t->next - now < *next_due) *next_due = t->next - now; continue; }
        if (hwnd && hwnd != (HWND)-1) { wnd *w = wnd_get(t->hwnd), *f = wnd_get(hwnd); if (!w || !f || !is_child_of(w, f)) continue; }
        m->hwnd = t->hwnd; m->message = WM_TIMER; m->wParam = t->id; m->lParam = (LPARAM)t->proc;
        m->time = (DWORD)now; m->pt.x = g_mouse_x; m->pt.y = g_mouse_y;
        if (remove) t->next = now + t->interval;
        return 1;
    }
    return 0;
}

/* ==== painting =========================================================== */
static wnd *find_paint(wnd *w, u32 tid, HWND filter)
{
    if (!(w->style & WS_VISIBLE)) return NULL;
    if (w->tid == tid && (w->upd.n || w->intpaint) && !w->destroying) {
        if (!filter || filter == (HWND)-1) return w;
        wnd *f = wnd_get(filter);
        if (f && is_child_of(w, f)) return w;
    }
    /* from the top of the z-order down, as Windows does: a sibling below that has no WS_CLIPSIBLINGS paints later, over the ones above
     * (setup programs lay a page over the parts of their window that way) */
    for (wnd *c = w->child; c; c = c->next) { wnd *r = find_paint(c, tid, filter); if (r) return r; }
    return NULL;
}

static wnd *paint_pending(u32 tid, HWND filter)
{
    for (wnd *t = g_ztop; t; t = t->znext) {
        if (t->minimized) continue;
        wnd *r = find_paint(t, tid, filter);
        if (r) return r;
    }
    /* windows not in the z-order (no screen) */
    return NULL;
}

int user_paint_pending(void)
{
    for (wnd *t = g_ztop; t; t = t->znext) if (!t->minimized && find_paint(t, t->tid, NULL)) return 1;
    return 0;
}

static void wake_painter(wnd *w) { msgq *q = q_for(w->tid, 0); if (q) kevent_set(&q->ev); }

/* kids: 0 the children too unless the window has WS_CLIPCHILDREN, 1 all of them (RDW_ALLCHILDREN), 2 none (RDW_NOCHILDREN) */
static void inval(wnd *w, const rgn_t *r, int erase, int kids)
{
    if (!w || w->destroying) return;
    const rect_t full = mkrect(0, 0, client_w(w), client_h(w));
    rgn_t a = { 0, 0, NULL };
    if (r ? rgn_op_rect(&a, r, full, RGN_AND_) : rgn_rect(&a, full)) return;
    if (!a.n) return;
    if (rgn_op(&w->upd, &w->upd, &a, RGN_OR_)) rgn_rect(&w->upd, full);
    if (erase) w->erase = 1;
    wake_painter(w);
    /* the parent paints over its children (no WS_CLIPCHILDREN): they paint again after it */
    if (kids != 2 && (kids == 1 || !(w->style & WS_CLIPCHILDREN))) for (wnd *c = w->child; c; c = c->next) {
        if (!(c->style & WS_VISIBLE)) continue;
        rgn_t cr = { 0, 0, NULL };
        if (!rgn_op_rect(&cr, &a, mkrect(c->x, c->y, c->x + c->w, c->y + c->h), RGN_AND_) && cr.n) {
            rgn_offset(&cr, -c->x - c->ncl, -c->y - c->nct);
            inval(c, &cr, 1, kids);
            c->created |= 2;                     /* its border must be drawn again too */
        }
        rgn_free(&cr);
    }
    rgn_free(&a);
}
void wnd_invalidate_rgn(wnd *w, const rgn_t *r, int erase) { inval(w, r, erase, 0); }
void wnd_invalidate(wnd *w, const rect_t *r, int erase)
{
    rect_t k = r ? *r : mkrect(0, 0, 0, 0);
    const rgn_t q = { r_empty(&k) ? 0 : 1, 0, &k };
    if (!r || q.n) inval(w, r ? &q : NULL, erase, 0);
}
static void validate(wnd *w, const rgn_t *r, int kids)
{
    if (!r) rgn_free(&w->upd); else if (w->upd.n) rgn_op(&w->upd, &w->upd, r, RGN_DIFF_);
    if (!w->upd.n) w->erase = 0;
    if (kids == 2 || (kids == 0 && (w->style & WS_CLIPCHILDREN))) return;
    for (wnd *c = w->child; c; c = c->next) {
        rgn_t cr = { 0, 0, NULL };
        if (!r) validate(c, NULL, kids);
        else if (!rgn_copy(&cr, r)) { rgn_offset(&cr, -c->x - c->ncl, -c->y - c->nct); validate(c, &cr, kids); }
        rgn_free(&cr);
    }
}

/* SW_SCROLLCHILDREN: the children that touch the rectangle move with it (their pixels were moved already) */
void wnd_scroll_children(wnd *w, const rect_t *r, int dx, int dy)
{
    for (wnd *c = w->child; c; c = c->next) {
        const rect_t cr = mkrect(c->x, c->y, c->x + c->w, c->y + c->h), k = r ? r_and(cr, *r) : cr;
        if (r && r_empty(&k)) continue;
        c->x += dx; c->y += dy;
        wnd_post_sent(c, WM_MOVE, 0, ((LPARAM)(u16)(c->y + c->nct) << 16) | (u16)(c->x + c->ncl));
    }
}

/* a child went away from r (its parent's client coordinates) or changed its place in the z-order: what is there now
 * draws again. With WS_CLIPCHILDREN the parent does not take its children along. */
static void wnd_expose(wnd *parent, rect_t r)
{
    wnd_invalidate(parent, &r, 1);
    if (!(parent->style & WS_CLIPCHILDREN)) return;
    for (wnd *c = parent->child; c; c = c->next) {
        if (!(c->style & WS_VISIBLE)) continue;
        rect_t cr = r_and(r, mkrect(c->x, c->y, c->x + c->w, c->y + c->h));
        if (r_empty(&cr)) continue;
        cr = r_off(cr, -c->x - c->ncl, -c->y - c->nct);
        wnd_expose(c, cr);
        c->created |= 2;
    }
}

/* SetWindowPos of a child: after = HWND_TOP (0), HWND_BOTTOM (1) or the sibling it goes behind */
static void child_zorder(wnd *w, HWND after)
{
    wnd **head = &w->parent->child, **pp = head, *a = NULL;
    if (after == (HWND)1) ;
    else if (after && after != (HWND)-1 && after != (HWND)-2) { a = wnd_get(after); if (!a || a == w || a->parent != w->parent) return; }
    while (*pp && *pp != w) pp = &(*pp)->next;
    wnd *before = w->next;
    if (*pp) *pp = w->next;
    wnd **at = head;
    if (after == (HWND)1) while (*at) at = &(*at)->next;
    else if (a) at = &a->next;
    w->next = *at; *at = w;
    if (w->next != before && (w->style & WS_VISIBLE)) wnd_expose(w->parent, mkrect(w->x, w->y, w->x + w->w, w->y + w->h));
}

static u64 k_Invalidate(int op, HWND h, RECT *ur, BOOL erase)
{
    rect_t r;
    int has_r = 0;
    if (ur && op != 2) { if (!UOK(ur, sizeof r, 0)) return 0; memcpy(&r, ur, sizeof r); has_r = 1; }
    W32_LOCK();
    u64 res = 1;
    wnd *w = wnd_get(h);
    if (op == 0) {
        if (!h) { for (int i = 1; i < MAXWND; i++) if (wtab[i] && wtab[i]->pid == current_pid()) wnd_invalidate(wtab[i], NULL, erase); }
        else if (w) wnd_invalidate(w, has_r ? &r : NULL, erase);
        else res = 0;
    } else if (op == 1) {
        const rgn_t q = { has_r && !r_empty(&r) ? 1 : 0, 0, &r };
        if (!w) res = 0;
        else validate(w, has_r ? &q : NULL, 2);
    } else {
        if (!w) res = 0;
        else {
            res = w->upd.n != 0;
            const rect_t b = rgn_box(&w->upd);
            if (ur && UOK(ur, sizeof(RECT), 1)) memcpy(ur, &b, sizeof(RECT));
        }
    }
    W32_UNLOCK();
    return res;
}

/* NR_Region: regions of windows (lock held) */
u64 wnd_region_op(int op, HWND h, HRGN rg, int c, int d)
{
    (void)d;
    wnd *w = wnd_get(h);
    rgn_t q = { 0, 0, NULL };
    u64 r = 0;
    if (!w) return 0;
    switch (op) {
    case RG_UPDATE: r = gdi_rgn_put(rg, &w->upd) ? 0 : (u64)rgn_type(&w->upd); break;
    case RG_REDRAW: {
        const int kids = c & 0x80 ? 1 : c & 0x40 ? 2 : 0;
        if (rg && gdi_rgn_take(rg, &q)) return 0;
        if (c & 1) { inval(w, rg ? &q : NULL, (c & 4) != 0, kids); if (c & 0x400) wm_paint_nc(w); }
        else if (c & 8) { validate(w, rg ? &q : NULL, kids); if (c & 0x20) w->erase = 0; }
        if (c & 2) { w->intpaint = 1; wake_painter(w); }
        else if (c & 0x10) w->intpaint = 0;
        r = 1;
        break;
    }
    case RG_SETWINDOW: {
        extern int uipi_allows(wnd *w, UINT msg);
        if (!uipi_allows(w, 0xFFFFFFFFu) || (rg && gdi_rgn_take(rg, &q))) return 0;
        rgn_t *n = rg ? kg_alloc(sizeof *n) : NULL;
        if (rg && !n) { rgn_free(&q); return 0; }
        if (n) *n = q;
        if (w->rgn) { rgn_free(w->rgn); kg_free(w->rgn); }
        w->rgn = n;
        if (!w->parent) wm_dirty_window(w);
        else if (c && (w->style & WS_VISIBLE)) { wnd_expose(w->parent, mkrect(w->x, w->y, w->x + w->w, w->y + w->h)); wnd_invalidate(w, NULL, 1); }
        return 1;
    }
    case RG_GETWINDOW: r = w->rgn && !gdi_rgn_put(rg, w->rgn) ? (u64)rgn_type(w->rgn) : 0; break;
    }
    rgn_free(&q);
    return r;
}

static u64 k_BeginPaint(HWND h, PAINTSTRUCT *ups)
{
    if (!UOK(ups, sizeof(PAINTSTRUCT), 1)) return 0;
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w) { W32_UNLOCK(); return 0; }
    const rect_t upd = rgn_box(&w->upd);
    int erase = w->erase;
    HDC dc = gdi_window_dc(w, 1, &w->upd);
    if (dc) w->erase = 0;
    w->intpaint = 0;
    W32_UNLOCK();
    memset(ups, 0, sizeof *ups);
    ups->hdc = dc;
    memcpy(&ups->rcPaint, &upd, sizeof(RECT));
    ups->fErase = erase;                  /* user mode sends WM_ERASEBKGND and fixes fErase */
    return (u64)dc;
}

static u64 k_EndPaint(HWND h, const PAINTSTRUCT *ups)
{
    PAINTSTRUCT ps;
    if (!UOK(ups, sizeof ps, 0)) return 0;
    memcpy(&ps, ups, sizeof ps);
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (ps.hdc) gdi_release_window_dc(ps.hdc);
    if (w) for (wnd *c = w->child; c; c = c->next)
        if ((c->created & 2) && (c->ncl || c->ncr || c->ncb)) { c->created &= ~2; wm_paint_nc(c); }
    W32_UNLOCK();
    return 1;
}

/* ==== creating and destroying windows ==================================== */
static int cascade;

static u64 k_CreateWindow(const cw_args *ua)
{
    cw_args a;
    if (!UOK(ua, sizeof a, 0)) return 0;
    memcpy(&a, ua, sizeof a);
    wchar clsname[64], *title = kg_alloc(512 * 2);
    if (!title) return 0;
    if (ucopy_w(title, a.title, 512) < 0) title[0] = 0;
    if (!IS_INTRES(a.cls) && ucopy_w(clsname, a.cls, 64) < 0) { kg_free(title); return 0; }
    u32 pid = current_pid(), tid = current_tid();
    W32_LOCK();
    wclass *c = IS_INTRES(a.cls) ? class_by_atom((u16)(ULONG_PTR)a.cls, pid) : class_find(clsname, pid);
    if (!c) {
        char n[64];
        if (IS_INTRES(a.cls)) fmt_snprintf(n, sizeof n, "#%u", (unsigned)(ULONG_PTR)a.cls); else w2a(clsname, n, sizeof n);
        W32_UNLOCK();
        kg_log("[gui] CreateWindowEx: unknown class \"%s\"\n", n);
        kg_free(title);
        return 0;
    }
    DWORD style = a.style;
    wnd *parent = NULL, *ownerw = NULL;
    if (style & WS_CHILD) {
        parent = wnd_get(a.parent);
        if (!parent) { W32_UNLOCK(); kg_free(title); return 0; }
    } else if (a.parent && a.parent != DESKTOP_HWND) ownerw = wnd_top(wnd_get(a.parent));
    /* HWND_MESSAGE: a window that only receives messages (COM's apartment window, win32/ole32/user/remote.c).
     * It is not on the desktop, so a console program that makes one does not bring the desktop up. */
    int msgonly = !(style & WS_CHILD) && a.parent == (HWND)(LONG_PTR)-3;
    if (!(style & WS_CHILD) && !msgonly) {
        if (!(style & WS_POPUP)) style |= WS_CAPTION | WS_CLIPSIBLINGS;    /* overlapped windows always have a caption */
        if ((style & WS_VISIBLE) || a.cx || a.cy) gui_enter();  /* a hidden window without a size only receives messages (Tcl, libraries): no desktop for it */
    }
    wnd *w = wnd_alloc();
    if (!w) { W32_UNLOCK(); kg_free(title); return 0; }
    w->cls = c; w->proc = c->proc; w->unicode = c->unicode;
    w->tid = tid; w->pid = pid; w->style = style & ~WS_VISIBLE; w->exstyle = a.ex;
    w->parent = parent; w->owner_wnd = ownerw;
    w->msgonly = msgonly;
    w->id = (ULONG_PTR)a.menu; w->inst = a.inst;
    if (c->wnd_extra > 0) { w->cbextra = c->wnd_extra; w->extra = kg_zalloc((size_t)c->wnd_extra + 8); }
    nc_metrics(w->style, a.ex, parent != NULL, &w->ncl, &w->nct, &w->ncr, &w->ncb);
    w->sb[0][SBI_MAX] = w->sb[1][SBI_MAX] = 100;      /* standard scroll bars: range 0..100 like Windows */
    w->text = wdup(title);
    kg_free(title);
    int x = a.x, y = a.y, cx = a.cx, cy = a.cy;
    if (!parent) {
        rect_t wa;
        wm_work_area(&wa);
        int defpos = x == CW_USEDEFAULT;
        if (x == CW_USEDEFAULT) { x = 80 + (cascade % 8) * 32; y = 50 + (cascade % 8) * 32; cascade++; }
        if (y == CW_USEDEFAULT) y = 50;
        if (cx == CW_USEDEFAULT) { cx = rmin(720, wa.r - x - 20); cy = (cy == CW_USEDEFAULT) ? rmin(500, wa.b - y - 20) : cy; }
        if (cy == CW_USEDEFAULT) cy = rmin(500, wa.b - y - 20);
        if (defpos) {                                     /* a default position never puts a window that fits past the work area */
            if (x + cx > wa.r - 8 && cx <= wa.r - wa.l) x = wa.r - 8 - cx < wa.l ? wa.l : wa.r - 8 - cx;
            if (y + cy > wa.b - 8 && cy <= wa.b - wa.t) y = wa.b - 8 - cy < wa.t ? wa.t : wa.b - 8 - cy;
        }
    } else {
        if (x == CW_USEDEFAULT) x = 0;
        if (y == CW_USEDEFAULT) y = 0;
        if (cx == CW_USEDEFAULT) cx = 100;
        if (cy == CW_USEDEFAULT) cy = 30;
    }
    w->x = x; w->y = y; w->w = rmax(cx, 0); w->h = rmax(cy, 0);
    if (parent) {                             /* new children go below their older siblings */
        wnd **pp = &parent->child;
        while (*pp) pp = &(*pp)->next;
        *pp = w;
    } else if (!msgonly) wm_window_added(w);
    HWND h = w->hwnd;
    if (msgonly) { W32_UNLOCK(); return (u64)h; }
    if (!parent) {
        char t[64], cn[40];
        w2a(w->text, t, sizeof t);
        w2a(c->name, cn, sizeof cn);
        W32_UNLOCK();
        kg_log("[gui] window %p \"%s\" (class %s, process %u) at %d,%d size %dx%d, client at %d,%d\n", h, t, cn, pid,
               x, y, cx, cy, x + w->ncl, y + w->nct);
        return (u64)h;
    }
    W32_UNLOCK();
    return (u64)h;
}

static void activate_next(wnd *except)
{
    for (wnd *t = g_ztop; t; t = t->znext)
        if (t != except && (t->style & WS_VISIBLE) && !t->minimized && !(t->style & WS_DISABLED) &&
            !(t->exstyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && t != shell_desktop_window() &&
            (!except || t->pid == except->pid)) { wnd_activate(t, WA_ACTIVE); return; }
    for (wnd *t = g_ztop; t; t = t->znext)
        if (t != except && (t->style & WS_VISIBLE) && !t->minimized && !(t->style & WS_DISABLED) &&
            !(t->exstyle & WS_EX_NOACTIVATE)) { wnd_activate(t, WA_ACTIVE); return; }
    wnd_activate(NULL, 0);
}

typedef struct prop { struct prop *next; HWND h; wchar name[32]; HANDLE v; } prop;
static prop *props;

void wm_forget(wnd *w);

/* UIPI (uipi.c): may the calling process send msg to / change a window of a process with a higher
 * integrity level? UIPI_CHANGE: anything that alters the window. */
int uipi_allows(wnd *w, UINT msg);
int uipi_allows_pid(u32 pid, UINT msg);
void uipi_window_gone(HWND h);
#define UIPI_CHANGE 0xFFFFFFFFu

static void free_window(wnd *w)
{
    ULONG_PTR i = ((ULONG_PTR)w->hwnd - HBASE) / 4;
    wm_forget(w);
    clip_window_destroyed(w);
    if (!w->parent) shell_window_gone(w);
    uipi_window_gone(w->hwnd);
    share_window_gone(w);
    if (g_focus == w) g_focus = NULL;
    if (g_capture == w) g_capture = NULL;
    if (g_active == w) g_active = NULL;
    for (int k = 0; k < MAXTIMERS; k++) if (timers[k].used && timers[k].hwnd == w->hwnd) timers[k].used = 0;
    for (prop **pp = &props; *pp; ) { if ((*pp)->h == w->hwnd) { prop *p = *pp; *pp = p->next; kg_free(p); } else pp = &(*pp)->next; }
    kg_free(w->text);
    kg_free(w->icon_px);
    kg_free(w->extra);
    kg_free(w->menu_items);
    rgn_free(&w->upd);
    if (w->rgn) { rgn_free(w->rgn); kg_free(w->rgn); }
    w->magic = 0;
    wtab[i] = NULL;
    kg_free(w);
}

static void destroy_rec(wnd *w)
{
    w->destroying = 1;
    while (w->child) destroy_rec(w->child);
    if (w->parent)
        for (wnd **pp = &w->parent->child; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
    free_window(w);
}

void wnd_destroy(wnd *w)
{
    if (!w || w->destroying) return;
    for (int i = 1; i < MAXWND; i++) if (wtab[i] && wtab[i]->owner_wnd == w && !wtab[i]->parent) wnd_destroy(wtab[i]);
    if (!wnd_get(w->hwnd)) return;
    int was_active = (w == g_active);
    wm_dirty_window(w);
    if (g_focus && is_child_of(g_focus, w)) g_focus = NULL;
    if (g_capture && is_child_of(g_capture, w)) g_capture = NULL;
    if (w == g_active) g_active = NULL;
    if (w->parent) {
        wnd *p = w->parent;
        rect_t r = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
        wm_window_removed(w);
        destroy_rec(w);
        wnd_expose(p, r);
        return;
    }
    if (w->msgonly) { wm_forget(w); destroy_rec(w); return; }
    wm_window_removed(w);
    destroy_rec(w);
    if (was_active) activate_next(NULL);
}

static u64 k_DestroyWindow(HWND h)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (w && !uipi_allows(w, UIPI_CHANGE)) w = NULL;
    if (w) wnd_destroy(w);
    W32_UNLOCK();
    return w != NULL;
}

/* A thread ended (and maybe its process): its windows, timers and queue go. */
void user_thread_exit(u32 tid, u32 pid, int last)
{
    for (int pass = 0; pass < 2; pass++)
        for (int i = 1; i < MAXWND; i++)
            if (wtab[i] && (wtab[i]->tid == tid || (last && wtab[i]->pid == pid)) && (pass || !wtab[i]->parent)) wnd_destroy(wtab[i]);
    for (int k = 0; k < MAXTIMERS; k++) if (timers[k].tid == tid) timers[k].used = 0;
    clip_thread_exit(tid, pid);
    shell_thread_exit(tid);
    for (msgq **pp = &queues; *pp; ) {
        if ((*pp)->tid == tid) {
            msgq *q = *pp;
            *pp = q->next;
            for (sendrec *s = sends, *n; s; s = n) { n = s->next; if (s->from == tid) { if (s->state == 0) s->state = 3; else send_free(s); } }
            for (sendrec *s = sends, *n; s; s = n) { n = s->next; if (s->to == tid) send_done(s->id, 2, 0); }
            kg_free(q);
        }
        else pp = &(*pp)->next;
    }
    if (last) {
        for (wclass **pp = &classes; *pp; ) {
            if ((*pp)->pid == pid) { wclass *c = *pp; *pp = c->next; kg_free(c); }
            else pp = &(*pp)->next;
        }
        gdi_process_exit(pid);
        um_process_gone(pid);
        font_process_exit(pid);
    }
    if (g_capture && g_capture->tid == tid) g_capture = NULL;
    if (!g_active) activate_next(NULL);
}

/* ==== showing, moving, sizing ============================================ */
static void send_size(wnd *w)
{
    WPARAM t = w->minimized ? SIZE_MINIMIZED : w->maximized ? SIZE_MAXIMIZED : SIZE_RESTORED;
    wnd_post_sent(w, WM_SIZE, t, ((LPARAM)(u16)client_h(w) << 16) | (u16)client_w(w));
}

void wnd_set_pos(wnd *w, int x, int y, int cx, int cy, int move, int size)
{
    if (!move) { x = w->x; y = w->y; }
    if (!size) { cx = w->w; cy = w->h; }
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    int moved = x != w->x || y != w->y, sized = cx != w->w || cy != w->h;
    if (!moved && !sized) return;
    if (w->parent) {
        rect_t old = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
        w->x = x; w->y = y; w->w = cx; w->h = cy;
        if (w->style & WS_VISIBLE) wnd_expose(w->parent, old);
        wnd_expose(w, mkrect(0, 0, client_w(w), client_h(w)));
        w->created |= 2;
    } else {
        wm_dirty_window(w);
        w->x = x; w->y = y; w->w = cx; w->h = cy;
        if (sized) { wm_window_resized(w); wm_paint_nc(w); wnd_invalidate(w, NULL, 1); }
        wm_dirty_window(w);
    }
    if (moved) wnd_post_sent(w, WM_MOVE, 0, ((LPARAM)(u16)(w->y + (w->parent ? 0 : w->nct)) << 16) | (u16)(w->x + (w->parent ? 0 : w->ncl)));
    if (sized) send_size(w);
}

void wnd_show(wnd *w, int cmd)
{
    int was = (w->style & WS_VISIBLE) != 0;
    if (cmd == SW_HIDE) {
        if (!was) return;
        wnd_post_sent(w, WM_SHOWWINDOW, FALSE, 0);
        wm_dirty_window(w);
        w->style &= ~WS_VISIBLE;
        if (w->parent) wnd_expose(w->parent, mkrect(w->x, w->y, w->x + w->w, w->y + w->h));
        else { if (w == g_active) activate_next(w); wm_window_changed(w); }
        if (g_focus && is_child_of(g_focus, w)) wnd_set_focus(w->parent ? w->parent : NULL);
        return;
    }
    if (!was) wnd_post_sent(w, WM_SHOWWINDOW, TRUE, 0);
    if (!w->parent && !w->msgonly) gui_enter();
    w->style |= WS_VISIBLE;
    if (w->parent) {
        if (!was) { wnd_expose(w, mkrect(0, 0, client_w(w), client_h(w))); w->created |= 2; }
        return;
    }
    rect_t wa;
    wm_work_area(&wa);
    switch (cmd) {
    case SW_MINIMIZE: case SW_SHOWMINIMIZED: case SW_SHOWMINNOACTIVE:
        if (!w->minimized) {
            wm_dirty_window(w);
            w->minimized = 1;
            send_size(w);
            if (w == g_active) activate_next(w);
        }
        break;
    case SW_SHOWMAXIMIZED:
        if (w->minimized) w->minimized = 0;
        if (!w->maximized) {
            w->restore = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
            w->maximized = 1;
            wm_dirty_window(w);
            w->x = wa.l; w->y = wa.t; w->w = wa.r - wa.l; w->h = wa.b - wa.t;
            wm_window_resized(w);
            wnd_invalidate(w, NULL, 1);
            send_size(w);
        }
        wnd_activate(w, WA_ACTIVE);
        break;
    case SW_RESTORE:
        if (w->minimized) { w->minimized = 0; send_size(w); wnd_invalidate(w, NULL, 0); }
        else if (w->maximized) {
            w->maximized = 0;
            wm_dirty_window(w);
            w->x = w->restore.l; w->y = w->restore.t; w->w = w->restore.r - w->restore.l; w->h = w->restore.b - w->restore.t;
            wm_window_resized(w);
            wnd_invalidate(w, NULL, 1);
            send_size(w);
        }
        wnd_activate(w, WA_ACTIVE);
        break;
    case SW_SHOWNA: case SW_SHOWNOACTIVATE:
        w->minimized = 0;
        break;
    default:
        if (w->minimized) { w->minimized = 0; send_size(w); }
        if (!(w->exstyle & WS_EX_NOACTIVATE)) wnd_activate(w, WA_ACTIVE);
        break;
    }
    if (!was) wnd_invalidate(w, NULL, 1);
    wm_paint_nc(w);
    wm_dirty_window(w);
    wm_window_changed(w);
}

static u64 k_ShowWindow(HWND h, int cmd)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w || !uipi_allows(w, UIPI_CHANGE)) { W32_UNLOCK(); return 0; }
    BOOL was = (w->style & WS_VISIBLE) != 0;
    if (cmd == SW_SHOWDEFAULT || cmd == SW_SHOWNORMAL) cmd = w->maximized ? SW_RESTORE : SW_SHOW;
    if (cmd == SW_MAXIMIZE) cmd = SW_SHOWMAXIMIZED;
    wnd_show(w, cmd);
    W32_UNLOCK();
    return was;
}

#define SWP_NOSIZE 1
#define SWP_NOMOVE 2
#define SWP_NOZORDER 4
#define SWP_NOACTIVATE 0x10
#define SWP_FRAMECHANGED 0x20
#define SWP_SHOWWINDOW 0x40
#define SWP_HIDEWINDOW 0x80
static u64 k_SetWindowPos(HWND h, HWND after, u64 xy, u64 cxcy, UINT flags)
{
    int x = (int)(u32)xy, y = (int)(u32)(xy >> 32), cx = (int)(u32)cxcy, cy = (int)(u32)(cxcy >> 32);
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w || !uipi_allows(w, UIPI_CHANGE)) { W32_UNLOCK(); return 0; }
    if (flags & SWP_FRAMECHANGED) {
        if (!w->nc_custom) {
            nc_metrics(w->style, w->exstyle, w->parent != NULL, &w->ncl, &w->nct, &w->ncr, &w->ncb);
            if (w->menu_h) w->nct += w->menu_h;
        }
        wm_paint_nc(w); wnd_invalidate(w, NULL, 1);
    }
    wnd_set_pos(w, x, y, cx, cy, !(flags & SWP_NOMOVE), !(flags & SWP_NOSIZE));
    if (!(flags & SWP_NOZORDER) && w->parent) child_zorder(w, after);
    else if (!(flags & SWP_NOZORDER)) {
        if (after == (HWND)-1) w->exstyle |= WS_EX_TOPMOST;
        else if (after == (HWND)-2) w->exstyle &= ~WS_EX_TOPMOST;
        if (after != (HWND)1) wm_raise(w);
    }
    if (flags & SWP_SHOWWINDOW) wnd_show(w, (flags & SWP_NOACTIVATE) ? SW_SHOWNA : SW_SHOW);
    if (flags & SWP_HIDEWINDOW) wnd_show(w, SW_HIDE);
    W32_UNLOCK();
    return 1;
}

/* ==== activation and focus =============================================== */
void wnd_set_focus(wnd *w)
{
    if (w == g_focus) return;
    wnd *old = g_focus;
    g_focus = w;
    if (old && wnd_get(old->hwnd)) { wnd_post_sent(old, WM_KILLFOCUS, (WPARAM)(w ? w->hwnd : NULL), 0); if (old->ncl && old->parent) wm_paint_nc(old); }
    if (w) { wnd_post_sent(w, WM_SETFOCUS, (WPARAM)(old ? old->hwnd : NULL), 0); if (w->ncl && w->parent) wm_paint_nc(w); }
}

void wnd_activate(wnd *w, int how)
{
    if (w) w = wnd_top(w);
    if (w == g_active) { if (w) { wm_raise(w); wm_window_changed(w); } return; }
    wnd *old = g_active;
    g_active = w;
    if (old && wnd_get(old->hwnd)) {
        wnd_post_sent(old, WM_NCACTIVATE, FALSE, 0);
        wnd_post_sent(old, WM_ACTIVATE, WA_INACTIVE, (LPARAM)(w ? w->hwnd : NULL));
        wm_paint_nc(old);
        wm_dirty_window(old);
    }
    if (!w) { wnd_set_focus(NULL); shell_window_activated(NULL); return; }
    wm_raise(w);
    wnd_post_sent(w, WM_NCACTIVATE, TRUE, 0);
    wnd_post_sent(w, WM_ACTIVATE, how ? (WPARAM)how : WA_ACTIVE, (LPARAM)(old ? old->hwnd : NULL));
    if (!g_focus || wnd_top(g_focus) != w) wnd_set_focus(w);
    wm_paint_nc(w);
    wm_window_changed(w);
    shell_window_activated(w);
}

static u64 k_Focus(int op, HWND h)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    HWND r = NULL;
    switch (op) {
    case FOC_SETFOCUS:
        r = g_focus ? g_focus->hwnd : NULL;
        if (h && !w) { r = NULL; break; }
        if (w && (w->style & WS_DISABLED)) { r = NULL; break; }
        if (w && wnd_top(w) != g_active) wnd_activate(wnd_top(w), WA_ACTIVE);
        wnd_set_focus(w);
        break;
    case FOC_GETFOCUS: r = g_focus ? g_focus->hwnd : NULL; break;
    case FOC_SETACTIVE: case FOC_FOREGROUND: case FOC_BRINGTOTOP:
        if (op == FOC_BRINGTOTOP && w && w->parent) child_zorder(w, NULL);
        r = g_active ? g_active->hwnd : NULL;
        if (w) wnd_activate(w, WA_ACTIVE);
        if (op != FOC_SETACTIVE) r = (HWND)(ULONG_PTR)(w != NULL);
        break;
    case FOC_GETACTIVE: r = g_active ? g_active->hwnd : NULL; break;
    case FOC_SETCAPTURE: r = g_capture ? g_capture->hwnd : NULL; g_capture = w; break;
    case FOC_RELEASECAPTURE: {
        wnd *c = g_capture;
        g_capture = NULL;
        if (c) wnd_post_sent(c, WM_CAPTURECHANGED, 0, 0);
        r = (HWND)1;
        break;
    }
    case FOC_GETCAPTURE: r = g_capture ? g_capture->hwnd : NULL; break;
    }
    W32_UNLOCK();
    return (u64)r;
}

/* ==== queries ============================================================= */
#define GW_HWNDFIRST 0
#define GW_HWNDLAST 1
#define GW_HWNDNEXT 2
#define GW_HWNDPREV 3
#define GW_OWNER 4
#define GW_CHILD 5

static HWND get_window(wnd *w, UINT cmd)
{
    switch (cmd) {
    case GW_CHILD: return w->child ? w->child->hwnd : NULL;
    case GW_OWNER: return w->owner_wnd ? w->owner_wnd->hwnd : NULL;
    case GW_HWNDNEXT: if (w->parent) return w->next ? w->next->hwnd : NULL; return w->znext ? w->znext->hwnd : NULL;
    case GW_HWNDPREV: {
        wnd *p = w->parent ? w->parent->child : g_ztop, *prev = NULL;
        for (; p && p != w; p = w->parent ? p->next : p->znext) prev = p;
        return prev ? prev->hwnd : NULL;
    }
    case GW_HWNDFIRST: return w->parent ? w->parent->child->hwnd : g_ztop ? g_ztop->hwnd : NULL;
    case GW_HWNDLAST: {
        wnd *p = w->parent ? w->parent->child : g_ztop;
        while (p && (w->parent ? p->next : p->znext)) p = w->parent ? p->next : p->znext;
        return p ? p->hwnd : NULL;
    }
    }
    return NULL;
}

static HWND window_from_point(int x, int y)
{
    for (wnd *t = g_ztop; t; t = t->znext) {
        if (!(t->style & WS_VISIBLE) || t->minimized) continue;
        if (x >= t->x && y >= t->y && x < t->x + t->w && y < t->y + t->h && (!t->rgn || rgn_has(t->rgn, x - t->x, y - t->y))) {
            wnd *w = t;
            for (int again = 1; again; ) {
                again = 0;
                int cx, cy;
                wnd_client_screen(w, &cx, &cy);
                for (wnd *c = w->child; c; c = c->next)
                    if ((c->style & WS_VISIBLE) && x - cx >= c->x && y - cy >= c->y && x - cx < c->x + c->w && y - cy < c->y + c->h && (!c->rgn || rgn_has(c->rgn, x - cx - c->x, y - cy - c->y))) { w = c; again = 1; break; }
            }
            return w->hwnd;
        }
    }
    return DESKTOP_HWND;
}

static u64 k_Query(int op, HWND h, u64 arg)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    u64 r = 0;
    switch (op) {
    case Q_ISWINDOW: r = w != NULL; break;
    case Q_ISVISIBLE: r = w && wnd_visible(w); break;
    case Q_ISENABLED: r = w && !(w->style & WS_DISABLED); break;
    case Q_ISICONIC: r = w && w->minimized; break;
    case Q_ISZOOMED: r = w && w->maximized; break;
    case Q_GETPARENT: r = w ? (u64)(w->parent ? w->parent->hwnd : w->owner_wnd ? w->owner_wnd->hwnd : NULL) : 0; break;
    case Q_GETANCESTOR: { wnd *t = wnd_top(w); r = t ? (u64)t->hwnd : 0; break; }
    case Q_GETWINDOW: r = w ? (u64)get_window(w, (UINT)arg) : 0; break;
    case Q_GETDLGITEM: if (w) for (wnd *c = w->child; c; c = c->next) if ((int)c->id == (int)arg) { r = (u64)c->hwnd; break; } break;
    case Q_GETDLGCTRLID: r = w ? (u64)(int)w->id : 0; break;
    case Q_ISCHILD: { wnd *c = wnd_get((HWND)arg); r = w && c && c != w && is_child_of(c, w); break; }
    case Q_ENABLE: {
        if (!w) break;
        int was_disabled = (w->style & WS_DISABLED) != 0;
        if (arg) w->style &= ~WS_DISABLED; else w->style |= WS_DISABLED;
        r = was_disabled;
        if (was_disabled == !arg) break;
        if (!arg && g_focus && is_child_of(g_focus, w)) wnd_set_focus(NULL);
        wnd_post_sent(w, WM_ENABLE, arg != 0, 0);
        wnd_invalidate(w, NULL, 1);
        break;
    }
    case Q_DESKTOP: r = (u64)DESKTOP_HWND; break;
    case Q_FROMPOINT: r = (u64)window_from_point((int)(u32)arg, (int)(u32)(arg >> 32)); break;
    }
    W32_UNLOCK();
    return r;
}

static u64 k_WndInfo(HWND h, wnd_info *out)
{
    if (!UOK(out, sizeof *out, 1)) return 0;
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (w) {
        wnd_info i;
        i.proc = w->proc; i.unicode = w->unicode; i.tid = w->tid; i.pid = w->pid; i.style = w->style; i.exstyle = w->exstyle;
        i.id = w->id; i.parent = w->parent ? w->parent->hwnd : NULL; i.owner = w->owner_wnd ? w->owner_wnd->hwnd : NULL;
        i.cx = w->w; i.cy = w->h; i.client_cx = client_w(w); i.client_cy = client_h(w);
        W32_UNLOCK();
        memcpy(out, &i, sizeof i);
        return 1;
    }
    W32_UNLOCK();
    return 0;
}

static u64 k_ListWindows(HWND parent, HWND *out, int max)
{
    if (max <= 0 || !UOK(out, (size_t)max * 8, 1)) return 0;
    HWND tmp[256];
    int n = 0;
    W32_LOCK();
    if (parent) { wnd *p = wnd_get(parent); if (p) for (wnd *c = p->child; c && n < 256; c = c->next) tmp[n++] = c->hwnd; }
    else for (wnd *t = g_ztop; t && n < 256; t = t->znext) tmp[n++] = t->hwnd;
    W32_UNLOCK();
    if (n > max) n = max;
    memcpy(out, tmp, (size_t)n * 8);
    return (u64)n;
}

static u64 k_FindWindow(const wchar *ucls, const wchar *utitle)
{
    wchar cls[64], title[256];
    int has_c = ucls && !IS_INTRES(ucls) && ucopy_w(cls, ucls, 64) >= 0, has_t = utitle && ucopy_w(title, utitle, 256) >= 0;
    W32_LOCK();
    HWND r = NULL;
    for (wnd *t = g_ztop; t && !r; t = t->znext) {
        if (has_c && wstricmp(t->cls->name, cls)) continue;
        if (has_t && wstricmp(t->text ? t->text : (const wchar *)L"", title)) continue;
        r = t->hwnd;
    }
    W32_UNLOCK();
    return (u64)r;
}

/* ==== geometry =========================================================== */
static u64 k_GetRect(HWND h, int which, RECT *ur)
{
    if (!UOK(ur, sizeof(RECT), 1)) return 0;
    rect_t r = mkrect(0, 0, 0, 0);
    W32_LOCK();
    if (h == DESKTOP_HWND || !h) r = mkrect(0, 0, g_scr_w, g_scr_h);
    else {
        wnd *w = wnd_get(h);
        if (!w) { W32_UNLOCK(); return 0; }
        if (which == 0) r = mkrect(0, 0, client_w(w), client_h(w));
        else { int x, y; wnd_window_screen(w, &x, &y); r = mkrect(x, y, x + w->w, y + w->h); }
    }
    W32_UNLOCK();
    memcpy(ur, &r, sizeof r);
    return 1;
}

static u64 k_MapPoints(HWND from, HWND to, POINT *pts, UINT n)
{
    if (n > 4096 || (n && !UOK(pts, (size_t)n * sizeof(POINT), 1))) return 0;
    int fx = 0, fy = 0, tx = 0, ty = 0;
    W32_LOCK();
    wnd *f = wnd_get(from), *t = wnd_get(to);
    if ((from && from != DESKTOP_HWND && !f) || (to && to != DESKTOP_HWND && !t)) { W32_UNLOCK(); return 0; }
    if (f) wnd_client_screen(f, &fx, &fy);
    if (t) wnd_client_screen(t, &tx, &ty);
    W32_UNLOCK();
    for (UINT i = 0; i < n; i++) { pts[i].x += fx - tx; pts[i].y += fy - ty; }
    return ((u64)(u32)(fy - ty) << 32) | (u32)(fx - tx) | 0x8000000000000000ull;    /* top bit: success */
}

static u64 k_HitTest(HWND h, int x, int y)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    u64 r = HTNOWHERE;
    if (w) r = w->parent ? HTCLIENT : (u64)(s64)wm_hit_test(w, x, y);
    W32_UNLOCK();
    return r;
}

/* the menu bar of a top-level window: user32 (user/menu.c) owns the menus and
 * tracks them; the kernel draws the bar's items in the non-client area */
static u64 k_MenuBar(HWND h, int op, u64 a, u64 b, RECT *out)
{
    wchar *items = NULL;
    if (op == MB_SET && a) {
        items = kg_zalloc(2048 * 2);
        if (!items) return 0;
        const wchar *u = (const wchar *)a;
        int n = 0;
        for (; n < 2046; n++) {
            if (n == 0 || ((u64)(u + n) & 0xFFF) == 0) if (!user_ok(u + n, 2, 0)) { kg_free(items); return 0; }
            items[n] = u[n];
            if (!items[n] && (n == 0 || !items[n - 1])) break;
        }
        items[n] = 0; items[n + 1] = 0;
        if (!items[0]) { kg_free(items); items = NULL; }
    }
    RECT rc = { 0, 0, 0, 0 };
    u64 r = 0;
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (w && !w->parent) {
        rect_t ir;
        switch (op) {
        case MB_SET: {
            kg_free(w->menu_items);
            w->menu_items = items;
            items = NULL;
            int nh = (w->menu_items && (w->style & WS_CAPTION) == WS_CAPTION) ? MENUBAR_H : 0;
            w->menu_hot = -1;
            if (nh != w->menu_h) {
                w->menu_h = nh;
                nc_metrics(w->style, w->exstyle, 0, &w->ncl, &w->nct, &w->ncr, &w->ncb);
                w->nct += w->menu_h;
                send_size(w);
                wnd_invalidate(w, NULL, 1);
            }
            wm_paint_nc(w);
            r = 1;
            break;
        }
        case MB_HILITE: if (w->menu_hot != (int)a) { w->menu_hot = (int)a; wm_paint_nc(w); } r = 1; break;
        case MB_ITEMRECT:
            if (wm_menu_item(w, (int)a, &ir)) { rc.left = w->x + ir.l; rc.top = w->y + ir.t; rc.right = w->x + ir.r; rc.bottom = w->y + ir.b; r = 1; }
            break;
        case MB_HIT:
            for (int i = 0; wm_menu_item(w, i, &ir); i++)
                if (r_has(&ir, (int)a - w->x, (int)b - w->y)) { r = (u64)i + 1; break; }
            break;
        }
    }
    W32_UNLOCK();
    kg_free(items);
    if (op == MB_ITEMRECT && r) { if (!UOK(out, sizeof rc, 1)) return 0; memcpy(out, &rc, sizeof rc); }
    return r;
}

static u64 k_SetMinTrack(HWND h, int minw, int minh)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (w) { w->minw = minw; w->minh = minh; }
    W32_UNLOCK();
    return w != NULL;
}

static u64 k_Metrics(int op, int i, void *out)
{
    const fb_info_t *fb = fb_get();
    int W = g_scr_w ? g_scr_w : fb ? (int)fb->width : 1024, H = g_scr_h ? g_scr_h : fb ? (int)fb->height : 768;
    rect_t wa = mkrect(0, 0, W, H - TASKBAR_H);
    W32_LOCK();
    shell_work_area(&wa, W, H);                         /* a shell program's taskbar decides (shell.c) */
    W32_UNLOCK();
    if (op == 1) {
        if (!UOK(out, sizeof(RECT), 1)) return 0;
        memcpy(out, &wa, sizeof wa);
        return 1;
    }
    switch (i) {
    case 0: return W;                    /* SM_CXSCREEN */
    case 1: return H;                    /* SM_CYSCREEN */
    case 2: case 3: return 17;           /* SM_CXVSCROLL, SM_CYHSCROLL */
    case 4: return CAPTION_H - 1;        /* SM_CYCAPTION */
    case 5: case 6: return 1;            /* SM_CXBORDER */
    case 7: case 8: return 1;            /* SM_CXDLGFRAME */
    case 11: case 12: return 32;         /* SM_CXICON */
    case 13: case 14: return 32;         /* SM_CXCURSOR */
    case 9: case 10: case 20: case 21: return 17;        /* SM_CYVTHUMB, SM_CXHTHUMB, SM_CYVSCROLL, SM_CXHSCROLL */
    case 15: return MENUBAR_H;           /* SM_CYMENU */
    case 16: return W;                   /* SM_CXFULLSCREEN */
    case 17: return wa.b - wa.t - CAPTION_H;
    case 19: return 1;                   /* SM_MOUSEPRESENT */
    case 28: return 140;                 /* SM_CXMIN */
    case 29: return CAPTION_H + 8;
    case 30: case 31: return 46;         /* SM_CXSIZE */
    case 32: case 33: return 1;          /* SM_CXFRAME */
    case 34: return 140; case 35: return CAPTION_H + 8;
    case 36: case 37: return 4;          /* SM_CXDOUBLECLK */
    case 43: return 3;                   /* SM_CMOUSEBUTTONS */
    case 49: case 50: return 16;         /* SM_CXSMICON */
    case 61: return wa.r - wa.l; case 62: return wa.b - wa.t;
    case 75: return 1;                   /* SM_MOUSEWHEELPRESENT */
    case 78: return W; case 79: return H;
    case 80: case 81: return 1;          /* SM_CMONITORS, SM_SAMEDISPLAYFORMAT */
    case 38: case 39: return 75;         /* SM_CXICONSPACING */
    case 45: case 46: return 2;          /* SM_CXEDGE */
    case 47: case 48: return 160;        /* SM_CXMINSPACING */
    case 51: return 22; case 52: case 53: return 22;     /* SM_CYSMCAPTION, SM_CXSMSIZE */
    case 54: case 55: return 19;         /* SM_CXMENUSIZE */
    case 57: return 160; case 58: return CAPTION_H;      /* SM_CXMINIMIZED */
    case 59: return W + 12; case 60: return H + 12;      /* SM_CXMAXTRACK */
    case 68: case 69: return 4;          /* SM_CXDRAG */
    case 71: case 72: return 15;         /* SM_CXMENUCHECK */
    case 83: case 84: return 1;          /* SM_CXFOCUSBORDER */
    case 91: return 1;                   /* SM_MOUSEHORIZONTALWHEELPRESENT */
    }
    return 0;
}

/* ==== window data ======================================================== */
#define GWLP_WNDPROC (-4)
#define GWLP_HINSTANCE (-6)
#define GWLP_HWNDPARENT (-8)
#define GWLP_ID (-12)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWLP_USERDATA (-21)

static LONG_PTR get_long(wnd *w, int i, int size)
{
    switch (i) {
    case GWLP_WNDPROC: return (LONG_PTR)w->proc;
    case GWLP_HINSTANCE: return (LONG_PTR)w->inst;
    case GWLP_HWNDPARENT: return (LONG_PTR)(w->parent ? w->parent->hwnd : w->owner_wnd ? w->owner_wnd->hwnd : NULL);
    case GWLP_ID: return (LONG_PTR)w->id;
    case GWL_STYLE: return (LONG)w->style;
    case GWL_EXSTYLE: return (LONG)w->exstyle;
    case GWLP_USERDATA: return w->userdata;
    case GWLP_PORTALS_FONT: return (LONG_PTR)w->font;
    case GWLP_PORTALS_ICON: return (LONG_PTR)w->icon;
    }
    if (i < 0 || i + size > w->cbextra) return 0;
    if (size == 8) { LONG_PTR v; memcpy(&v, w->extra + i, 8); return v; }
    LONG v; memcpy(&v, w->extra + i, 4); return v;
}

static u64 k_GetLong(HWND h, int i, int size)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    LONG_PTR r = w ? get_long(w, i, size) : 0;
    W32_UNLOCK();
    return (u64)r;
}

/* SetParent: a window moves into another one (np), or out onto the desktop (NULL). Its position stays the same
 * numbers, now relative to the new parent. */
static int set_parent(wnd *w, wnd *np)
{
    if (np == w->parent) return 1;
    if (np && (np == w || is_child_of(np, w))) return 0;
    if (w->parent) {
        rect_t r = mkrect(w->x, w->y, w->x + w->w, w->y + w->h);
        for (wnd **pp = &w->parent->child; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
        wnd_expose(w->parent, r);
    } else if (!w->msgonly) {
        if (w == g_active) g_active = NULL;
        shell_window_gone(w);
        wm_window_removed(w);
        memset(&w->surf, 0, sizeof w->surf);
    }
    w->parent = np; w->next = NULL; w->znext = NULL;
    if (np) { w->owner_wnd = NULL; w->msgonly = 0; }
    nc_metrics(w->style, w->exstyle, np != NULL, &w->ncl, &w->nct, &w->ncr, &w->ncb);
    if (np) { w->next = np->child; np->child = w; }
    else { if (w->style & WS_VISIBLE) gui_enter(); wm_window_added(w); }
    if (w->style & WS_VISIBLE) wnd_invalidate(w, NULL, 1);
    return 1;
}

static u64 k_SetLong(HWND h, int i, LONG_PTR v, int size, int unicode)
{
    if (i == GWLP_PORTALS_PARENT) {
        W32_LOCK();
        wnd *w = wnd_get(h), *np = v ? wnd_get((HWND)v) : NULL, *old = w ? w->parent : NULL;
        u64 r = 0;
        if (w && (np || !v) && uipi_allows(w, UIPI_CHANGE) && set_parent(w, np)) r = old ? (u64)old->hwnd : (u64)DESKTOP_HWND;
        W32_UNLOCK();
        return r;
    }
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w || !uipi_allows(w, UIPI_CHANGE)) { W32_UNLOCK(); return 0; }
    LONG_PTR old = get_long(w, i, size);
    switch (i) {
    case GWLP_WNDPROC: w->proc = (WNDPROC)v; w->unicode = unicode; break;
    case GWLP_HINSTANCE: w->inst = (HINSTANCE)v; break;
    case GWLP_ID: w->id = (ULONG_PTR)v; break;
    case GWLP_USERDATA: w->userdata = v; break;
    case GWLP_HWNDPARENT: if (!w->parent) w->owner_wnd = wnd_get((HWND)v); break;
    case GWLP_PORTALS_FONT: w->font = (HFONT)v; break;
    case GWLP_PORTALS_ICON: w->icon = (HICON)v; if (!w->parent) wm_window_changed(w); break;
    case GWL_STYLE: {
        UINT vis = w->style & WS_VISIBLE;
        w->style = ((UINT)v & ~WS_VISIBLE) | vis;
        if ((w->style & WS_CAPTION) != WS_CAPTION) w->menu_h = 0;
        if (!w->nc_custom) {
            nc_metrics(w->style, w->exstyle, w->parent != NULL, &w->ncl, &w->nct, &w->ncr, &w->ncb);
            if (w->menu_h) w->nct += w->menu_h;
        }
        if (((UINT)v & WS_VISIBLE) && !vis) wnd_show(w, SW_SHOWNA);
        wm_paint_nc(w);
        wnd_invalidate(w, NULL, 1);
        break;
    }
    case GWL_EXSTYLE: w->exstyle = (UINT)v; break;
    default:
        if (i < 0 || i + size > w->cbextra) { old = 0; break; }
        if (size == 8) memcpy(w->extra + i, &v, 8); else { LONG x = (LONG)v; memcpy(w->extra + i, &x, 4); }
    }
    W32_UNLOCK();
    return (u64)old;
}

static u64 k_ClassLong(HWND h, int i, int set, LONG_PTR v)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w || !w->cls) { W32_UNLOCK(); return 0; }
    wclass *c = w->cls;
    ULONG_PTR old = 0;
    switch (i) {
    case -10: old = (ULONG_PTR)c->bg; if (set) c->bg = (HBRUSH)v; break;          /* GCLP_HBRBACKGROUND */
    case -12: old = (ULONG_PTR)c->cursor; if (set) c->cursor = (HCURSOR)v; break; /* GCLP_HCURSOR */
    case -14: old = (ULONG_PTR)c->icon; if (set) c->icon = (HICON)v; break;       /* GCLP_HICON */
    case -34: old = (ULONG_PTR)c->icon_sm; if (set) c->icon_sm = (HICON)v; break; /* GCLP_HICONSM */
    case -24: old = (ULONG_PTR)c->proc; if (set) c->proc = (WNDPROC)v; break;     /* GCLP_WNDPROC */
    case -26: old = c->style; if (set) c->style = (UINT)v; break;                 /* GCL_STYLE */
    case -32: old = c->atom; break;                                               /* GCW_ATOM */
    case -0x100: {                                                               /* private: class name */
        if (UOK(v, 64 * 2, 1)) memcpy((void *)v, c->name, sizeof c->name);
        old = (ULONG_PTR)wstrlen(c->name);
        break;
    }
    }
    W32_UNLOCK();
    return old;
}

/* properties (SetProp/GetProp) */
static u64 k_Prop(int op, HWND h, const wchar *uname, HANDLE v)
{
    wchar name[32];
    if (!uname || (!IS_INTRES(uname) && ucopy_w(name, uname, 32) < 0)) return 0;
    u64 r = 0;
    W32_LOCK();
    if (IS_INTRES(uname)) {                         /* an atom (all programs made with Delphi do that): the same property as under the atom's name */
        const u32 atom = (u32)(ULONG_PTR)uname;
        if (!clip_name(atom, name, 32)) { name[0] = '#'; for (int i = 0; i < 4; i++) name[1 + i] = (wchar)('a' + (atom >> (12 - 4 * i) & 15)); name[5] = 0; }
    }
    if (!wnd_get(h) || (op != 1 && !uipi_allows(wnd_get(h), UIPI_CHANGE))) { W32_UNLOCK(); return 0; }
    for (prop **pp = &props; *pp; pp = &(*pp)->next)
        if ((*pp)->h == h && !wstricmp((*pp)->name, name)) {
            prop *p = *pp;
            if (op == 0) { p->v = v; r = 1; }
            else if (op == 1) r = (u64)p->v;
            else { r = (u64)p->v; *pp = p->next; kg_free(p); }
            W32_UNLOCK();
            return r;
        }
    if (op == 0) {
        prop *p = kg_zalloc(sizeof *p);
        if (p) { p->h = h; wstrcpyn(p->name, name, 32); p->v = v; p->next = props; props = p; r = 1; }
    }
    W32_UNLOCK();
    return r;
}

/* ==== text =============================================================== */
void wnd_set_text(wnd *w, const wchar *t)
{
    wchar *n = wdup(t ? t : (const wchar *)L"");
    if (!n) return;
    kg_free(w->text);
    w->text = n;
    if (!w->parent) { wm_window_changed(w); shell_window_update(w, 1); }
}

static u64 k_Text(int op, HWND h, wchar *ubuf, int n)
{
    if (op == 1) {                                  /* set */
        wchar *t = kg_alloc(4096 * 2);
        if (!t) return 0;
        if (ucopy_w(t, ubuf, 4096) < 0) { kg_free(t); return 0; }
        W32_LOCK();
        wnd *w = wnd_get(h);
        if (w && !uipi_allows(w, UIPI_CHANGE)) w = NULL;
        if (w) { wnd_set_text(w, t); if (w->parent) wnd_invalidate(w, NULL, 1); }
        W32_UNLOCK();
        kg_free(t);
        return w != NULL;
    }
    W32_LOCK();
    wnd *w = wnd_get(h);
    u64 r = 0;
    if (w && !uipi_allows(w, 0x000D /* WM_GETTEXT */)) w = NULL;   /* a lower-integrity process does not read a higher one's text */
    if (w && op == 2) r = (u64)wstrlen(w->text);
    else if (w && op == 0 && n > 0) {
        int len = rmin(wstrlen(w->text), n - 1);
        if (UOK(ubuf, (size_t)(len + 1) * 2, 1)) { memcpy(ubuf, w->text, (size_t)len * 2); ubuf[len] = 0; r = (u64)len; }
    }
    W32_UNLOCK();
    return r;
}

/* ==== the message loop ==================================================== */
static void key_state_one(msgq *q, int down, UINT vk)
{
    if (down) { if (!(q->keys[vk] & 0x80)) q->keys[vk] ^= 1; q->keys[vk] |= 0x80; } else q->keys[vk] &= 0x7F;
}
static void key_state_update(msgq *q, UINT msg, WPARAM wp, LPARAM lp)
{
    const UINT vk = (UINT)wp & 0xFF;
    const int down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    if (!down && msg != WM_KEYUP && msg != WM_SYSKEYUP) return;
    if (vk >= VK_SHIFT && vk <= VK_MENU) {                 /* the message has the generic key, its lParam which one it was */
        const int right = vk == VK_SHIFT ? (lp >> 16 & 0xFF) == 0x36 : (lp >> 24 & 1) != 0;
        const UINT l = 0xA0 + (vk - VK_SHIFT) * 2;
        key_state_one(q, down, l + (UINT)right);
        if (!down && q->keys[l + (UINT)!right] & 0x80) return;              /* the other one is still held */
    }
    key_state_one(q, down, vk);
}

/* one look at the queue (lock held) */
static int next_message(msgq *q, MSG *m, HWND hwnd, UINT lo, UINT hi, u32 flags, u64 *next_due)
{
    for (u32 i = q->tail; i != q->head; ) {             /* sent messages first, any window */
        qmsg *e = &q->ring[i % QCAP];
        if (e->hwnd && !wnd_get(e->hwnd)) { const u32 s = e->sender; q_remove_at(q, i); send_done(s, 2, 0); continue; }
        if (!e->sent) { i++; continue; }
        m->hwnd = e->hwnd; m->message = e->msg; m->wParam = e->wp; m->lParam = e->lp; m->time = e->time; m->pt = e->pt; m->sender = e->sender;
        q_remove_at(q, i);
        return GM_SENT;
    }
    if (flags & GMF_SENT_ONLY) return GM_NONE;
    if (flags & GMF_NOWAIT_INPUT) {
        if (q->head != q->tail || q->quit || paint_pending(q->tid, NULL)) return GM_MSG;
        return timer_due(q->tid, m, NULL, 0, 0, 0, next_due) ? GM_MSG : GM_NONE;
    }
    int remove = flags & GMF_REMOVE;
    m->sender = 0;
    for (u32 i = q->tail; i != q->head; i++) {
        qmsg *e = &q->ring[i % QCAP];
        if (!matches(e, hwnd, lo, hi)) continue;
        m->hwnd = e->hwnd; m->message = e->msg; m->wParam = e->wp; m->lParam = e->lp; m->time = e->time; m->pt = e->pt;
        if (remove) {
            q_remove_at(q, i);
            if (m->message >= WM_KEYDOWN && m->message <= WM_SYSKEYUP) key_state_update(q, m->message, m->wParam, m->lParam);
            if (m->message >= WM_MOUSEFIRST && m->message <= WM_MOUSELAST) {
                q->keys[VK_LBUTTON] = (m->wParam & MK_LBUTTON) ? 0x80 : 0;
                q->keys[VK_RBUTTON] = (m->wParam & MK_RBUTTON) ? 0x80 : 0;
                q->keys[VK_MBUTTON] = (m->wParam & MK_MBUTTON) ? 0x80 : 0;
            }
        }
        q->last_time = m->time; q->last_pt = m->pt;
        return GM_MSG;
    }
    if (q->quit && (!hwnd || hwnd == (HWND)-1)) {
        m->hwnd = NULL; m->message = WM_QUIT; m->wParam = (WPARAM)q->quit_code; m->lParam = 0;
        m->time = (DWORD)kg_ms(); m->pt.x = g_mouse_x; m->pt.y = g_mouse_y;
        if (remove) q->quit = 0;
        return GM_QUIT;
    }
    if ((!lo && !hi) || (WM_PAINT >= lo && WM_PAINT <= hi)) {
        wnd *p = paint_pending(q->tid, hwnd);
        if (p) {
            m->hwnd = p->hwnd; m->message = WM_PAINT; m->wParam = 0; m->lParam = 0;
            m->time = (DWORD)kg_ms(); m->pt.x = g_mouse_x; m->pt.y = g_mouse_y;
            return GM_MSG;
        }
    }
    if (timer_due(q->tid, m, hwnd, lo, hi, remove, next_due)) return GM_MSG;
    return GM_NONE;
}

static u64 k_GetMessage(MSG *um, HWND hwnd, UINT lo, UINT hi, u32 flags, u64 timeout)
{
    if (!UOK(um, sizeof(MSG), 1)) return GM_NONE;
    u32 tid = current_tid();
    u64 end = timeout ? kg_ms() + timeout : 0;
    for (;;) {
        MSG m;
        u64 next_due = KWAIT_INFINITE;
        W32_LOCK();
        msgq *q = q_for(tid, 1);
        if (!q) { W32_UNLOCK(); return GM_NONE; }
        if (!q->pid) q->pid = current_pid();
        int r = next_message(q, &m, hwnd, lo, hi, flags, &next_due);
        W32_UNLOCK();
        if (r) { memcpy(um, &m, sizeof m); return (u64)r; }
        if (!(flags & (GMF_WAIT | GMF_NOWAIT_INPUT))) return GM_NONE;
        u64 wait = next_due;
        if (end) { u64 now = kg_ms(); if (now >= end) return GM_NONE; if (end - now < wait) wait = end - now; }
        if (kevent_wait(&q->ev, wait) < 0) return GM_QUIT;          /* the thread is being ended */
    }
}

u64 user_send_op(int op, u64 a, u64 b, u64 c, u64 d)
{
    if (op == UM_SEND) {
        send_args s;
        if (!UOK(a, sizeof s, 0)) return 0;
        memcpy(&s, (const void *)a, sizeof s);
        if (s.size > 16u << 20 || s.back > 16u << 20 || (s.size && !UOK(s.data, s.size, 0)) || (s.back && !UOK(s.lp, s.back, 1))) return 0;
        sendrec *r = kg_zalloc(sizeof *r);
        u8 *data = s.size ? kg_alloc(s.size) : NULL;
        if (!r || (s.size && !data)) { kg_free(r); kg_free(data); return 0; }
        if (s.size) memcpy(data, s.data, s.size);
        W32_LOCK();
        wnd *w = wnd_get(s.hwnd);
        msgq *mine = q_for(current_tid(), 1), *q = w ? q_for(w->tid, 1) : NULL;
        u64 res = 0;
        if (w && !uipi_allows(w, s.msg)) res = ~0ull;
        else if (w && mine && q && q->head - q->tail < QCAP) {
            if (!mine->pid) mine->pid = current_pid();
            if (!++send_id) send_id = 1;
            r->id = send_id; r->from = current_tid(); r->to = w->tid; r->data = data; r->size = s.size; r->uback = (void *)s.lp; r->back = s.back;
            r->next = sends; sends = r;
            queue_post(w->tid, w->hwnd, s.msg, s.wp, s.lp, 1);
            q->ring[(q->head - 1) % QCAP].sender = r->id;
            res = r->id;
            r = NULL; data = NULL;
        }
        W32_UNLOCK();
        kg_free(r); kg_free(data);
        return res;
    }
    if (op == UM_WAIT) {
        if (!UOK(c, sizeof(MSG), 1)) return GM_NONE;
        const u64 end = b ? kg_ms() + b : 0;
        for (;;) {
            MSG m;
            memset(&m, 0, sizeof m);
            W32_LOCK();
            msgq *q = q_for(current_tid(), 0);
            sendrec *r = send_find((u32)a);
            if (!r || !q || r->from != current_tid()) { W32_UNLOCK(); return GM_QUIT; }
            if (r->state) {
                const int gone = r->state == 2;
                m.wParam = r->result;
                u8 *data = r->data;
                const u32 n = r->size < r->back ? r->size : r->back;
                void *to = r->uback;
                r->data = NULL;
                const int back = r->back != 0;
                send_free(r);
                W32_UNLOCK();
                if (back && !gone && n && UOK(to, n, 1)) memcpy(to, data, n);
                kg_free(data);
                memcpy((void *)c, &m, sizeof m);
                return gone ? GM_QUIT : GM_MSG;
            }
            u64 due = KWAIT_INFINITE;
            if (next_message(q, &m, NULL, 0, 0, GMF_SENT_ONLY | GMF_REMOVE, &due) == GM_SENT) { W32_UNLOCK(); memcpy((void *)c, &m, sizeof m); return GM_SENT; }
            if (end && kg_ms() >= end) { r->state = 3; W32_UNLOCK(); return GM_NONE; }
            W32_UNLOCK();
            const u64 now = kg_ms();
            if (kevent_wait(&q->ev, end ? (end > now ? end - now : 1) : KWAIT_INFINITE) < 0) return GM_QUIT;
        }
    }
    if (op == UM_REPLY) {                                  /* (number, result, data, size) */
        u8 *data = NULL;
        if (d) { if (d > 16u << 20 || !UOK(c, d, 0) || !(data = kg_alloc((size_t)d))) return 0; memcpy(data, (const void *)c, (size_t)d); }
        W32_LOCK();
        sendrec *r = send_find((u32)a);
        if (r && r->to == current_tid()) {
            if (data && r->back) { kg_free(r->data); r->data = data; r->size = (u32)d; data = NULL; } else if (r->back) r->size = 0;
            send_done((u32)a, 1, b);
        } else r = NULL;
        W32_UNLOCK();
        kg_free(data);
        return r != NULL;
    }
    /* UM_DATA (number, buf, size) */
    u64 n = 0;
    u8 *t = c && c <= 16u << 20 ? kg_alloc((size_t)c) : NULL;
    if (c && (!t || !UOK(b, c, 1))) { kg_free(t); return 0; }
    W32_LOCK();
    sendrec *r = send_find((u32)a);
    if (r && r->to == current_tid()) { n = r->size; if (t && c >= n && n) memcpy(t, r->data, (size_t)n); }
    W32_UNLOCK();
    if (t && n && c >= n) memcpy((void *)b, t, (size_t)n);
    kg_free(t);
    return n;
}
u64 user_queue_status(void)                                /* QS_KEY 1, MOUSEMOVE 2, MOUSEBUTTON 4, POSTMESSAGE 8, TIMER 10h, PAINT 20h, SENDMESSAGE 40h */
{
    msgq *q = q_for(current_tid(), 0);
    u64 r = 0, due = 0;
    MSG m;
    if (!q) return 0;
    for (u32 i = q->tail; i != q->head; i++) {
        const qmsg *e = &q->ring[i % QCAP];
        r |= e->sent ? 0x40 : e->msg >= WM_KEYFIRST && e->msg <= WM_KEYLAST ? 1 : e->msg == WM_MOUSEMOVE ? 2 : e->msg > WM_MOUSEMOVE && e->msg <= WM_MOUSELAST ? 4 : 8;
    }
    if (paint_pending(q->tid, NULL)) r |= 0x20;
    if (timer_due(q->tid, &m, NULL, 0, 0, 0, &due)) r |= 0x10;
    if (q->quit) r |= 8;
    return r;
}
void user_discard(HWND h, UINT lo, UINT hi)
{
    msgq *q = q_for(current_tid(), 0);
    if (q) for (u32 i = q->tail; i != q->head; ) { const qmsg *e = &q->ring[i % QCAP]; if (!e->sent && matches(e, h, lo, hi)) q_remove_at(q, i); else i++; }
}
void validate_all(wnd *w) { validate(w, NULL, 1); }

/* TranslateMessage: WM_KEYDOWN -> WM_CHAR or WM_DEADCHAR with the active layout (win32/nls/kernel/kbd.c), put in front of the queue */
int kbd_translate(u32 vk, u32 sc, int shift, int caps, int ctrl, int alt, u16 *dead, u16 out[4]);
static u64 k_Translate(const MSG *um)
{
    MSG m;
    if (!UOK(um, sizeof m, 0)) return 0;
    memcpy(&m, um, sizeof m);
    if (m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN) return 0;
    W32_LOCK();
    msgq *q = q_for(current_tid(), 0);
    wnd *w = wnd_get(m.hwnd);
    if (!q || !w) { W32_UNLOCK(); return 0; }
    int shift = (q->keys[VK_SHIFT] & 0x80) != 0, caps = q->keys[VK_CAPITAL] & 1;
    int ctrl = (q->keys[VK_CONTROL] & 0x80) != 0, alt = (q->keys[VK_MENU] & 0x80) != 0;
    u16 out[4];
    int packet = (m.wParam & 0xFFFF) == 0xE7;          /* VK_PACKET: SendInput with KEYEVENTF_UNICODE; the character is in the upper half */
    u32 sc = packet ? (u32)(m.wParam >> 16) & 0xFFFF : (m.lParam & (1 << 24)) ? 0 : (u32)(m.lParam >> 16) & 0xFF;
    int n = kbd_translate((u32)m.wParam & 0xFFFF, sc, shift, caps, ctrl, alt, &q->dead, out), sys = m.message == WM_SYSKEYDOWN;
    if (!n) { W32_UNLOCK(); return 0; }
    for (int k = (n < 0 ? 1 : n) - 1; k >= 0; k--) {   /* the last one first: each goes to the front */
        queue_post(w->tid, m.hwnd, n < 0 ? (sys ? 0x0107 : 0x0103) : sys ? WM_SYSCHAR : WM_CHAR, out[k], m.lParam, 0);
        msgq *tq = q_for(w->tid, 0);
        if (tq && tq->head - tq->tail > 1) {           /* WM_CHAR goes before later input */
            qmsg last = tq->ring[(tq->head - 1) % QCAP];
            for (u32 j = tq->head - 1; j != tq->tail; j--) tq->ring[j % QCAP] = tq->ring[(j - 1) % QCAP];
            tq->ring[tq->tail % QCAP] = last;
        }
    }
    W32_UNLOCK();
    return 1;
}

/* kind: 0 to a window (or the thread if hwnd is NULL), 1 thread message, 2 quit, 3 sent (cross-thread SendMessage) */
static u64 k_PostMessage(HWND h, UINT msg, WPARAM wp, LPARAM lp, int kind)
{
    W32_LOCK();
    u64 r = 1;
    if (kind == 2) {
        msgq *q = q_for(current_tid(), 1);
        if (q) { q->quit = 1; q->quit_code = (int)wp; if (!q->pid) q->pid = current_pid(); kevent_set(&q->ev); }
    } else if (kind == 1) {                                /* PostThreadMessage: h = the thread id (0 = this thread) */
        u32 t = h ? (u32)(ULONG_PTR)h : current_tid();
        msgq *tq = t != current_tid() ? q_for(t, 0) : NULL;
        if (t != current_tid() && !tq) r = 0;              /* that thread has no message queue */
        else if (tq && tq->pid && !uipi_allows_pid(tq->pid, msg)) r = 2;   /* UIPI: ERROR_ACCESS_DENIED */
        else queue_post(t, NULL, msg, wp, lp, 0);
    } else if (!h) queue_post(current_tid(), NULL, msg, wp, lp, 0);
    else if (h == (HWND)0xFFFF) { for (wnd *t = g_ztop; t; t = t->znext) if (uipi_allows(t, msg)) wnd_post(t, msg, wp, lp); }
    else {
        wnd *w = wnd_get(h);
        if (!w) r = 0;
        else if (!uipi_allows(w, msg)) r = 2;              /* UIPI: a window of a higher integrity level */
        else queue_post(w->tid, w->hwnd, msg, wp, lp, kind == 3);
    }
    W32_UNLOCK();
    return r;
}

/* uipi.c: the process a GUI thread belongs to (tid), or of the index-th message queue (tid 0); 0 = none */
u32 user_queue_pid(u32 tid, int index)
{
    for (msgq *q = queues; q; q = q->next) {
        if (tid) { if (q->tid == tid) return q->pid; }
        else if (index-- == 0) return q->pid ? q->pid : 1;
    }
    return 0;
}

static u64 k_KeyState(int op, int vk, BYTE *out)
{
    W32_LOCK();
    msgq *q = q_for(current_tid(), 0);
    u64 r = 0;
    if (op == 0) { u8 s = q ? q->keys[vk & 0xFF] : 0; r = (u64)(u16)((s & 0x80 ? 0xFF80 : 0) | (s & 1)); }         /* 0xFF80: Windows sets these bits too, and Qt tests for 0x80 */
    else if (op == 1) r = (g_async_keys[vk & 0xFF] & 0x80) ? 0x8000 : 0;
    else if (UOK(out, 256, 1)) { if (q) memcpy(out, q->keys, 256); else memset(out, 0, 256); r = 1; }
    W32_UNLOCK();
    return r;
}

static int show_cursor_count;
int g_cursor_hidden;
static u64 k_Cursor(int op, u64 arg, POINT *pt)
{
    if (op == 1) {
        if (!UOK(pt, sizeof *pt, 1)) return 0;
        pt->x = g_mouse_x; pt->y = g_mouse_y;
        return 1;
    }
    W32_LOCK();
    if (op == 2) {                                         /* ShowCursor: one count for all programs here; it starts anew when a window gets the pointer back */
        const int n = arg ? ++show_cursor_count : --show_cursor_count;
        if (g_cursor_hidden != (n < 0)) { g_cursor_hidden = n < 0; wm_set_cursor(-2); }
        W32_UNLOCK();
        return (u64)(s64)n;
    }
    int k = arg ? wm_cursor_kind_from_handle((HCURSOR)arg) : CUR_NONE;
    if (k >= 0) wm_set_cursor(k);
    W32_UNLOCK();
    return 1;
}

static u64 k_Caret(int op, HWND h, int a, int b, POINT *pt)
{
    W32_LOCK();
    wnd *w = wnd_get(h);
    u64 r = 1;
    switch (op) {
    case 0: if (w) wm_caret_create(w, a ? a : 1, b ? b : 16); else r = 0; break;
    case 1: wm_caret_destroy(); break;
    case 2: wm_caret_show(w, 1); break;
    case 3: wm_caret_show(w, 0); break;
    case 4: wm_caret_pos(a, b); break;
    case 5: { int x, y; wm_caret_get(&x, &y); if (UOK(pt, sizeof *pt, 1)) { pt->x = x; pt->y = y; } break; }
    }
    W32_UNLOCK();
    return r;
}

static u64 k_MsgInfo(int op)
{
    W32_LOCK();
    msgq *q = q_for(current_tid(), 0);
    u64 r = 0;
    if (q) r = op == 0 ? q->last_time : ((u64)(u16)q->last_pt.y << 16) | (u16)q->last_pt.x;
    W32_UNLOCK();
    return r;
}

static u64 k_Log(const char *s)
{
    char b[300];
    int i = 0;
    for (; i < 299; i++) { if (!UOK(s + i, 1, 0)) break; if (!(b[i] = s[i])) break; }
    b[i] = 0;
    kg_log("%s", b);
    return 1;
}

/* ==== the end of a thread ================================================= */
void win32k_thread_exit(u32 tid, u32 pid, int last)
{
    W32_LOCK();
    user_thread_exit(tid, pid, last);
    if (last) share_process_gone(pid);      /* share.c: the present buffers its windows left mapped */
    W32_UNLOCK();
    if (last) share_free_gone();
    gui_maybe_leave();
}

/* ==== registration ======================================================== */
void gdi_syscalls_register(void);
void wm_init(void);

/* the standard scroll bars' state (user/controls2.c keeps it consistent and
 * clamps it; the kernel draws it in the non-client area) */
static u64 k_ScrollBar(HWND h, int bar, int op, int *u)
{
    int v[6];
    if (bar < 0 || bar > 1 || !UOK(u, sizeof v, op == SBO_GET)) return 0;
    if (op == SBO_SET) memcpy(v, u, sizeof v);
    W32_LOCK();
    wnd *w = wnd_get(h);
    if (!w) { W32_UNLOCK(); return 0; }
    if (op == SBO_GET) memcpy(v, w->sb[bar], sizeof v);
    else if (memcmp(w->sb[bar], v, sizeof v)) {
        memcpy(w->sb[bar], v, sizeof v);
        if (w->style & (bar ? WS_VSCROLL : WS_HSCROLL)) wm_paint_nc(w);
    }
    W32_UNLOCK();
    if (op == SBO_GET) memcpy(u, v, sizeof v);
    return 1;
}

static int win32k_init(void)
{
    static const struct { u32 nr; void *fn; } t[] = {
        { NR_RegisterClass, k_RegisterClass }, { NR_UnregisterClass, k_UnregisterClass }, { NR_GetClassInfo, k_GetClassInfo },
        { NR_CreateWindow, k_CreateWindow }, { NR_DestroyWindow, k_DestroyWindow }, { NR_WndInfo, k_WndInfo },
        { NR_ShowWindow, k_ShowWindow }, { NR_SetWindowPos, k_SetWindowPos }, { NR_GetRect, k_GetRect },
        { NR_MapPoints, k_MapPoints }, { NR_Focus, k_Focus }, { NR_Query, k_Query }, { NR_GetLong, k_GetLong },
        { NR_SetLong, k_SetLong }, { NR_ClassLong, k_ClassLong }, { NR_Text, k_Text }, { NR_Invalidate, k_Invalidate },
        { NR_BeginPaint, k_BeginPaint }, { NR_EndPaint, k_EndPaint }, { NR_GetMessage, k_GetMessage },
        { NR_PostMessage, k_PostMessage }, { NR_Translate, k_Translate }, { NR_Timer, k_Timer }, { NR_KeyState, k_KeyState },
        { NR_Cursor, k_Cursor }, { NR_Caret, k_Caret }, { NR_Metrics, k_Metrics }, { NR_Prop, k_Prop },
        { NR_FindWindow, k_FindWindow }, { NR_ListWindows, k_ListWindows }, { NR_SetMinTrack, k_SetMinTrack },
        { NR_MsgInfo, k_MsgInfo }, { NR_HitTest, k_HitTest }, { NR_Log, k_Log }, { NR_MenuBar, k_MenuBar },
        { NR_ScrollBar, k_ScrollBar },
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (ksyscall_register(t[i].nr, (ksyscall_fn)t[i].fn) < 0) bad++;
    gdi_syscalls_register();
    font_syscalls_register();
    clip_syscalls_register();
    shell_syscalls_register();
    share_syscalls_register();
    font_init();
    wm_init();
#ifdef KAPI_THREAD_EXIT_HOOK
    kapi_on_thread_exit(win32k_thread_exit);
#endif
    klog("gui", "win32k: %d user32 and gdi32 system calls registered%s\n", (int)(sizeof t / sizeof t[0]) + (NR_GDI_LAST - NR_GDI_FIRST),
         bad ? " (some numbers were taken!)" : "");
    return 0;
}

static driver_t win32k_driver = { "win32k", win32k_init, NULL };
KAPI_DRIVER(win32k_driver);
