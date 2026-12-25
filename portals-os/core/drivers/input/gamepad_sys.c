/*
 * gamepad_sys.c - the kernel's list of game controllers, their XInput slots,
 * and the record of raw input that raw-input and DirectInput programs read.
 * System call GAMEPAD_SYS (win32/xinput/gamepad_abi.h).
 *
 * Locking: one spinlock (pl, interrupts off) for the list, every state and the
 * raw ring; nothing blocks under it. Drivers call pad_add / pad_remove from
 * the USB thread and pad_input from interrupt context. A pad's rumble()
 * callback only notes the wish and defers the transfer to the USB thread, so
 * it may be called under the lock; after pad_remove nobody calls it.
 *
 * XInput slots: Xbox pads, and also PlayStation pads (Windows leaves those out,
 * and then most games need a helper program to use one). dinput8 and raw
 * input mark every pad that has a slot with "IG_" in its device path, as
 * Windows does for Xbox pads, so a program that reads both XInput and
 * DirectInput does not see one pad twice.
 *
 * Raw input is a ring of the last events: keys, mouse movement, HID reports.
 * What it gives away is limited like the rest of the GUI: nothing is recorded
 * while a secure desktop is up (logon screen, consent prompt), and keys and
 * mouse are withheld from a program whose integrity level is below the
 * foreground window's.
 * A program that ends with the motors running does not leave them on.
 */
#define GAMEPAD_IMPL
#include "gamepad.h"

u32 rawin_foreground_pid(void) __attribute__((weak));        /* win32/rawinput/kernel */
void rawin_devices_changed(void) __attribute__((weak));
int wm_secure_any(void) __attribute__((weak));
u32 se_current_il(void) __attribute__((weak));
u32 se_pid_il(u32 pid) __attribute__((weak));
extern void (*volatile input_tap_hook)(const input_event_t *e);      /* src/devices.c */
extern void (*volatile input_activity_hook)(void);

#define NRAW 256
static spinlock_t pl = SPINLOCK_INIT;
static pad_dev *pads;
static u32 next_id = 1;
static raw_rec *ring;
static u64 raw_seq;                         /* records written so far */
static volatile u64 raw_read_ms;            /* somebody reads: HID reports are worth copying */
static kevent_t raw_ev;
static u32 mouse_btn;

static raw_rec *raw_new(u32 type, u32 dev)                   /* pl held */
{
    if (!ring) return NULL;
    raw_rec *r = &ring[raw_seq % NRAW];
    memset(r, 0, sizeof *r);
    r->type = type; r->dev = dev; r->time = (u32)tick_ms();
    return r;
}
static void raw_commit(void) { raw_seq++; kevent_set(&raw_ev); }

static void tap(const input_event_t *e)
{
    if (wm_secure_any && wm_secure_any()) return;
    if (!raw_read_ms || tick_ms() - raw_read_ms > 2000) { if (e->type == INPUT_MOUSE) mouse_btn = e->buttons; return; }
    u64 f = spin_lock_irqsave(&pl);
    raw_rec *r = NULL;
    if (e->type == INPUT_KEY && (r = raw_new(RAW_KEY, 0))) { r->sc = e->scancode; r->vk = e->vk; r->down = e->pressed; raw_commit(); }
    else if (e->type == INPUT_MOUSE && (r = raw_new(RAW_MOUSE, 0))) {
        int hi = e->pressed & INPUT_MOUSE_HIRES, w = hi ? e->dz : e->dz * 120;
        r->absolute = (e->pressed & INPUT_MOUSE_ABSOLUTE) != 0;
        r->dx = e->dx; r->dy = e->dy;
        if (e->pressed & INPUT_MOUSE_HWHEEL) r->hwheel = w; else r->wheel = w;
        r->prev_buttons = mouse_btn;
        r->buttons = mouse_btn = e->buttons;
        raw_commit();
    }
    spin_unlock_irqrestore(&pl, f);
}

static void raw_change(u32 id, int came)
{
    u64 f = spin_lock_irqsave(&pl);
    raw_rec *r = raw_new(RAW_CHANGE, id);
    if (r) { r->down = came; raw_commit(); }
    spin_unlock_irqrestore(&pl, f);
    if (rawin_devices_changed) rawin_devices_changed();      /* WM_DEVICECHANGE */
}

/* ---- drivers ---------------------------------------------------------------------- */
void pad_add(pad_dev *p)
{
    if (!raw_ev.type) kevent_init(&raw_ev, 1, 0);
    pad_neutral(&p->st);
    p->info.xslot = -1;
    u64 f = spin_lock_irqsave(&pl);
    p->info.id = next_id++;
    if (p->info.kind != PAD_KIND_GENERIC)
        for (int s = 0; s < 4 && p->info.xslot < 0; s++) {
            int used = 0;
            for (pad_dev *q = pads; q; q = q->next) if (q->info.xslot == s) used = 1;
            if (!used) p->info.xslot = s;
        }
    p->present = 1;
    p->next = NULL;
    pad_dev **pp = &pads;
    while (*pp) pp = &(*pp)->next;
    *pp = p;
    spin_unlock_irqrestore(&pl, f);
    klog("input", "game controller %u: %s (%04x:%04x), %d buttons, %d axes%s%s\n", p->info.id, p->info.name, p->info.vid, p->info.pid,
         p->info.nbtn, p->info.naxes, p->info.motors ? ", vibration" : "", p->info.xslot < 0 ? "" : ", XInput");
    raw_change(p->info.id, 1);
}

void pad_remove(pad_dev *p)
{
    u64 f = spin_lock_irqsave(&pl);
    int was = p->present;
    p->present = 0;
    for (pad_dev **pp = &pads; *pp; pp = &(*pp)->next) if (*pp == p) { *pp = p->next; break; }
    spin_unlock_irqrestore(&pl, f);
    if (!was) return;
    klog("input", "game controller %u (%s) is gone\n", p->info.id, p->info.name);
    raw_change(p->info.id, 0);
}

void pad_input(pad_dev *p, const pad_state *st, const u8 *raw, int rawlen)
{
    int changed = 0;
    u64 f = spin_lock_irqsave(&pl);
    if (p->present) {
        pad_state n = *st;
        n.packet = p->st.packet;
        if (memcmp(&n, &p->st, sizeof n)) { n.packet++; p->st = n; changed = 1; }
        if (raw && rawlen > 0 && raw_read_ms && tick_ms() - raw_read_ms <= 2000) {
            raw_rec *r = raw_new(RAW_HID, p->info.id);
            if (r) { r->len = (u32)(rawlen > (int)sizeof r->data ? (int)sizeof r->data : rawlen); memcpy(r->data, raw, r->len); raw_commit(); }
        }
    }
    spin_unlock_irqrestore(&pl, f);
    if (changed && input_activity_hook) input_activity_hook();
}

/* ---- the system call ------------------------------------------------------------------ */
static pad_dev *by_id(u32 id) { for (pad_dev *p = pads; p; p = p->next) if (p->info.id == id) return p; return NULL; }
static u32 rumble_owner[64];                /* by pad id % 64: the process that last set the motors */

static u64 raw_get(u64 ucur, u64 urec, u64 timeout)
{
    u64 cur;
    if (copy_from_user(&cur, (void *)ucur, 8)) return (u64)-1;
    if (timeout > 1000) timeout = 1000;
    u64 end = tick_ms() + timeout;
    raw_rec r;
    int got = 0;
    if (!raw_ev.type) kevent_init(&raw_ev, 1, 0);
    for (;;) {
        raw_read_ms = tick_ms();
        kevent_reset(&raw_ev);
        u64 f = spin_lock_irqsave(&pl);
        if (cur > raw_seq) cur = raw_seq;
        if (raw_seq - cur > NRAW) cur = raw_seq - NRAW;       /* too slow: the oldest are lost */
        if (cur < raw_seq) { r = ring[cur % NRAW]; cur++; got = 1; }
        spin_unlock_irqrestore(&pl, f);
        if (got) {
            u32 fg = rawin_foreground_pid ? rawin_foreground_pid() : 0;
            if ((r.type == RAW_KEY || r.type == RAW_MOUSE) && fg && fg != current_pid() && se_current_il && se_pid_il && se_current_il() < se_pid_il(fg)) { got = 0; continue; }
            r.fg = fg;
            break;
        }
        u64 now = tick_ms();
        if (now >= end) break;
        u64 left = end - now;
        if (kevent_wait(&raw_ev, left > 30 ? 30 : left) < 0) break;   /* 30 ms: another reader may have reset the event */
    }
    if (copy_to_user((void *)ucur, &cur, 8)) return (u64)-1;
    if (got && copy_to_user((void *)urec, &r, sizeof r)) return (u64)-1;
    return (u64)got;
}

static u64 k_gamepad(u64 op, u64 a, u64 b, u64 c, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    pad_info inf;
    pad_state st;
    u64 f, r = 1;
    pad_dev *p;
    switch (op) {
    case PADOP_ENUM:
        f = spin_lock_irqsave(&pl);
        for (p = pads; p && a; p = p->next) a--;
        if (p) { inf = p->info; r = 0; }
        spin_unlock_irqrestore(&pl, f);
        return r ? r : copy_to_user((void *)b, &inf, sizeof inf) ? (u64)-1 : 0;
    case PADOP_STATE: case PADOP_XINPUT:
        f = spin_lock_irqsave(&pl);
        if (op == PADOP_STATE) p = by_id((u32)a);
        else for (p = pads; p && p->info.xslot != (int)a; p = p->next) ;
        if (p) { st = p->st; r = 0; }
        spin_unlock_irqrestore(&pl, f);
        return r ? r : copy_to_user((void *)b, &st, sizeof st) ? (u64)-1 : 0;
    case PADOP_XSLOT:
        f = spin_lock_irqsave(&pl);
        for (p = pads; p && p->info.xslot != (int)a; p = p->next) ;
        r = p ? (u64)p->info.id + 1 : 0;
        spin_unlock_irqrestore(&pl, f);
        return r;
    case PADOP_RUMBLE:
        f = spin_lock_irqsave(&pl);
        p = by_id((u32)a);
        if (p && (!p->info.motors || !p->rumble)) r = 2;
        else if (p) {
            u16 big = (u16)b, sml = (u16)(b >> 16);
            rumble_owner[p->info.id % 64] = big || sml ? current_pid() : 0;
            if (big != p->want_big || sml != p->want_small) { p->want_big = big; p->want_small = sml; p->rumble(p, big, sml); }
            r = 0;
        }
        spin_unlock_irqrestore(&pl, f);
        return r;
    case PADOP_RDESC: {
        u8 *buf = kmalloc(4096);
        u32 n = 0;
        if (!buf) return 0;
        f = spin_lock_irqsave(&pl);
        p = by_id((u32)a);
        if (p && p->rdesc) { n = p->rdesc_len > 4096 ? 4096 : p->rdesc_len; memcpy(buf, p->rdesc, n); }
        spin_unlock_irqrestore(&pl, f);
        if (b && n) { u32 k = n < c ? n : (u32)c; if (copy_to_user((void *)b, buf, k)) n = 0; }
        kfree(buf);
        return n;
    }
    case PADOP_RAW: return raw_get(a, b, c);
    }
    return (u64)-1;
}

static void on_exit(u32 tid, u32 pid, int last)
{
    (void)tid;
    if (!last) return;
    u64 f = spin_lock_irqsave(&pl);
    for (pad_dev *p = pads; p; p = p->next)
        if (rumble_owner[p->info.id % 64] == pid && pid) {
            rumble_owner[p->info.id % 64] = 0;
            if (p->rumble && (p->want_big || p->want_small)) { p->want_big = p->want_small = 0; p->rumble(p, 0, 0); }
        }
    spin_unlock_irqrestore(&pl, f);
}

static void pads_shell(const char *args)
{
    while (*args == ' ') args++;
    if (!strncmp(args, "rumble ", 7)) {                       /* gamepad rumble ID BIG SMALL (0..255) */
        u32 v[3] = { 0, 0, 0 };
        const char *s = args + 7;
        for (int i = 0; i < 3; i++) { while (*s == ' ') s++; while (*s >= '0' && *s <= '9') v[i] = v[i] * 10 + (u32)(*s++ - '0'); }
        u64 r = k_gamepad(PADOP_RUMBLE, v[0], (v[1] & 255) * 257 | (u64)(v[2] & 255) * 257 << 16, 0, 0, 0);
        kprintf("gamepad %u: %s\n", v[0], r == 0 ? "motors set" : r == 2 ? "has no motors" : "not there");
        return;
    }
    int n = 0;
    for (;; n++) {
        pad_info i = { 0 }; pad_state s;
        u64 f = spin_lock_irqsave(&pl);
        pad_dev *p = pads;
        for (int k = 0; p && k < n; k++) p = p->next;
        if (p) { i = p->info; s = p->st; }
        spin_unlock_irqrestore(&pl, f);
        if (!p) break;
        kprintf("  %u: %04x:%04x %s, %d buttons, %d axes, %d hats, XInput slot %d\n", i.id, i.vid, i.pid, i.name, i.nbtn, i.naxes, i.npov, i.xslot);
        kprintf("     buttons %08x hat %d axes %u %u %u %u %u %u %u %u; xinput %04x lt %u rt %u left %d,%d right %d,%d\n", s.buttons, s.pov[0],
                s.ax[0], s.ax[1], s.ax[2], s.ax[3], s.ax[4], s.ax[5], s.ax[6], s.ax[7], s.xbtn, s.lt, s.rt, s.lx, s.ly, s.rx, s.ry);
    }
    if (!n) kprintf("no game controller is connected\n");
}

static int gamepad_init(void)
{
    if (!raw_ev.type) kevent_init(&raw_ev, 1, 0);
    ring = kzalloc(NRAW * sizeof *ring);
    input_tap_hook = tap;
    kapi_on_thread_exit(on_exit);
    kapi_shell_command("gamepad", "game controllers (gamepad rumble <id> <big> <small>)", pads_shell);
    if (ksyscall_register(GAMEPAD_SYS, k_gamepad)) klog("input", "system call %x is taken\n", GAMEPAD_SYS);
    return 0;
}
static driver_t gamepad_driver = { "gamepad", gamepad_init, NULL };
KAPI_DRIVER(gamepad_driver);
