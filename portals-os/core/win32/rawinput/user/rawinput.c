/*
 * rawinput.c - raw input (user32: RegisterRawInputDevices, WM_INPUT,
 * GetRawInputData ...) for keyboard, mouse and HID game controllers, inside
 * portals.dll. The kernel keeps a record of the last events (GAMEPAD_SYS
 * PADOP_RAW, drivers/input/gamepad_sys.c); a thread per process that
 * registered for something reads it and posts WM_INPUT with a handle to a copy
 * of the event. The last 512 are kept: a program that falls further behind
 * gets an error for the old ones, as when Windows' queue overflows.
 *
 * All keyboards are one device and all mice are one device (the kernel's input
 * queue does not tell them apart). RIDEV_NOLEGACY is accepted but WM_KEYDOWN /
 * WM_MOUSEMOVE still come: a program that asked not to have them ignores them.
 * CreateFile on a device name does not work (no HID device files yet); what a
 * report means is told by hid.dll's HidP_* functions (hidp.c).
 */
#include "../../mmdevapi/media.h"
#include "../../xinput/gamepad_abi.h"
#include "rawin.h"

USER_SYSCALL(RiGamepad, 0x1E60);

typedef struct { u16 page, usage; u32 flags; HANDLE hwnd; } RID;          /* RAWINPUTDEVICE */
typedef struct { u32 type, size; HANDLE dev; uptr wparam; } RHDR;         /* RAWINPUTHEADER: 24 bytes (16) */
typedef struct { RHDR h; union {
    struct { u16 flags, pad; u16 bflags, bdata; u32 raw; s32 x, y; u32 extra; } m;
    struct { u16 make, flags, res, vkey; u32 msg, extra; } k;
    struct { u32 size, count; u8 data[80]; } hid;
} u; } RINPUT;
_Static_assert(sizeof(RHDR) == ON64(24, 16) && sizeof(((RINPUT *)0)->u.m) == 24, "raw input structures");
#define RIDEV_REMOVE 1
#define RIDEV_EXCLUDE 0x10
#define RIDEV_PAGEONLY 0x20
#define RIDEV_INPUTSINK 0x100
#define RIDEV_EXINPUTSINK 0x1000
#define RIDEV_DEVNOTIFY 0x2000
#define DEV_MOUSE ((HANDLE)0x00010003ull)
#define DEV_KBD   ((HANDLE)0x00010005ull)
#define DEV_PAD(id) ((HANDLE)(0x01000000ull + (u64)(id) * 2 + 1))
#define PAD_OF(h) (((uptr)(h) - 0x01000001ull) / 2)
#define IS_PAD(h) ((uptr)(h) >= 0x01000001ull && (uptr)(h) < 0xFFFF0000ull && ((uptr)(h) & 1))

typedef BOOL (WINAPI *post_fn)(HANDLE, UINT, uptr, sptr);
typedef HANDLE (WINAPI *hwnd_fn)(void);
typedef u32 (WINAPI *wpid_fn)(HANDLE, u32 *);
typedef void (WINAPI *sle_fn)(u32);
static void set_err(u32 e) { DLLFN(f, "kernel32.dll", "SetLastError", sle_fn); if (f) f(e); }

static ulock_t lk;
static RID regs[32];
static int nreg;
#define NQ 512
static struct { u32 seq; u32 size; RINPUT r; u8 fetched; } *q;            /* seq = the event's number (0 = empty) */
static u32 q_next = 1, buf_next = 1;
static volatile int running;

int rawin_pad_info(u32 id, pad_info *inf)
{
    for (u64 k = 0; KCALL(RiGamepad, KA(PADOP_ENUM), k, inf, 0ull) == 0; k++) if (inf->id == id) return 1;
    return 0;
}

static const RID *match(u16 page, u16 usage)                              /* lk held */
{
    const RID *r = NULL;
    for (int i = 0; i < nreg; i++) {
        if (regs[i].page != page) continue;
        if (regs[i].flags & RIDEV_EXCLUDE) { if (regs[i].usage == usage) return NULL; continue; }
        if (regs[i].usage == usage) return &regs[i];
        if (regs[i].flags & RIDEV_PAGEONLY) r = &regs[i];
    }
    return r;
}

static void deliver(const raw_rec *e)
{
    static u16 pad_usage_id[8]; static u32 pad_usage_of[8];
    DLLFN(post, "user32.dll", "PostMessageW", post_fn);
    DLLFN(fgw, "user32.dll", "GetForegroundWindow", hwnd_fn);
    u16 usage = 2;
    if (e->type == RAW_KEY) usage = 6;
    else if (e->type == RAW_HID || e->type == RAW_CHANGE) {
        int s = (int)(e->dev % 8);
        if (pad_usage_of[s] != e->dev || !pad_usage_id[s]) {
            pad_info i;
            if (rawin_pad_info(e->dev, &i)) { pad_usage_of[s] = e->dev; pad_usage_id[s] = (u16)i.usage; }
            else if (pad_usage_of[s] != e->dev) return;
        }
        usage = pad_usage_id[s];
    }
    ulock(&lk);
    const RID *m = match(1, usage);
    RID r = m ? *m : (RID){ 0 };
    uunlock(&lk);
    if (!m || !post) return;
    int fg = e->fg == cur->pid;
    HANDLE w = r.hwnd ? r.hwnd : fg && fgw ? fgw() : NULL;
    if (e->type == RAW_CHANGE) { if ((r.flags & RIDEV_DEVNOTIFY) && w) post(w, 0x00FE, e->down ? 1 : 2, (sptr)DEV_PAD(e->dev)); return; }
    if (!w || (!fg && !((r.flags & RIDEV_INPUTSINK) && r.hwnd))) return;
    RINPUT x;
    memset(&x, 0, sizeof x);
    x.h.wparam = !fg;
    if (e->type == RAW_KEY) {
        x.h.type = 1; x.h.size = 40; x.h.dev = DEV_KBD;
        x.u.k.make = e->sc & 0x7F; x.u.k.flags = (u16)((e->down ? 0 : 1) | (e->sc >> 8 == 0xE0 ? 2 : 0));
        u16 vk = e->vk;                                                   /* left / right variants are told by the scan code */
        if (vk == 0xA0 || vk == 0xA1) vk = 0x10; else if (vk == 0xA2 || vk == 0xA3) vk = 0x11; else if (vk == 0xA4 || vk == 0xA5) vk = 0x12;
        x.u.k.vkey = vk;
        x.u.k.msg = vk == 0x12 ? (e->down ? 0x104 : 0x105) : (e->down ? 0x100 : 0x101);
    } else if (e->type == RAW_MOUSE) {
        x.h.type = 0; x.h.size = 48; x.h.dev = DEV_MOUSE;
        x.u.m.flags = e->absolute ? 1 : 0; x.u.m.x = e->dx; x.u.m.y = e->dy;
        u32 ch = e->buttons ^ e->prev_buttons;
        for (int b = 0; b < 5; b++) if (ch & (1u << b)) {
            x.u.m.bflags |= (u16)(1u << (2 * b + ((e->buttons >> b) & 1 ? 0 : 1)));
            if (b >= 3) x.u.m.bdata = (u16)(b - 2);
        }
        if (e->wheel) { x.u.m.bflags |= 0x400; x.u.m.bdata = (u16)(s16)e->wheel; }
        else if (e->hwheel) { x.u.m.bflags |= 0x800; x.u.m.bdata = (u16)(s16)e->hwheel; }
    } else {
        x.h.type = 2; x.h.dev = DEV_PAD(e->dev);
        x.u.hid.size = e->len; x.u.hid.count = 1;
        memcpy(x.u.hid.data, e->data, e->len);
        x.h.size = 32 + e->len;
    }
    ulock(&lk);
    u32 n = q_next++;
    int s = (int)(n % NQ);
    q[s].seq = n; q[s].size = x.h.size; q[s].r = x; q[s].fetched = 0;
    uunlock(&lk);
    post(w, 0x00FF, !fg, (s64)(0x40000000ull + n));                       /* RIM_INPUT / RIM_INPUTSINK */
}

static u32 WINAPI reader(void *arg)
{
    (void)arg;
    u64 cursor = ~0ull;
    raw_rec e;
    while (nreg) if (KCALL(RiGamepad, KA(PADOP_RAW), &cursor, &e, 500ull) == 1) deliver(&e);
    running = 0;
    return 0;
}

static BOOL WINAPI RegisterRawInputDevices(const RID *d, UINT n, UINT cb)
{
    if (!d || !n || cb != sizeof(RID)) { set_err(87); return FALSE; }
    for (UINT i = 0; i < n; i++) if ((d[i].flags & RIDEV_REMOVE) && d[i].hwnd) { set_err(87); return FALSE; }
    for (UINT i = 0; i < n; i++) if ((d[i].flags & RIDEV_INPUTSINK) && !d[i].hwnd) { set_err(87); return FALSE; }
    ulock(&lk);
    if (!q && !(q = proc_alloc(NQ * sizeof *q))) { uunlock(&lk); set_err(8); return FALSE; }
    if (q_next == 1) memset(q, 0, NQ * sizeof *q);
    for (UINT i = 0; i < n; i++) {
        int k = 0;
        while (k < nreg && !(regs[k].page == d[i].page && regs[k].usage == d[i].usage)) k++;
        if (d[i].flags & RIDEV_REMOVE) { if (k < nreg) { regs[k] = regs[--nreg]; } }
        else if (k < 32) { regs[k] = d[i]; if (k == nreg) nreg++; }
    }
    int go = nreg && !running;
    if (go) running = 1;
    uunlock(&lk);
    if (go) { HANDLE t = m_thread(reader, NULL, 2); if (t) m_close(t); else running = 0; }
    return TRUE;
}
static UINT WINAPI GetRegisteredRawInputDevices(RID *d, UINT *n, UINT cb)
{
    if (!n || cb != sizeof(RID)) { set_err(87); return (UINT)-1; }
    ulock(&lk);
    UINT have = (UINT)nreg, cap = *n;
    *n = have;
    if (d && cap >= have) memcpy(d, regs, have * sizeof *d);
    uunlock(&lk);
    if (!d) return 0;
    if (cap < have) { set_err(122); return (UINT)-1; }
    return have;
}

static UINT WINAPI GetRawInputData(HANDLE h, UINT cmd, void *out, UINT *size, UINT hdr)
{
    if (!size || hdr != sizeof(RHDR) || (cmd != 0x10000003 && cmd != 0x10000005)) { set_err(87); return (UINT)-1; }
    u32 n = (u32)((uptr)h - 0x40000000ull);
    RINPUT r;
    u32 sz = 0;
    ulock(&lk);
    if (q && n && q[n % NQ].seq == n) { r = q[n % NQ].r; sz = q[n % NQ].size; if (out) q[n % NQ].fetched = 1; }
    uunlock(&lk);
    if (!sz) { set_err(6); return (UINT)-1; }                             /* no such event (or too old) */
    if (cmd == 0x10000005) sz = sizeof(RHDR);                             /* RID_HEADER */
    if (!out) { *size = sz; return 0; }
    if (*size < sz) { *size = sz; set_err(122); return (UINT)-1; }
    memcpy(out, &r, sz);
    return sz;
}
static UINT WINAPI GetRawInputBuffer(u8 *out, UINT *size, UINT hdr)
{
    if (!size || hdr != sizeof(RHDR)) { set_err(87); return (UINT)-1; }
    UINT used = 0, n = 0, need = 0;
    ulock(&lk);
    if (q) {
        if (q_next - buf_next > NQ - 1) buf_next = q_next - (NQ - 1);
        while (buf_next != q_next) {
            int s = (int)(buf_next % NQ);
            u32 sz = (q[s].size + 7) & ~7u;
            if (q[s].seq != buf_next || q[s].fetched) { buf_next++; continue; }
            if (!out || used + sz > *size) { need = sz; break; }
            memset(out + used, 0, sz);
            memcpy(out + used, &q[s].r, q[s].size);
            q[s].fetched = 1;
            used += sz; n++; buf_next++;
        }
    }
    uunlock(&lk);
    if (!out) { *size = need; return 0; }
    if (!n && need) { *size = need; set_err(122); return (UINT)-1; }
    return n;
}

typedef struct { HANDLE h; u32 type; } RIDLIST;
static UINT WINAPI GetRawInputDeviceList(RIDLIST *l, UINT *n, UINT cb)
{
    if (!n || cb != 16) { set_err(87); return (UINT)-1; }
    pad_info i;
    UINT have = 2, cap = *n;
    if (l && cap >= 1) { l[0].h = DEV_KBD; l[0].type = 1; }
    if (l && cap >= 2) { l[1].h = DEV_MOUSE; l[1].type = 0; }
    for (u64 k = 0; KCALL(RiGamepad, KA(PADOP_ENUM), k, &i, 0ull) == 0; k++) {
        if (!i.hid) continue;                                             /* Xbox pads: no HID reports to give (XInput has them) */
        if (l && have < cap) { l[have].h = DEV_PAD(i.id); l[have].type = 2; }
        have++;
    }
    if (!l) { *n = have; return 0; }
    if (cap < have) { *n = have; set_err(122); return (UINT)-1; }
    return have;
}

void rawin_pad_path(const pad_info *i, char *o, int n)
{
    fmt_snprintf(o, (size_t)n, "\\\\?\\HID#VID_%04X&PID_%04X%s#7&%x&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}", i->vid, i->pid,
                 i->xslot >= 0 ? "&IG_00" : "", 0x1A2B0000u + i->id);
}
static UINT device_info(HANDLE h, UINT cmd, void *out, UINT *size, int wide)
{
    pad_info i;
    memset(&i, 0, sizeof i);
    if (!size) { set_err(87); return (UINT)-1; }
    if (h != DEV_KBD && h != DEV_MOUSE && (!IS_PAD(h) || !rawin_pad_info((u32)PAD_OF(h), &i))) { set_err(6); return (UINT)-1; }
    if (cmd == 0x20000007) {                                              /* RIDI_DEVICENAME: *size counts characters */
        char p[160];
        if (h == DEV_KBD) strcpy(p, "\\\\?\\ACPI#PNP0303#4&1&0#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}");
        else if (h == DEV_MOUSE) strcpy(p, "\\\\?\\HID#VID_0627&PID_0001#6&1&0&0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}");
        else rawin_pad_path(&i, p, sizeof p);
        UINT n = (UINT)strlen(p) + 1;
        if (!out) { *size = n; return 0; }
        if (*size < n) { *size = n; set_err(122); return (UINT)-1; }
        if (wide) a2w_(p, out, (int)n); else memcpy(out, p, n);
        return n;
    }
    if (cmd == 0x2000000B) {                                              /* RIDI_DEVICEINFO: RID_DEVICE_INFO, 32 bytes */
        if (!out) { *size = 32; return 0; }
        if (*size < 32) { *size = 32; set_err(122); return (UINT)-1; }
        u32 *o = out;
        memset(o, 0, 32);
        o[0] = 32;
        if (h == DEV_KBD) { o[1] = 1; o[2] = 4; o[4] = 1; o[5] = 12; o[6] = 3; o[7] = 104; }
        else if (h == DEV_MOUSE) { o[2] = 0x62; o[3] = 5; o[4] = 125; }
        else { o[1] = 2; o[2] = i.vid; o[3] = i.pid; o[4] = i.version; o[5] = 1u | (u32)i.usage << 16; }
        return 32;
    }
    if (cmd == 0x20000005) {                                              /* RIDI_PREPARSEDDATA */
        if (!IS_PAD(h)) { *size = 0; return 0; }
        u32 need = hidp_preparsed_size();
        if (!out) { *size = need; return 0; }
        if (*size < need) { *size = need; set_err(122); return (UINT)-1; }
        u8 *d = proc_alloc(4096);
        if (!d) { set_err(8); return (UINT)-1; }
        u32 n = (u32)KCALL(RiGamepad, KA(PADOP_RDESC), KA(i.id), d, 4096ull);
        int ok = n && n <= 4096 && hidp_preparse(d, (int)n, out);
        proc_free(d);
        if (!ok) { set_err(31); return (UINT)-1; }
        return need;
    }
    set_err(87);
    return (UINT)-1;
}
static UINT WINAPI GetRawInputDeviceInfoA(HANDLE h, UINT cmd, void *out, UINT *size) { return device_info(h, cmd, out, size, 0); }
static UINT WINAPI GetRawInputDeviceInfoW(HANDLE h, UINT cmd, void *out, UINT *size) { return device_info(h, cmd, out, size, 1); }
static sptr WINAPI DefRawInputProc(void **in, int n, UINT hdr) { (void)in; (void)n; return hdr == sizeof(RHDR) ? 0 : -1; }

#define E(n) { #n, (void *)n }
static const export_t rawin_exports[] = {
    E(DefRawInputProc), E(GetRawInputBuffer), E(GetRawInputData), E(GetRawInputDeviceInfoA), E(GetRawInputDeviceInfoW), E(GetRawInputDeviceList),
    E(GetRegisteredRawInputDevices), E(RegisterRawInputDevices), { NULL, NULL }
};
USER_DLL(rawinput, "user32.dll", rawin_exports);
