/*
 * share.c - shared window surfaces: the frames of an OpenGL / Direct3D
 * window go to the screen without the copy of SetDIBitsToDevice.
 *
 * A window can own two "present buffers" of its client area's size: kernel
 * pages (page_alloc) that are also mapped into the owning process. The 3D
 * library renders straight into the one that is not shown; a flip
 * (NR_Surface SF_FLIP, behind gdi32's GdiSurfaceFlip) makes it the shown
 * one and marks the client area dirty - no pixel is copied. The compositor
 * (wm.c compose_rect -> share_compose) then reads the shown buffer for the
 * client area instead of the window's own surface.
 *
 *   - Only a top-level window without child windows, not layered, is
 *     composed this way. In every other case the flip copies the buffer
 *     into the window's surface here in the kernel (what SetDIBitsToDevice
 *     did), so everything stays correct.
 *   - The window's surface keeps the last frame that was copied into it:
 *     BitBlt from the window DC reads that. Freeing the shown buffer and a
 *     window that gains a child copy it into the surface first ("bake").
 *   - The pages belong to this file, never to the process: they are mapped
 *     as view pages (src/mm.c: MEM_MAPPED, uvm_view_set), which VirtualFree
 *     and process exit do not free. SF_FREE unmaps a buffer (TLB shoot-down
 *     included) and then frees it. A buffer whose window is destroyed stays
 *     mapped (the program may still be rendering a last frame into it)
 *     until the program frees it or its process ends.
 */
#include "gui.h"

#define PG 4096ull
#define MEM_MAPPED_ 0x40000u
#define UVM_VIEW_W_ 1
#define UVM_FREE_VIEW_ 0x80000000u
#define SHARE_MAX_DIM 8192

typedef struct sbuf {
    struct sbuf *next;
    u32 pid;
    u64 phys, pages, uva;
    int w, h;
    wnd *owner; int index;       /* the window slot it is in, or NULL: orphaned */
} sbuf;
struct wshare {
    sbuf *buf[2];
    int front;                   /* the buffer on the screen, -1: none yet */
    int bottom_up;               /* its row 0 is the bottom line (OpenGL) */
    int overlay;                 /* the compositor reads it; 0: it was copied into the surface */
};

static sbuf *bufs;
static u64 st_flips, st_copies;

static int front_surface(const struct wshare *s, surf_t *out)
{
    if (s->front < 0 || !s->buf[s->front]) return 0;
    const sbuf *b = s->buf[s->front];
    u32 *px = (u32 *)phys_to_virt(b->phys);
    out->w = b->w; out->h = b->h;
    if (s->bottom_up) { out->px = px + (size_t)(b->h - 1) * b->w; out->stride = -b->w; }
    else { out->px = px; out->stride = b->w; }
    return 1;
}

/* the shown buffer into the window's own surface */
static void bake(wnd *w)
{
    struct wshare *s = w->share;
    surf_t src;
    wnd *top = wnd_top(w);
    if (!s || !top->surf.px || !front_surface(s, &src)) return;
    rect_t clip = wnd_client_clip_in_top(w);
    int ox, oy;
    wnd_origin_in_top(w, &ox, &oy);
    g_blit(&top->surf, clip, ox + w->ncl, oy + w->nct, &src, 0, 0, src.w, src.h);
    st_copies++;
}

static int can_overlay(const wnd *w) { return !w->parent && !w->child && !w->lw_flags && !w->glass && !w->minimized; }

/* wm.c compose_rect: the surface the compositor reads for w's client area, or 0. Called with the lock held. */
int share_compose(wnd *w, surf_t *src, rect_t *client)
{
    struct wshare *s = w->share;
    if (!s || !s->overlay) return 0;
    if (!can_overlay(w)) { bake(w); s->overlay = 0; return 0; }     /* it gained a child or became layered: back to its surface */
    if (!front_surface(s, src)) return 0;
    *client = mkrect(w->x + w->ncl, w->y + w->nct, w->x + w->w - w->ncr, w->y + w->h - w->ncb);
    client->r = rmin(client->r, client->l + src->w); client->b = rmin(client->b, client->t + src->h);
    return 1;
}

/* The graphics card draws straight into these buffers when it renders (drivers/gpu/intel/intel_gt.c maps them into the
 * process's GPU page tables): share_find tells it whose they are, intel_gt_forget takes them out of the GPU's hands before
 * the pages are freed (it waits for a running batch). */
void intel_gt_forget(u64 phys) __attribute__((weak));
static sbuf *gone;                /* out of every list; share_free_gone gives the pages back */
void share_free_gone(void)       /* without the lock: the GPU driver may have to sleep */
{
    for (;;) {
        W32_LOCK();
        sbuf *b = gone;
        if (b) gone = b->next;
        W32_UNLOCK();
        if (!b) return;
        if (intel_gt_forget) intel_gt_forget(b->phys);
        page_free(b->phys, (size_t)b->pages);
        kg_free(b);
    }
}
int share_find(u32 pid, u64 uva, u64 bytes, u64 *phys)
{
    int r = 0;
    W32_LOCK();
    for (sbuf *b = bufs; b; b = b->next) if (b->pid == pid && b->uva == uva && uva && bytes <= b->pages * PG) { *phys = b->phys; r = 1; }
    W32_UNLOCK();
    return r;
}

/* take a buffer out of its window's slot (the frame it shows stays in the window's surface) */
static void detach(sbuf *b)
{
    wnd *w = b->owner;
    if (!w) return;
    struct wshare *s = w->share;
    if (s && s->buf[b->index] == b) {
        if (s->front == b->index) {
            if (s->overlay) { bake(w); wm_dirty_surface(wnd_top(w), wnd_client_clip_in_top(w)); }
            s->overlay = 0; s->front = -1;
        }
        s->buf[b->index] = NULL;
    }
    b->owner = NULL;
}

/* win32k.c: the window is being destroyed: its buffers stay mapped, orphaned */
void share_window_gone(wnd *w)
{
    struct wshare *s = w->share;
    if (!s) return;
    for (int i = 0; i < 2; i++) if (s->buf[i]) s->buf[i]->owner = NULL;
    w->share = NULL;
    kg_free(s);
}

/* win32k.c: the last thread of a process ended (its address space goes): free what it left */
void share_process_gone(u32 pid)
{
    for (sbuf **pp = &bufs; *pp; ) {
        sbuf *b = *pp;
        if (b->pid != pid) { pp = &b->next; continue; }
        detach(b);
        *pp = b->next;
        b->next = gone; gone = b;                       /* freed by win32k_thread_exit after the lock */
    }
}

static u64 k_Surface(int op, HWND hwnd, u64 a, u64 b, u64 c)
{
    u64 r = 0;
    u32 pid = current_pid();
    W32_LOCK();
    if (op == SF_FREE) {                                /* (0, address): unmap and free one buffer of this process */
        for (sbuf **pp = &bufs; *pp; pp = &(*pp)->next) {
            sbuf *sb = *pp;
            if (sb->pid != pid || sb->uva != a || !a) continue;
            detach(sb);
            *pp = sb->next;
            uvm_free(current_process(), sb->uva, 0, 0x8000u | UVM_FREE_VIEW_);    /* MEM_RELEASE: the PTEs go, every CPU drops them from its TLB */
            sb->next = gone; gone = sb;
            r = 1;
            break;
        }
        W32_UNLOCK();
        share_free_gone();
        return r;
    }
    if (op == SF_STATS) { r = a ? st_copies : st_flips; W32_UNLOCK(); return r; }
    wnd *w = wnd_get(hwnd);
    if (!w || w->pid != pid || w->msgonly) { W32_UNLOCK(); return 0; }
    struct wshare *s = w->share;
    switch (op) {
    case SF_CREATE: {                                   /* (hwnd, index, w, h) -> the buffer's address in the process */
        int i = (int)a, bw = (int)b, bh = (int)c;
        if (i < 0 || i > 1 || bw < 1 || bh < 1 || bw > SHARE_MAX_DIM || bh > SHARE_MAX_DIM) break;
        if (!s) {
            s = kg_zalloc(sizeof *s);
            if (!s) break;
            s->front = -1;
            w->share = s;
        }
        if (s->buf[i]) detach(s->buf[i]);               /* the old one stays mapped until SF_FREE */
        sbuf *sb = kg_zalloc(sizeof *sb);
        if (!sb) break;
        u64 pages = ((u64)bw * (u64)bh * 4 + PG - 1) / PG;
        u64 phys = page_alloc((size_t)pages);           /* contiguous and zeroed; none this large: the caller copies as before */
        if (!phys) { kg_free(sb); break; }
        void *p = current_process();
        u64 uva = uvm_alloc(p, 0, pages * PG, 0x3000 /* MEM_RESERVE | MEM_COMMIT */, 0x04 /* PAGE_READWRITE */, MEM_MAPPED_);
        int ok = uva != 0;
        for (u64 k = 0; ok && k < pages; k++) ok = uvm_view_set(p, uva + k * PG, phys + k * PG, UVM_VIEW_W_) == 0;
        if (!ok) {
            if (uva) uvm_free(p, uva, 0, 0x8000u | UVM_FREE_VIEW_);
            page_free(phys, (size_t)pages);
            kg_free(sb);
            break;
        }
        sb->pid = pid; sb->phys = phys; sb->pages = pages; sb->uva = uva; sb->w = bw; sb->h = bh; sb->owner = w; sb->index = i;
        sb->next = bufs; bufs = sb;
        s->buf[i] = sb;
        r = uva;
        break;
    }
    case SF_FLIP: {                                     /* (hwnd, index, flags SFF_*) -> 1: shown from the buffer, 2: copied into the surface */
        int i = (int)a;
        if (!s || i < 0 || i > 1 || !s->buf[i]) break;
        s->front = i; s->bottom_up = ((int)b & SFF_BOTTOM_UP) != 0;
        wnd *top = wnd_top(w);
        rect_t cr = wnd_client_clip_in_top(w);
        if (can_overlay(w) && !((int)b & SFF_COPY)) {
            s->overlay = 1; r = 1; st_flips++;
            /* the rounded bottom corners come from the window's surface: keep those few pixels current */
            surf_t src;
            if (top->surf.px && front_surface(s, &src)) {
                int cx = w->ncl, cy = w->nct, n = 12;
                rect_t k1 = r_and(cr, mkrect(0, top->h - n, n, top->h)), k2 = r_and(cr, mkrect(top->w - n, top->h - n, top->w, top->h));
                g_blit(&top->surf, k1, cx, cy, &src, 0, 0, src.w, src.h);
                g_blit(&top->surf, k2, cx, cy, &src, 0, 0, src.w, src.h);
            }
        } else { bake(w); s->overlay = 0; r = 2; }
        wm_dirty_surface(top, cr);
        break;
    }
    }
    W32_UNLOCK();
    return r;
}

void share_syscalls_register(void) { ksyscall_register(NR_Surface, (ksyscall_fn)k_Surface); }
