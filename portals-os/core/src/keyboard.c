/*
 * keyboard.c - PS/2 keyboard through the i8042 controller. The keys are a US keyboard's; the user's
 * layout is applied in input_push (win32/nls/kernel/kbd.c).
 *
 * QEMU and VirtualBox emulate a PS/2 keyboard, and most PCs emulate one
 * for USB keyboards ("USB legacy support") until an OS takes over USB.
 * The controller translates keys to "scan code set 1": one byte per key
 * press, the same byte + 0x80 on release, and 0xE0 before extended keys.
 *
 * Interrupts: IRQ 1 through the I/O APIC (VEC_KEYBOARD). If the machine has
 * no I/O APIC we poll the controller from the timer interrupt instead.
 */
#include "core.h"

#define KBD_DATA   0x60
#define KBD_STATUS 0x64           /* read: status; write: controller command */

int kbd_use_irq;
static int present, shift_l, shift_r, ctrl, alt, caps, extended;

/* Scan code set 1 -> character, without and with Shift. 0 = no character. */
static const char normal[0x3A] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8, '\t',
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\r', 0, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ',
};
static const char shifted[0x3A] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8, '\t',
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\r', 0, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ',
};

static int wait_write(void) { for (int i = 0; i < 100000; i++) if (!(inb(KBD_STATUS) & 2)) return 1; return 0; }
static int wait_read(void)  { for (int i = 0; i < 100000; i++) if (inb(KBD_STATUS) & 1) return 1; return 0; }
static void ctl_cmd(u8 c) { if (wait_write()) outb(KBD_STATUS, c); }

/* Windows virtual-key code of a scan code (for the GUI's input events). */
static u16 vk_of(u8 code, int ext)
{
    if (ext) {
        switch (code) {
        case 0x48: return 0x26; case 0x50: return 0x28; case 0x4B: return 0x25; case 0x4D: return 0x27;
        case 0x47: return 0x24; case 0x4F: return 0x23; case 0x49: return 0x21; case 0x51: return 0x22;
        case 0x52: return 0x2D; case 0x53: return 0x2E; case 0x1C: return 0x0D; case 0x1D: return 0xA3;
        case 0x38: return 0xA5; case 0x35: return 0x6F; case 0x5B: return 0x5B; case 0x5C: return 0x5C;
        }
        return 0;
    }
    switch (code) {
    case 0x01: return 0x1B; case 0x0E: return 0x08; case 0x0F: return 0x09; case 0x1C: return 0x0D;
    case 0x1D: return 0xA2; case 0x2A: return 0xA0; case 0x36: return 0xA1; case 0x38: return 0xA4;
    case 0x39: return 0x20; case 0x3A: return 0x14; case 0x57: return 0x7A; case 0x58: return 0x7B;
    case 0x45: return 0x90; case 0x46: return 0x91;
    }
    if (code >= 0x3B && code <= 0x44) return (u16)(0x70 + code - 0x3B);        /* F1-F10 */
    if (code < sizeof normal) {
        char c = normal[code];
        if (c >= 'a' && c <= 'z') return (u16)(c - 32);
        if (c >= '0' && c <= '9') return (u16)c;
        switch (c) {
        case ';': return 0xBA; case '=': return 0xBB; case ',': return 0xBC; case '-': return 0xBD;
        case '.': return 0xBE; case '/': return 0xBF; case '`': return 0xC0; case '[': return 0xDB;
        case '\\': return 0xDC; case ']': return 0xDD; case '\'': return 0xDE; case '*': return 0x6A;
        }
    }
    return 0;
}

static void handle_scancode(u8 sc)
{
    if (sc == 0xE0) { extended = 1; return; }
    int release = sc & 0x80, ext = extended;
    u8 code = sc & 0x7F;
    extended = 0;
    u8 mods = (u8)(((shift_l || shift_r) ? KMOD_SHIFT : 0) | (ctrl ? KMOD_CTRL : 0) | (alt ? KMOD_ALT : 0) | (caps ? KMOD_CAPS : 0));
    u16 vk = vk_of(code, ext);
    switch (code) {
    case 0x2A: shift_l = !release; input_key_event(sc & 0x7F, vk, 0, !release, mods); return;
    case 0x36: shift_r = !release; input_key_event(sc & 0x7F, vk, 0, !release, mods); return;
    case 0x1D: ctrl = !release; input_key_event((u16)((ext ? 0xE000 : 0) | code), vk, 0, !release, mods); return;
    case 0x38: alt = !release; input_key_event((u16)((ext ? 0xE000 : 0) | code), vk, 0, !release, mods); return;
    case 0x3A: if (!release) caps = !caps; input_key_event(code, vk, 0, !release, mods); return;
    }
    char c = 0;
    if (!ext && code < sizeof normal) {
        int shift = shift_l || shift_r;
        c = shift ? shifted[code] : normal[code];
        if (caps && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c ^= 0x20;
    } else if (ext && code == 0x1C) c = '\r';
    else if (ext && code == 0x35) c = '/';
    input_key_event((u16)((ext ? 0xE000 : 0) | code), vk, (u8)c, !release, mods);
}

static int i8042_held;
int  i8042_try(void)     { return !__atomic_exchange_n(&i8042_held, 1, __ATOMIC_ACQUIRE); }
void i8042_release(void) { __atomic_store_n(&i8042_held, 0, __ATOMIC_RELEASE); }

static void kbd_handler(int v, void *ctx) { (void)v; (void)ctx; kbd_irq(); }

void kbd_irq(void)
{
    for (int i = 0; i < 16; i++) {
        u64 f = irq_save();
        if (!i8042_try()) { irq_restore(f); return; }   /* the mouse is being set up on another CPU: its replies are not keys */
        u8 st = inb(KBD_STATUS), sc = 0;
        int key = (st & 1) && !(st & 0x20);             /* (a mouse byte: the mouse driver, IRQ 12, reads it) */
        if (key) sc = inb(KBD_DATA);
        i8042_release();
        irq_restore(f);
        if (!key) return;
        handle_scancode(sc);
    }
}

void kbd_poll(void) { if (present) kbd_irq(); }

/* Program the controller: the keyboard port on, translated, with IRQ 1; the mouse port off (ps2mouse.c turns it on). */
static void kbd_hw_init(void)
{
    ctl_cmd(0xAD);                                     /* disable the keyboard port while we configure */
    ctl_cmd(0xA7);                                     /* and the mouse port */
    for (int i = 0; i < 32 && (inb(KBD_STATUS) & 1); i++) inb(KBD_DATA);   /* flush */
    ctl_cmd(0x20);                                     /* read the configuration byte */
    u8 cfg = wait_read() ? inb(KBD_DATA) : 0x45;
    cfg |= 0x01 | 0x40;                                /* IRQ 1 on, translation to set 1 on */
    cfg &= ~0x02;                                      /* no mouse IRQ 12 */
    cfg &= ~0x10;                                      /* keyboard clock on */
    ctl_cmd(0x60);
    if (wait_write()) outb(KBD_DATA, cfg);
    ctl_cmd(0xAE);                                     /* enable the keyboard port */
    if (wait_write()) outb(KBD_DATA, 0xF4);            /* keyboard: enable scanning */
    if (wait_read()) inb(KBD_DATA);                    /* its 0xFA acknowledgement */
}

/* S3 (kapi.h) */
static int kbd_pm_resume(void *ctx)
{
    (void)ctx;
    u64 f = irq_save();                                /* the handler must not take the replies */
    kbd_hw_init();
    shift_l = shift_r = ctrl = alt = extended = 0;
    irq_restore(f);
    return 0;
}
static pm_dev_t kbd_pm = { .name = "the PS/2 keyboard", .order = PM_INPUT, .resume = kbd_pm_resume };

void kbd_init(void)
{
    if (inb(KBD_STATUS) == 0xFF) { kprintf("[portals] keyboard: no PS/2 controller\n"); return; }
    kbd_hw_init();
    pm_register(&kbd_pm);
    present = 1;
    if (acpi_ioapic_base && irq_register_isa(1, kbd_handler, NULL) >= 0) kbd_use_irq = 1;
    kprintf("[portals] keyboard: PS/2, %s\n", kbd_use_irq ? "IRQ 1 via the I/O APIC" : "polled");
}
