/*
 * ps2mouse.c - PS/2 mouse on the i8042 auxiliary port (IRQ 12).
 *
 * QEMU's default mouse, VirtualBox with "Pointing Device: PS/2 Mouse", and
 * most PCs (firmware "USB legacy support") provide one. A USB tablet (QEMU
 * -device usb-tablet, VirtualBox's default "USB Tablet") needs the future
 * USB HID driver.
 *
 * Set-up (interrupts off, so the keyboard handler cannot take the replies):
 * enable the aux port and its IRQ in the controller configuration, reset to
 * defaults, try the IntelliMouse "knock" (sample rates 200, 100, 80, then
 * ask the ID: 3 = wheel; 200, 200, 80 again: 4 = wheel + 5 buttons), 100
 * samples/s, enable streaming.
 *
 * Packets: 3 bytes (buttons and signs, dx, dy) or 4 with a wheel byte.
 * Byte 0 always has bit 3 set; a packet that does not is dropped and the
 * stream re-synchronises. Each packet becomes an INPUT_MOUSE event in the
 * kernel's input queue (kapi.h): dy > 0 = down, dz > 0 = wheel away from
 * the user (Windows' positive WHEEL_DELTA).
 *
 * The i8042 has one output buffer for both ports. Our IRQ 12 handler reads
 * only bytes marked as mouse bytes (status bit 5); if the keyboard driver
 * reads a mouse byte first it should hand it to ps2mouse_byte().
 */
#include "../../src/kapi.h"

#define DATA   0x60
#define STATUS 0x64

static int present, packet_len = 3, mouse_id, vector = -1;
static u8  pkt[4];
static int npkt;
static u64 last_byte_ms;
static spinlock_t lock = SPINLOCK_INIT;

static int wait_in(void)  { for (int i = 0; i < 200000; i++) if (!(inb(STATUS) & 2)) return 1; return 0; }
static int wait_out(void) { for (int i = 0; i < 200000; i++) if (inb(STATUS) & 1) return 1; return 0; }
static void ctl(u8 c) { if (wait_in()) outb(STATUS, c); }

static int aux_read(void)
{
    for (int tries = 0; tries < 8; tries++) {
        if (!wait_out()) return -1;
        u8 st = inb(STATUS), b = inb(DATA);
        if (st & 0x20) return b;              /* from the mouse; a key byte meanwhile is dropped */
    }
    return -1;
}

static int aux_cmd(u8 c)
{
    for (int tries = 0; tries < 3; tries++) {
        ctl(0xD4);                            /* the next data byte goes to the aux port */
        if (wait_in()) outb(DATA, c);
        int r = aux_read();
        if (r == 0xFA) return 1;              /* ACK */
        if (r != 0xFE) return 0;              /* not "resend" */
    }
    return 0;
}

static int aux_cmd_arg(u8 c, u8 arg) { return aux_cmd(c) && aux_cmd(arg); }

/* One byte from the aux port (also called by the keyboard driver). */
void ps2mouse_byte(u8 b)
{
    if (!present) return;
    u64 f = spin_lock_irqsave(&lock);
    u64 now = tick_ms();
    if (npkt && now - last_byte_ms > 50) npkt = 0;        /* a stale half packet */
    last_byte_ms = now;
    if (npkt == 0 && !(b & 0x08)) { spin_unlock_irqrestore(&lock, f); return; }   /* out of sync */
    pkt[npkt++] = b;
    if (npkt < packet_len) { spin_unlock_irqrestore(&lock, f); return; }
    npkt = 0;
    u8 p0 = pkt[0], p1 = pkt[1], p2 = pkt[2], p3 = pkt[3];
    spin_unlock_irqrestore(&lock, f);
    if (p0 & 0xC0) return;                                /* overflow: drop */
    input_event_t e;
    memset(&e, 0, sizeof e);
    e.type = INPUT_MOUSE;
    e.buttons = p0 & 7;
    e.dx = (s32)p1 - ((p0 & 0x10) ? 256 : 0);
    e.dy = -((s32)p2 - ((p0 & 0x20) ? 256 : 0));          /* PS/2: positive = up */
    if (packet_len == 4) {
        int z = p3 & 0x0F;
        if (z & 8) z -= 16;
        e.dz = -z;                                        /* IntelliMouse: negative = away */
        if (mouse_id == 4) e.buttons |= (p3 >> 1) & 0x18;
    }
    e.time_ms = now;
    input_push(&e);
}

static void mouse_irq(int v, void *ctx)
{
    (void)v; (void)ctx;
    for (int i = 0; i < 16; i++) {
        if (!i8042_try()) break;
        u8 st = inb(STATUS), b = 0;
        int ours = (st & 1) && (st & 0x20);               /* else nothing, or a keyboard byte (its handler reads it) */
        if (ours) b = inb(DATA);
        i8042_release();
        if (!ours) break;
        ps2mouse_byte(b);
    }
}

int mouse_present(void) { return present; }

/* 0 if a mouse answered and reports now. */
static int mouse_set_up(void)
{
    ctl(0xA8);                                /* enable the aux port */
    ctl(0x20);
    u8 cfg = wait_out() ? inb(DATA) : 0x47;
    cfg |= 0x02;                              /* aux IRQ 12 on */
    cfg &= ~0x20;                             /* aux clock on */
    ctl(0x60);
    if (wait_in()) outb(DATA, cfg);
    for (int i = 0; i < 16 && (inb(STATUS) & 1); i++) inb(DATA);
    if (!aux_cmd(0xF6)) return -1;            /* set defaults */
    aux_cmd_arg(0xF3, 200); aux_cmd_arg(0xF3, 100); aux_cmd_arg(0xF3, 80);
    mouse_id = aux_cmd(0xF2) ? aux_read() : 0;
    if (mouse_id == 3) {
        aux_cmd_arg(0xF3, 200); aux_cmd_arg(0xF3, 200); aux_cmd_arg(0xF3, 80);
        int id = aux_cmd(0xF2) ? aux_read() : 3;
        if (id == 4) mouse_id = 4;
    }
    if (mouse_id < 0) mouse_id = 0;
    packet_len = (mouse_id == 3 || mouse_id == 4) ? 4 : 3;
    aux_cmd_arg(0xF3, 100);                   /* 100 samples/s */
    aux_cmd_arg(0xE8, 2);                     /* 4 counts/mm */
    aux_cmd(0xE6);                            /* scaling 1:1 */
    aux_cmd(0xF4);                            /* enable data reporting */
    npkt = 0;
    return 0;
}
static int mouse_hw_init(void)
{
    u64 f = spin_lock_irqsave(&lock);
    while (!i8042_try()) cpu_relax();
    int r = mouse_set_up();
    i8042_release();
    spin_unlock_irqrestore(&lock, f);
    kbd_irq();                                /* keys typed meanwhile */
    return r;
}

/* S3 (kapi.h; after the keyboard, which programs the controller) */
static int mouse_pm_resume(void *ctx) { (void)ctx; return mouse_hw_init(); }
static pm_dev_t mouse_pm = { .name = "the PS/2 mouse", .order = PM_INPUT + 1, .resume = mouse_pm_resume };

static int mouse_init(void)
{
    if (inb(STATUS) == 0xFF) { klog("portals", "mouse: no PS/2 controller\n"); return -1; }
    if (mouse_hw_init()) { klog("portals", "mouse: no PS/2 mouse answered\n"); return -1; }
    present = 1;
    pm_register(&mouse_pm);
    vector = irq_register_isa(12, mouse_irq, NULL);
    klog("portals", "mouse: PS/2 on IRQ 12%s, %s (ID %d)\n", vector < 0 ? " (no I/O APIC route!)" : "",
         packet_len == 4 ? (mouse_id == 4 ? "wheel + 5 buttons" : "wheel") : "3 buttons", mouse_id);
    return 0;
}

static driver_t ps2mouse_driver = { "ps2mouse", mouse_init, NULL };
KAPI_DRIVER(ps2mouse_driver);
