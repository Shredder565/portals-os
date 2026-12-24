/*
 * virtio_gpu.c - virtio-gpu 2D over modern virtio-pci (QEMU
 * "-device virtio-gpu-pci" / "virtio-vga", and many cloud VMs).
 *
 * The framebuffer is a host "resource" (RESOURCE_CREATE_2D, B8G8R8X8)
 * whose pixels live in guest RAM (RESOURCE_ATTACH_BACKING); SET_SCANOUT
 * shows it. Drawing touches only our RAM: present() tells the host which
 * rectangles changed (TRANSFER_TO_HOST_2D + RESOURCE_FLUSH per rectangle).
 * Mode changes create a resource of the new size, show it, and drop the old
 * one. The cursor is a 64x64 ARGB resource on the cursor queue
 * (UPDATE_CURSOR / MOVE_CURSOR): moving it costs one small command and no
 * redraw. EDID (VIRTIO_GPU_F_EDID): GET_EDID. Hot-plug: the device raises a
 * configuration interrupt with VIRTIO_GPU_EVENT_DISPLAY; a kernel thread then
 * re-reads the outputs (GET_DISPLAY_INFO) and tells the listeners.
 *
 * Commands are synchronous: queued, one notify, then we poll the used ring
 * (no queue interrupts), so they can run under the GUI's spinlock. 3D
 * (virgl, VIRTIO_GPU_F_VIRGL) is not used yet.
 */
#include "gpu.h"

#define CTRL_SLOTS 32                       /* commands per batch: 2 descriptors each */
#define SLOT_SZ    4096                     /* command at 0, response at 2048 */
#define CUR_RES    0x7FFF0001u              /* the cursor resource id */
#define MAX_W 2560
#define MAX_H 1600

/* commands and responses (virtio spec 5.7) */
enum {
    CMD_GET_DISPLAY_INFO = 0x0100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT, CMD_RESOURCE_FLUSH,
    CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING, CMD_GET_CAPSET_INFO,
    CMD_GET_CAPSET, CMD_GET_EDID,
    CMD_UPDATE_CURSOR = 0x0300, CMD_MOVE_CURSOR,
    RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO, RESP_OK_CAPSET_INFO, RESP_OK_CAPSET, RESP_OK_EDID,
};
#define FMT_B8G8R8A8 1
#define FMT_B8G8R8X8 2
#define F_EDID 1
#define EVENT_DISPLAY 1

typedef struct { u32 type, flags; u64 fence; u32 ctx, padding; } __attribute__((packed)) vg_hdr;
typedef struct { u32 x, y, w, h; } __attribute__((packed)) vg_rect;
typedef struct { u64 addr; u32 len; u16 flags, next; } __attribute__((packed)) vdesc;

typedef struct {
    u16 size;
    vdesc *desc;
    volatile u16 *avail;                     /* flags, idx, ring[] */
    volatile u8 *used;                       /* flags, idx, {id, len}[] */
    u16 avail_idx, last_used;
    volatile u16 *notify;
    u16 index;
    u8 *buf; u64 buf_phys;
    u64 desc_phys, ring_phys;
} vgq;

typedef struct {
    display_t d;
    pci_dev_t *pci;
    volatile u8 *common, *devcfg, *isr;
    vgq ctrl, cursor;
    int nbatch;                              /* commands queued in ctrl, not yet sent */
    u32 resp_want[CTRL_SLOTS];
    spinlock_t lock;
    int has_edid;
    u8 edid[1024];
    int edid_len;
    u32 scanouts;
    u32 pref_w, pref_h;                      /* the host's wish (GET_DISPLAY_INFO) */
    /* framebuffers: the current one and the console's (kept for the text console) */
    u32 res, res_w, res_h; u64 res_phys; size_t res_pages;
    u32 con_res, con_w, con_h; u64 con_phys;
    u32 next_res;
    /* cursor */
    u32 *cur_px; u64 cur_phys;
    int cur_x, cur_y, cur_hx, cur_hy, cur_shown, cur_ready;
    kevent_t cfg_ev;
    u64 errors;
    volatile u8 *notify_base; u32 notify_mul;
    u16 vga[10];                             /* virtio-vga: the mode of its VGA half (DISPI registers), 0 = off */
    pm_dev_t pm;
} vgpu;

static int n_vgpu;

/* common configuration registers (virtio 1.0, 4.1.4.3) */
#define C_DFSELECT 0x00
#define C_DF       0x04
#define C_GFSELECT 0x08
#define C_GF       0x0C
#define C_MSIX     0x10
#define C_STATUS   0x14
#define C_QSELECT  0x16
#define C_QSIZE    0x18
#define C_QMSIX    0x1A
#define C_QENABLE  0x1C
#define C_QNOTIFY  0x1E
#define C_QDESC    0x20
#define C_QDRIVER  0x28
#define C_QDEVICE  0x30
static inline u8   rd8(volatile u8 *a)  { return *(volatile u8 *)a; }
static inline u16  rd16(volatile u8 *a) { return *(volatile u16 *)a; }
static inline u32  rd32(volatile u8 *a) { return *(volatile u32 *)a; }
static inline void wr8(volatile u8 *a, u8 v)   { *(volatile u8 *)a = v; }
static inline void wr16(volatile u8 *a, u16 v) { *(volatile u16 *)a = v; }
static inline void wr32(volatile u8 *a, u32 v) { *(volatile u32 *)a = v; }

/* Tell the device where queue q is; it starts empty. */
static void program_queue(vgpu *g, vgq *q)
{
    volatile u8 *c = g->common;
    wr16(c + C_QSELECT, q->index);
    wr16(c + C_QSIZE, q->size);
    memset((void *)q->avail, 0, PAGE_SIZE);
    q->avail_idx = q->last_used = 0;
    q->avail[0] = 1;                                          /* VIRTQ_AVAIL_F_NO_INTERRUPT: we poll */
    u64 dp = q->desc_phys, rp = q->ring_phys;
    wr32(c + C_QDESC, (u32)dp);              wr32(c + C_QDESC + 4, (u32)(dp >> 32));
    wr32(c + C_QDRIVER, (u32)rp);            wr32(c + C_QDRIVER + 4, (u32)(rp >> 32));
    wr32(c + C_QDEVICE, (u32)(rp + 2048));   wr32(c + C_QDEVICE + 4, (u32)((rp + 2048) >> 32));
    wr16(c + C_QMSIX, 0xFFFF);
    q->notify = (volatile u16 *)(g->notify_base + (u32)rd16(c + C_QNOTIFY) * g->notify_mul);
    wr16(c + C_QENABLE, 1);
}

static int setup_queue(vgpu *g, vgq *q, u16 idx, u16 want, size_t bufsz)
{
    volatile u8 *c = g->common;
    wr16(c + C_QSELECT, idx);
    u16 max = rd16(c + C_QSIZE);
    if (!max) return -1;
    q->size = max < want ? max : want;
    u64 dp = page_alloc(1), rp = page_alloc(1);              /* descriptors; avail at 0, used at 2048 */
    q->buf_phys = page_alloc((bufsz + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!dp || !rp || !q->buf_phys) return -1;
    q->desc = phys_to_virt(dp);
    q->avail = phys_to_virt(rp);
    q->used = (volatile u8 *)phys_to_virt(rp) + 2048;
    q->buf = phys_to_virt(q->buf_phys);
    q->index = idx;
    q->desc_phys = dp; q->ring_phys = rp;
    program_queue(g, q);
    return 0;
}

static u16 used_idx(vgq *q) { return *(volatile u16 *)(q->used + 2); }

static void kick(vgq *q)
{
    mb();
    q->avail[1] = q->avail_idx;
    mb();
    *q->notify = q->index;
}

/* ---- the control queue: batches of synchronous commands (g->lock held) ---- */
static int ctrl_run(vgpu *g)
{
    vgq *q = &g->ctrl;
    int n = g->nbatch;
    if (!n) return 0;
    g->nbatch = 0;
    kick(q);
    u64 t0 = tick_ms();
    while (used_idx(q) != q->avail_idx) {
        cpu_relax();
        if (tick_ms() - t0 > 3000) { g->errors++; q->last_used = used_idx(q); return -1; }
    }
    mb();
    q->last_used = q->avail_idx;
    int bad = 0;
    for (int i = 0; i < n; i++) {
        vg_hdr *r = (vg_hdr *)(q->buf + (size_t)i * SLOT_SZ + 2048);
        if (r->type != g->resp_want[i]) bad++;
    }
    if (bad) g->errors += bad;
    return bad ? -1 : 0;
}

/* a command buffer in the next slot, header filled in, the rest zeroed */
static void *ctrl_cmd(vgpu *g, u32 type, u32 len, u32 resp_len, u32 resp_type)
{
    vgq *q = &g->ctrl;
    if (g->nbatch == CTRL_SLOTS || g->nbatch * 2 + 2 > q->size) ctrl_run(g);
    int s = g->nbatch++;
    u8 *cmd = q->buf + (size_t)s * SLOT_SZ;
    memset(cmd, 0, len);
    memset(cmd + 2048, 0, resp_len);
    ((vg_hdr *)cmd)->type = type;
    u16 d0 = (u16)(2 * s), d1 = (u16)(2 * s + 1);
    q->desc[d0].addr = q->buf_phys + (u64)s * SLOT_SZ; q->desc[d0].len = len; q->desc[d0].flags = 1; q->desc[d0].next = d1;
    q->desc[d1].addr = q->buf_phys + (u64)s * SLOT_SZ + 2048; q->desc[d1].len = resp_len; q->desc[d1].flags = 2; q->desc[d1].next = 0;
    q->avail[2 + q->avail_idx % q->size] = d0;
    q->avail_idx++;
    g->resp_want[s] = resp_type;
    return cmd;
}
static void *last_resp(vgpu *g) { return g->ctrl.buf + (size_t)(g->nbatch - 1) * SLOT_SZ + 2048; }

static void cmd_create(vgpu *g, u32 res, u32 fmt, u32 w, u32 h)
{
    u32 *c = ctrl_cmd(g, CMD_RESOURCE_CREATE_2D, 40, 24, RESP_OK_NODATA);
    c[6] = res; c[7] = fmt; c[8] = w; c[9] = h;
}
static void cmd_attach(vgpu *g, u32 res, u64 phys, u32 len)
{
    u32 *c = ctrl_cmd(g, CMD_RESOURCE_ATTACH_BACKING, 32 + 16, 24, RESP_OK_NODATA);
    c[6] = res; c[7] = 1;                                     /* one entry: the backing is contiguous */
    *(u64 *)&c[8] = phys; c[10] = len;
}
static void cmd_unref(vgpu *g, u32 res)
{
    u32 *c = ctrl_cmd(g, CMD_RESOURCE_UNREF, 32, 24, RESP_OK_NODATA);
    c[6] = res;
}
static void cmd_scanout(vgpu *g, u32 res, u32 w, u32 h)
{
    u32 *c = ctrl_cmd(g, CMD_SET_SCANOUT, 48, 24, RESP_OK_NODATA);
    c[6] = 0; c[7] = 0; c[8] = w; c[9] = h; c[10] = 0; c[11] = res;   /* scanout 0 */
}
static void cmd_transfer(vgpu *g, u32 res, u32 x, u32 y, u32 w, u32 h, u64 off)
{
    u32 *c = ctrl_cmd(g, CMD_TRANSFER_TO_HOST_2D, 56, 24, RESP_OK_NODATA);
    c[6] = x; c[7] = y; c[8] = w; c[9] = h; *(u64 *)&c[10] = off; c[12] = res;
}
static void cmd_flush(vgpu *g, u32 res, u32 x, u32 y, u32 w, u32 h)
{
    u32 *c = ctrl_cmd(g, CMD_RESOURCE_FLUSH, 48, 24, RESP_OK_NODATA);
    c[6] = x; c[7] = y; c[8] = w; c[9] = h; c[10] = res;
}

/* GET_DISPLAY_INFO: scanout 0's size and state (g->lock held) */
static int read_display_info(vgpu *g)
{
    ctrl_cmd(g, CMD_GET_DISPLAY_INFO, 24, 24 + 16 * 24, RESP_OK_DISPLAY_INFO);
    u32 *r = last_resp(g);
    if (ctrl_run(g)) return -1;
    u32 *pm = r + 6;                                          /* {x, y, w, h, enabled, flags} x 16 */
    g->d.connected = pm[4] != 0;
    if (pm[2] && pm[3]) { g->pref_w = pm[2]; g->pref_h = pm[3]; }
    return 0;
}

static int read_edid_locked(vgpu *g)
{
    if (!g->has_edid) return 0;
    u32 *c = ctrl_cmd(g, CMD_GET_EDID, 32, 24 + 8 + 1024, RESP_OK_EDID);
    c[6] = 0;                                                 /* scanout 0 */
    u32 *r = last_resp(g);
    if (ctrl_run(g)) return 0;
    u32 n = r[6];
    if (n > 1024) n = 1024;
    memcpy(g->edid, (u8 *)(r + 8), n);
    g->edid_len = (int)n;
    return (int)n;
}

/* ---- display_t operations ---------------------------------------------- */
static int vg_get_modes(display_t *d, display_mode_t *out, int max)
{
    vgpu *g = d->priv;
    display_mode_t e[GPU_MAX_MODES];
    int ne = gpu_edid_modes(g->edid, g->edid_len, e, GPU_MAX_MODES);
    return gpu_build_modes(e, ne, MAX_W, MAX_H, 0, g->pref_w << 16 | g->pref_h, &d->mode, out, max);
}

static void set_fb(vgpu *g, u64 phys, u32 w, u32 h)
{
    display_t *d = &g->d;
    d->fb.base = (void *)(uintptr_t)phys;                    /* page_alloc memory: identity mapped (like kmalloc) */
    d->fb.phys = phys;
    d->fb.width = w; d->fb.height = h; d->fb.stride = w;
    d->fb.rshift = 16; d->fb.gshift = 8; d->fb.bshift = 0;   /* B8G8R8X8 in memory = XRGB8888 words */
    d->mode.width = (u16)w; d->mode.height = (u16)h; d->mode.refresh = 60; d->mode.flags = DMODE_CURRENT;
}

static int vg_set_mode(display_t *d, u32 w, u32 h, u32 refresh)
{
    vgpu *g = d->priv;
    (void)refresh;                                            /* the host decides how often it shows frames */
    if (w < 320 || h < 200 || w > MAX_W || h > MAX_H) return -1;
    w &= ~1u;
    if (g->res && w == g->res_w && h == g->res_h) return 0;
    spin_lock(&g->lock);
    u32 old = g->res; u64 old_phys = g->res_phys; size_t old_pages = g->res_pages;
    u32 res; u64 phys; size_t pages = 0;
    if (g->con_res && w == g->con_w && h == g->con_h) {      /* back to the console's framebuffer */
        res = g->con_res; phys = g->con_phys;
    } else {
        pages = ((size_t)w * h * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
        phys = page_alloc(pages);
        if (!phys) { spin_unlock(&g->lock); klog("gpu", "%s: no %llu KB of contiguous memory for %ux%u\n", d->name, (u64)pages * 4, w, h); return -1; }
        res = g->next_res++;
        cmd_create(g, res, FMT_B8G8R8X8, w, h);
        cmd_attach(g, res, phys, (u32)(pages * PAGE_SIZE));
    }
    cmd_scanout(g, res, w, h);
    cmd_transfer(g, res, 0, 0, w, h, 0);
    cmd_flush(g, res, 0, 0, w, h);
    if (ctrl_run(g)) {
        if (pages) { cmd_unref(g, res); ctrl_run(g); page_free(phys, pages); }
        if (old) { cmd_scanout(g, old, g->res_w, g->res_h); ctrl_run(g); }
        spin_unlock(&g->lock);
        return -1;
    }
    if (old && old != g->con_res) {                           /* unref detaches the backing too */
        cmd_unref(g, old);
        ctrl_run(g);
        page_free(old_phys, old_pages);
    }
    g->res = res; g->res_w = w; g->res_h = h; g->res_phys = phys; g->res_pages = pages;
    set_fb(g, phys, w, h);
    spin_unlock(&g->lock);
    return 0;
}

static void vg_present(display_t *d, const display_rect_t *r, int n)
{
    vgpu *g = d->priv;
    if (!g->res) return;
    spin_lock(&g->lock);
    u64 px = 0;
    for (int i = 0; i < n; i++) {
        int x0 = r[i].x < 0 ? 0 : r[i].x, y0 = r[i].y < 0 ? 0 : r[i].y;
        int x1 = r[i].x + r[i].w, y1 = r[i].y + r[i].h;
        if (x1 > (int)g->res_w) x1 = (int)g->res_w;
        if (y1 > (int)g->res_h) y1 = (int)g->res_h;
        if (x1 <= x0 || y1 <= y0) continue;
        u32 w = (u32)(x1 - x0), h = (u32)(y1 - y0);
        cmd_transfer(g, g->res, (u32)x0, (u32)y0, w, h, ((u64)y0 * g->res_w + (u32)x0) * 4);
        cmd_flush(g, g->res, (u32)x0, (u32)y0, w, h);
        px += (u64)w * h;
    }
    ctrl_run(g);
    spin_unlock(&g->lock);
    d->frames++;
    d->present_pixels += px;
    kevent_set(&d->frame_done);
}

/* the cursor queue: one descriptor per command, no answer to wait for */
static void cursor_cmd(vgpu *g, u32 type, u32 res, int x, int y, int hx, int hy)
{
    vgq *q = &g->cursor;
    q->last_used = used_idx(q);
    if ((u16)(q->avail_idx - q->last_used) >= q->size) {      /* all slots busy: wait a moment */
        u64 t0 = tick_ms();
        while ((u16)(q->avail_idx - used_idx(q)) >= q->size && tick_ms() - t0 < 100) cpu_relax();
    }
    u16 s = q->avail_idx % q->size;
    u32 *c = (u32 *)(q->buf + (size_t)s * 64);
    memset(c, 0, 56);
    c[0] = type;
    c[6] = 0; c[7] = (u32)(x < 0 ? 0 : x); c[8] = (u32)(y < 0 ? 0 : y);   /* pos: scanout, x, y */
    c[10] = res; c[11] = (u32)hx; c[12] = (u32)hy;
    q->desc[s].addr = q->buf_phys + (u64)s * 64; q->desc[s].len = 56; q->desc[s].flags = 0; q->desc[s].next = 0;
    q->avail[2 + s] = s;
    q->avail_idx++;
    kick(q);
}

static int vg_cursor_image(display_t *d, const u32 *argb, int w, int h, int hotx, int hoty)
{
    vgpu *g = d->priv;
    spin_lock(&g->lock);
    if (!argb) {
        g->cur_shown = 0;
        cursor_cmd(g, CMD_UPDATE_CURSOR, 0, g->cur_x, g->cur_y, 0, 0);
        spin_unlock(&g->lock);
        return 0;
    }
    if (w > 64 || h > 64 || w < 1 || h < 1) { spin_unlock(&g->lock); return -1; }
    if (!g->cur_ready) {
        g->cur_phys = page_alloc(4);
        if (!g->cur_phys) { spin_unlock(&g->lock); return -1; }
        g->cur_px = phys_to_virt(g->cur_phys);
        cmd_create(g, CUR_RES, FMT_B8G8R8A8, 64, 64);
        cmd_attach(g, CUR_RES, g->cur_phys, 64 * 64 * 4);
        if (ctrl_run(g)) { spin_unlock(&g->lock); return -1; }
        g->cur_ready = 1;
    }
    memset(g->cur_px, 0, 64 * 64 * 4);
    for (int y = 0; y < h; y++) memcpy(g->cur_px + y * 64, argb + y * w, (size_t)w * 4);
    cmd_transfer(g, CUR_RES, 0, 0, 64, 64, 0);
    int r = ctrl_run(g);
    g->cur_hx = hotx; g->cur_hy = hoty; g->cur_shown = 1;
    cursor_cmd(g, CMD_UPDATE_CURSOR, CUR_RES, g->cur_x, g->cur_y, hotx, hoty);
    spin_unlock(&g->lock);
    return r;
}

static void vg_cursor_move(display_t *d, int x, int y)
{
    vgpu *g = d->priv;
    spin_lock(&g->lock);
    g->cur_x = x; g->cur_y = y;
    if (g->cur_shown) cursor_cmd(g, CMD_MOVE_CURSOR, CUR_RES, x, y, g->cur_hx, g->cur_hy);
    spin_unlock(&g->lock);
}

static int vg_read_edid(display_t *d, u8 *buf, int len)
{
    vgpu *g = d->priv;
    int n = g->edid_len < len ? g->edid_len : len;
    memcpy(buf, g->edid, (size_t)n);
    return n;
}

/* ---- hot-plug: configuration-change interrupt -> thread ----------------- */
static void vg_irq(int vector, void *ctx)
{
    (void)vector;
    vgpu *g = ctx;
    u8 isr = rd8(g->isr);                                     /* reading acknowledges it */
    if (isr & 2) kevent_set(&g->cfg_ev);
}

static void hotplug_thread(void *arg)
{
    vgpu *g = arg;
    for (;;) {
        if (kevent_wait(&g->cfg_ev, KWAIT_INFINITE) < 0) return;
        u32 ev = rd32(g->devcfg + 0);
        if (!(ev & EVENT_DISPLAY)) continue;
        wr32(g->devcfg + 4, ev);                              /* events_clear */
        int was = g->d.connected;
        u32 pw = g->pref_w, ph = g->pref_h;
        spin_lock(&g->lock);
        read_display_info(g);
        read_edid_locked(g);
        spin_unlock(&g->lock);
        klog("gpu", "%s: output %s, host wants %ux%u\n", g->d.name, g->d.connected ? "connected" : "disconnected", g->pref_w, g->pref_h);
        if (was != g->d.connected || pw != g->pref_w || ph != g->pref_h) display_event(&g->d, DISPLAY_EV_HOTPLUG);
    }
}

/* Reset, features (EDID if offered; no virgl): 0 when the queues may be set up. */
static int vg_reset(vgpu *g)
{
    volatile u8 *c = g->common;
    wr8(c + C_STATUS, 0);
    for (int i = 0; i < 100000 && rd8(c + C_STATUS); i++) udelay(1);
    wr8(c + C_STATUS, 1 | 2);                                 /* ACKNOWLEDGE | DRIVER */
    wr32(c + C_DFSELECT, 0);
    u32 f0 = rd32(c + C_DF);
    wr32(c + C_DFSELECT, 1);
    u32 f1 = rd32(c + C_DF);
    if (!(f1 & 1)) { klog("gpu", "virtio-gpu: device lacks VIRTIO_F_VERSION_1\n"); return -1; }
    g->has_edid = (f0 >> F_EDID) & 1;
    wr32(c + C_GFSELECT, 0); wr32(c + C_GF, g->has_edid ? 1u << F_EDID : 0);   /* no virgl (3D) yet */
    wr32(c + C_GFSELECT, 1); wr32(c + C_GF, 1);
    wr8(c + C_STATUS, 1 | 2 | 8);                             /* FEATURES_OK */
    if (!(rd8(c + C_STATUS) & 8)) { klog("gpu", "virtio-gpu: features refused\n"); return -1; }
    wr16(c + C_MSIX, 0xFFFF);
    return 0;
}

/* S3 (kapi.h): the host forgot every resource; their pixels are in our RAM. */
static int vg_pm_suspend(void *ctx)
{
    vgpu *g = ctx;
    g->vga[4] = 0;
    if (g->pci->class_code == 3 && g->pci->subclass == 0)     /* the firmware's framebuffer, where the text console may be */
        for (u16 i = 0; i < 10; i++) { outw(0x1CE, i); g->vga[i] = inw(0x1CF); }
    if ((g->vga[0] & 0xFFF0) != 0xB0C0) g->vga[4] = 0;
    wr8(g->common + C_STATUS, 0);
    return 0;
}
static void vga_restore(vgpu *g)
{
    static const u8 order[] = { 3, 1, 2, 5, 4, 6, 8, 9 };     /* depth, size, bank, on, then the virtual width and the offsets */
    if (!(g->vga[4] & 1)) return;
    outw(0x1CE, 4); outw(0x1CF, 0);
    for (unsigned i = 0; i < sizeof order; i++) { outw(0x1CE, order[i]); outw(0x1CF, order[i] == 4 ? 0x41 : g->vga[order[i]]); }
    (void)inb(0x3DA); outb(0x3C0, 0x20);                      /* palette address source on: not blanked */
}
static int vg_pm_resume(void *ctx)
{
    vgpu *g = ctx;
    vga_restore(g);
    if (vg_reset(g)) return -1;
    program_queue(g, &g->ctrl);
    program_queue(g, &g->cursor);
    wr8(g->common + C_STATUS, 1 | 2 | 8 | 4);                 /* DRIVER_OK */
    spin_lock(&g->lock);
    g->nbatch = 0;
    if (g->con_res) {
        cmd_create(g, g->con_res, FMT_B8G8R8X8, g->con_w, g->con_h);
        cmd_attach(g, g->con_res, g->con_phys, (u32)(((u64)g->con_w * g->con_h * 4 + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)));
    }
    if (g->res && g->res != g->con_res) {
        cmd_create(g, g->res, FMT_B8G8R8X8, g->res_w, g->res_h);
        cmd_attach(g, g->res, g->res_phys, (u32)(g->res_pages * PAGE_SIZE));
    }
    if (g->res) {
        cmd_scanout(g, g->res, g->res_w, g->res_h);
        cmd_transfer(g, g->res, 0, 0, g->res_w, g->res_h, 0);
        cmd_flush(g, g->res, 0, 0, g->res_w, g->res_h);
    }
    if (g->cur_ready) {
        cmd_create(g, CUR_RES, FMT_B8G8R8A8, 64, 64);
        cmd_attach(g, CUR_RES, g->cur_phys, 64 * 64 * 4);
        cmd_transfer(g, CUR_RES, 0, 0, 64, 64, 0);
    }
    int r = ctrl_run(g);
    if (g->cur_ready && g->cur_shown) cursor_cmd(g, CMD_UPDATE_CURSOR, CUR_RES, g->cur_x, g->cur_y, g->cur_hx, g->cur_hy);
    spin_unlock(&g->lock);
    return r;
}

/* ---- probe -------------------------------------------------------------- */
static int vg_probe(pci_dev_t *pci)
{
    if (pci->vendor_id != 0x1AF4 || pci->device_id != 0x1050) return -1;
    vgpu *g = kzalloc(sizeof *g);
    if (!g) return -1;
    g->pci = pci;
    pci_enable(pci, 1);
    volatile u8 *notify = NULL;
    u32 notify_mul = 0;
    u8 p = pci_read8(pci, 0x34) & 0xFC;
    for (int n = 0; p && n < 32; n++, p = pci_read8(pci, (u16)(p + 1)) & 0xFC) {
        if (pci_read8(pci, p) != 0x09) continue;              /* vendor-specific: virtio structures */
        u8 type = pci_read8(pci, (u16)(p + 3)), bar = pci_read8(pci, (u16)(p + 4));
        u32 off = pci_read32(pci, (u16)(p + 8));
        if (bar > 5 || (pci->bar_flags[bar] & PCI_BAR_IO) || !pci->bar[bar]) continue;
        u8 *base = pci_map_bar(pci, bar);
        if (!base) continue;
        if (type == 1 && !g->common) g->common = base + off;
        if (type == 2 && !notify) { notify = base + off; notify_mul = pci_read32(pci, (u16)(p + 16)); }
        if (type == 3 && !g->isr) g->isr = base + off;
        if (type == 4 && !g->devcfg) g->devcfg = base + off;
    }
    if (!g->common || !notify || !g->isr || !g->devcfg) { klog("gpu", "virtio-gpu: no modern (1.0) interface\n"); kfree(g); return -1; }

    volatile u8 *c = g->common;
    g->notify_base = notify; g->notify_mul = notify_mul;
    if (vg_reset(g)) { kfree(g); return -1; }
    if (setup_queue(g, &g->ctrl, 0, CTRL_SLOTS * 2, (size_t)CTRL_SLOTS * SLOT_SZ) ||
        setup_queue(g, &g->cursor, 1, 16, 16 * 64)) {
        klog("gpu", "virtio-gpu: queue setup failed\n");
        return -1;
    }
    kevent_init(&g->cfg_ev, 0, 0);
    int vec = irq_register_pci(pci, vg_irq, g);
    wr8(c + C_STATUS, 1 | 2 | 8 | 4);                         /* DRIVER_OK */
    g->scanouts = rd32(g->devcfg + 8);
    g->next_res = 1;

    display_t *d = &g->d;
    fmt_snprintf(d->name, sizeof d->name, "virtio-gpu%d", n_vgpu++);
    d->desc = "virtio-gpu 2D (virtio 1.0)";
    d->caps = DCAP_MODESET | DCAP_PRESENT | DCAP_CURSOR | DCAP_FB_RAM | (vec >= 0 ? DCAP_HOTPLUG : 0) | (g->has_edid ? DCAP_EDID : 0);
    d->max_width = MAX_W; d->max_height = MAX_H;
    d->priv = g;
    d->get_modes = vg_get_modes;
    d->set_mode = vg_set_mode;
    d->present = vg_present;
    d->cursor_image = vg_cursor_image;
    d->cursor_move = vg_cursor_move;
    d->read_edid = vg_read_edid;
    kevent_init(&d->frame_done, 0, 0);
    pci->driver_data = g;

    spin_lock(&g->lock);
    int ok = read_display_info(g) == 0;
    read_edid_locked(g);
    spin_unlock(&g->lock);
    if (!ok) { klog("gpu", "virtio-gpu: GET_DISPLAY_INFO failed\n"); return -1; }
    if (!g->pref_w) { g->pref_w = 1024; g->pref_h = 768; }
    display_mode_t e[GPU_MAX_MODES];
    int ne = gpu_edid_modes(g->edid, g->edid_len, e, GPU_MAX_MODES);
    u32 pw = g->pref_w, ph = g->pref_h;
    for (int i = 0; i < ne; i++) if (e[i].flags & DMODE_PREFERRED) { pw = e[i].width; ph = e[i].height; }
    char mon[16];
    gpu_edid_name(g->edid, g->edid_len, mon, sizeof mon);
    klog("gpu", "%s: PCI %02x:%02x.%x, %u scanout(s), output %s, EDID %s%s%s, host size %ux%u, %s\n", d->name, pci->bus, pci->dev, pci->fn,
         g->scanouts, d->connected ? "connected" : "off", g->edid_len ? "yes (monitor \"" : "no", mon, g->edid_len ? "\")" : "",
         g->pref_w, g->pref_h, vec >= 0 ? "hot-plug interrupt on" : "no interrupt (no hot-plug)");

    /* Without a firmware framebuffer (the firmware drives virtio-gpu "Blt only")
     * show the preferred mode now: the text console moves onto it. */
    if (!fb_get()) {
        if (vg_set_mode(d, pw, ph, 0) == 0) { g->con_res = g->res; g->con_w = g->res_w; g->con_h = g->res_h; g->con_phys = g->res_phys; }
    }
    g->pm = (pm_dev_t){ .name = d->name, .pci = pci, .order = PM_DISPLAY, .suspend = vg_pm_suspend, .resume = vg_pm_resume, .ctx = g };
    pm_register(&g->pm);
    display_register(d);
    gpu_log_modes(d);
    if (vec >= 0) kthread_create("virtio-gpu-hp", hotplug_thread, g);
    return 0;
}

static driver_t virtio_gpu_driver = { "virtio-gpu", NULL, vg_probe };
KAPI_DRIVER(virtio_gpu_driver);
