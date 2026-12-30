/*
 * console.c - text output and keyboard input.
 *
 * Output goes to two places at once:
 *   1. COM1 through our own tiny 16550 UART driver (visible with
 *      "qemu -serial stdio" and in the test log);
 *   2. our framebuffer console: the GOP framebuffer the firmware left us,
 *      drawn with our own 8x16 font (font.c), light text on Portals' dark
 *      fall-brown background, with the 16 Windows console colours.
 *
 * The screen keeps a copy of every character cell ("text") and of what is
 * really on the glass ("drawn"). Scrolling only moves the text copy; when a
 * write ends we redraw just the cells that changed. Most of a console is
 * empty, so a scroll costs far less than redrawing the whole screen.
 *
 * Input: the PS/2 keyboard driver and the serial port both push characters
 * into one queue from their interrupt handlers; con_readkey() waits on it.
 */
#include "core.h"

/* ---- 16550 UART on COM1 ------------------------------------------------ */
#define COM1 0x3F8
static int serial_ok;

void serial_init(void)
{
    /* Is there a UART at all? The scratch register must keep what we write. */
    outb(COM1 + 7, 0x5A);
    if (inb(COM1 + 7) != 0x5A) { serial_ok = 0; return; }
    outb(COM1 + 1, 0x00);       /* no UART interrupts: the timer polls it */
    outb(COM1 + 3, 0x80);       /* DLAB on to set the speed */
    outb(COM1 + 0, 0x01);       /* divisor 1 = 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);       /* 8 data bits, no parity, 1 stop bit */
    outb(COM1 + 2, 0xC7);       /* enable and clear FIFOs */
    outb(COM1 + 4, 0x03);       /* DTR + RTS */
    serial_ok = 1;
}

static void serial_putc(char c)
{
    if (!serial_ok) return;
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++) ;   /* wait: transmitter empty */
    outb(COM1, (u8)c);
}

/* Called from the timer interrupt: received bytes go to the input queue. */
void serial_poll(void)
{
    if (!serial_ok) return;
    for (int i = 0; i < 64 && (inb(COM1 + 5) & 1); i++) con_input_push(inb(COM1));
}

/* ---- framebuffer console ----------------------------------------------- */
#define MAX_COLS 480
#define MAX_ROWS 135
static u16 text[MAX_ROWS * MAX_COLS];        /* character | attribute << 8 */
static u16 drawn[MAX_ROWS * MAX_COLS];       /* what the screen shows now */
static int cols, rows, cx, cy, fb_ok, dirty, fb_released;
static spinlock_t con_lock = SPINLOCK_INIT;
static u8  attr = 0x07;                      /* Windows default: light grey on black */
static u32 palette[16];
static volatile u32 *fb;
/* A display that needs to be told what changed (virtio-gpu: the console
 * draws into guest RAM that the device copies on present). devices.c sets
 * it when such a display becomes the console's screen. */
void (*con_present_hook)(int y0, int y1);
static int pres_y0 = 1 << 30, pres_y1;
static void pres_mark(int y0, int y1) { if (y0 < pres_y0) pres_y0 = y0; if (y1 > pres_y1) pres_y1 = y1; }
static void pres_flush(void)
{
    if (con_present_hook && pres_y1 > pres_y0 && !fb_released) con_present_hook(pres_y0, pres_y1);
    pres_y0 = 1 << 30; pres_y1 = 0;
}

/* The 16 Windows console colours, retuned for Portals' autumn theme:
 * "black" is the dark fall-brown background, "light grey" the warm text. */
static const u32 theme[16] = {
    0x2A1C14, 0x5B8DD6, 0x8DB360, 0x5FB3B3, 0xD9604F, 0xC678DD, 0xD19A40, 0xEAE0D2,
    0x7A6A5A, 0x8FB8F0, 0xB5D98A, 0x9AD9D9, 0xF08070, 0xE0A0F0, 0xF2C46D, 0xFFF8EE,
};

void fb_init(void)
{
    if (!boot.fb_base || boot.fb_width < 8 * 20 || boot.fb_height < 16 * 5) return;
    fb = boot.fb_virt ? boot.fb_virt : (volatile u32 *)boot.fb_base;
    cols = boot.fb_width / 8;
    rows = boot.fb_height / 16;
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    for (int i = 0; i < 16; i++) {
        u32 c = theme[i];
        palette[i] = ((c >> 16) & 0xFF) << boot.fb_rshift | ((c >> 8) & 0xFF) << boot.fb_gshift | (c & 0xFF) << boot.fb_bshift;
    }
    fb_ok = 1;
    con_clear();
}

/* The kernel's page tables are on: the firmware's address of the framebuffer need not exist in them. */
void con_fb_moved(void) { if (fb_ok && boot.fb_virt) fb = boot.fb_virt; }

/* Paint the whole framebuffer (also the margin outside the text grid). */
static void fill_screen(u32 color)
{
    for (u32 y = 0; y < boot.fb_height; y++) {
        volatile u32 *p = fb + (u64)y * boot.fb_stride;
        for (u32 x = 0; x < boot.fb_width; x++) p[x] = color;
    }
    pres_mark(0, (int)boot.fb_height);
}

static void draw_cell(int x, int y, u16 cell, int cursor)
{
    u8 ch = (u8)cell, a = (u8)(cell >> 8);
    u32 fg = palette[a & 15], bg = palette[a >> 4];
    const u8 *g = (ch >= 32 && ch < 127) ? font8x16[ch - 32] : font8x16['?' - 32];
    volatile u32 *p = fb + (u64)y * 16 * boot.fb_stride + x * 8;
    pres_mark(y * 16, y * 16 + 16);
    for (int r = 0; r < 16; r++, p += boot.fb_stride) {
        u8 bits = g[r];
        if (cursor && r >= 14) bits = 0xFF;          /* underline cursor */
        for (int i = 0; i < 8; i++) p[i] = (bits & (0x80 >> i)) ? fg : bg;
    }
}

/* Draw every cell whose content differs from what the screen shows. */
static void flush_screen(void)
{
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            int i = y * cols + x;
            if (text[i] != drawn[i]) { draw_cell(x, y, text[i], 0); drawn[i] = text[i]; }
        }
    dirty = 0;
}

static void put_cell(u8 ch)
{
    int i = cy * cols + cx;
    text[i] = (u16)(ch | attr << 8);
    if (!dirty && !fb_released && text[i] != drawn[i]) { draw_cell(cx, cy, text[i], 0); drawn[i] = text[i]; }
}

static void newline(void)
{
    cx = 0;
    if (++cy < rows) return;
    memmove(text, text + cols, (size_t)(rows - 1) * cols * sizeof text[0]);
    for (int x = 0; x < cols; x++) text[(rows - 1) * cols + x] = (u16)(' ' | attr << 8);
    cy = rows - 1;
    dirty = 1;                       /* redraw the changed cells when this write ends */
}

static int esc_state;                /* 0 normal, 1 after ESC, 2 inside "ESC [", 3 one more byte (a character set), 4 a string up to BEL or ESC */
static int esc_par[8], esc_n, esc_priv, save_x, save_y;

static void blank_cells(int from, int to)
{
    if (from < 0) from = 0;
    if (to > rows * cols) to = rows * cols;
    for (int i = from; i < to; i++) text[i] = (u16)(' ' | attr << 8);
    dirty = 1;
}
/* The control sequences programs use most: colours, the cursor, erasing (console programs of Windows
 * expect them once they turn ENABLE_VIRTUAL_TERMINAL_PROCESSING on). */
static void fb_csi(u32 f)
{
    static const u8 pc[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };           /* ANSI -> PC colour order */
    int a = esc_par[0], one = a ? a : 1;
    switch (f) {
    case 'm':
        for (int i = 0; i <= esc_n; i++) {
            int p = esc_par[i];
            if (p == 0) attr = 7;
            else if (p == 1) attr |= 8;
            else if (p == 22) attr &= (u8)~8;
            else if (p == 7) attr = (u8)(attr >> 4 | attr << 4);
            else if (p >= 30 && p <= 37) attr = (u8)((attr & 0xF8) | pc[p - 30]);
            else if (p == 39) attr = (u8)((attr & 0xF0) | 7);
            else if (p >= 40 && p <= 47) attr = (u8)((attr & 0x0F) | pc[p - 40] << 4);
            else if (p == 49) attr &= 0x0F;
            else if (p >= 90 && p <= 97) attr = (u8)((attr & 0xF0) | 8 | pc[p - 90]);
            else if (p >= 100 && p <= 107) attr = (u8)((attr & 0x0F) | (8 | pc[p - 100]) << 4);
            else if (p == 38 || p == 48) i += esc_par[i + 1 < 8 ? i + 1 : 7] == 2 ? 4 : 2;     /* 256 colours, RGB: left as it is */
        }
        break;
    case 'H': case 'f': cy = one - 1; cx = (esc_n >= 1 && esc_par[1] ? esc_par[1] : 1) - 1; break;
    case 'A': cy -= one; break;
    case 'B': cy += one; break;
    case 'C': cx += one; break;
    case 'D': cx -= one; break;
    case 'G': cx = one - 1; break;
    case 'd': cy = one - 1; break;
    case 's': save_x = cx; save_y = cy; break;
    case 'u': cx = save_x; cy = save_y; break;
    case 'J': blank_cells(a ? 0 : cy * cols + cx, a == 1 ? cy * cols + cx + 1 : rows * cols); break;
    case 'K': blank_cells(cy * cols + (a ? 0 : cx), a == 1 ? cy * cols + cx + 1 : (cy + 1) * cols); break;
    }
    if (cx < 0) cx = 0;
    if (cx >= cols) cx = cols - 1;
    if (cy < 0) cy = 0;
    if (cy >= rows) cy = rows - 1;
}

static void fb_putc(u32 c)
{
    if (esc_state == 1) {
        esc_state = c == '[' ? 2 : c == ']' ? 4 : c == '(' || c == ')' ? 3 : 0;
        if (c == '[') { memset(esc_par, 0, sizeof esc_par); esc_n = esc_priv = 0; }
        else if (c == '7') { save_x = cx; save_y = cy; }
        else if (c == '8') { cx = save_x; cy = save_y; }
        return;
    }
    if (esc_state == 2) {
        if (c >= '0' && c <= '9') { if (esc_par[esc_n] < 10000) esc_par[esc_n] = esc_par[esc_n] * 10 + (int)(c - '0'); }
        else if (c == ';') { if (esc_n < 7) esc_n++; }
        else if (c >= '<' && c <= '?') esc_priv = 1;
        else if (c >= 0x40 && c <= 0x7E) { esc_state = 0; if (!esc_priv) fb_csi(c); }
        return;
    }
    if (esc_state == 3) { esc_state = 0; return; }
    if (esc_state == 4) { if (c == 7) esc_state = 0; else if (c == 0x1B) esc_state = 3; return; }
    switch (c) {
    case '\n': newline(); return;
    case '\r': cx = 0; return;
    case '\b': if (cx > 0) cx--; return;
    case '\t': do fb_putc(' '); while (cx % 8); return;
    case 0x1B: esc_state = 1; return;
    case 7: return;                  /* bell */
    }
    if (c < 32) return;
    put_cell(c < 127 ? (u8)c : '?'); /* the font has ASCII only for now */
    if (++cx >= cols) newline();
}

/* Write UTF-8 text; '\n' becomes CR LF on the serial port. */
void con_write(const char *s, size_t n)
{
    /* Interrupts stay on: no interrupt handler prints, and a long redraw
     * does not make the timer lose ticks. The lock keeps the writes of
     * different CPUs from mixing. */
    extern int panicking;
    int locked = !panicking;
    if (locked) spin_lock(&con_lock);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n') serial_putc('\r');
        serial_putc(s[i]);
    }
    if (fb_ok) {
        for (size_t i = 0; i < n; ) {
            u8 c = (u8)s[i];
            u32 cp = c;
            size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (len > 1) cp = '?';               /* non-ASCII: one '?' per character */
            i += len;
            fb_putc(cp);
        }
        if (dirty && !fb_released) flush_screen();
        pres_flush();
    }
    if (locked) spin_unlock(&con_lock);
}

/* The GUI takes the screen over (kapi.h): the console keeps its text but
 * stops drawing until the screen is given back. */
int con_screen_released(void) { return fb_released; }

void con_release_screen(int release)
{
    spin_lock(&con_lock);
    fb_released = release;
    if (!release && fb_ok) {
        fill_screen(palette[attr >> 4]);
        for (int i = 0; i < rows * cols; i++) drawn[i] = (u16)(' ' | (attr >> 4) << 12);
        flush_screen();
        pres_flush();
    }
    spin_unlock(&con_lock);
}

void con_puts(const char *s) { con_write(s, strlen(s)); }

void con_clear(void)
{
    if (serial_ok) { const char *esc = "\x1b[2J\x1b[H"; while (*esc) serial_putc(*esc++); }
    if (!fb_ok || fb_released) return;
    fill_screen(palette[attr >> 4]);
    for (int i = 0; i < rows * cols; i++) text[i] = drawn[i] = (u16)(' ' | attr << 8);
    cx = cy = 0;
}

void con_set_attr(u8 a) { attr = a; }
u8   con_get_attr(void) { return attr; }
void con_get_size(int *c, int *r, int *x, int *y)
{
    *c = fb_ok ? cols : 80; *r = fb_ok ? rows : 25; *x = cx; *y = cy;
}

static void show_cursor(int on)
{
    spin_lock(&con_lock);
    if (fb_ok && !fb_released) { draw_cell(cx, cy, text[cy * cols + cx], on); pres_flush(); }
    spin_unlock(&con_lock);
}

/* ---- keyboard input queue ---------------------------------------------- */
static volatile u8 inq[256];
static volatile u32 inq_head, inq_tail;
static kevent_t input_ready;                 /* auto-reset: a key arrived */
kevent_t con_in_ready;                       /* manual-reset: signalled while the queue holds something (waiting for the input handle) */
static spinlock_t inq_lock = SPINLOCK_INIT;
kevent_t con_ctrl_c;                         /* Ctrl+C typed (the shell ends the foreground program) */
static int input_init;

static void init_input(void)
{
    if (input_init) return;
    kevent_init(&input_ready, 0, 0);
    kevent_init(&con_ctrl_c, 0, 0);
    kevent_init(&con_in_ready, 1, 0);
    input_init = 1;
}

u32 con_raw;                                 /* CON_RAW_*, set by the program that reads keys itself (SetConsoleMode) */

/* What was typed, without waiting and without echo (ReadConsoleInput, ReadFile without line input). */
int con_read_raw(u8 *out, int max, int peek)
{
    int n = 0;
    init_input();
    u64 f = spin_lock_irqsave(&inq_lock);
    u32 t = inq_tail;
    while (n < max && t != inq_head) out[n++] = inq[t++ % sizeof inq];
    if (!peek) { inq_tail = t; if (t == inq_head) kevent_reset(&con_in_ready); }
    spin_unlock_irqrestore(&inq_lock, f);
    return n;
}

void con_input_push(u8 c)
{
    init_input();
    if (c == 3 && !(con_raw & CON_RAW_CTRL_C)) { kevent_set(&con_ctrl_c); return; }     /* Ctrl+C is a signal, not a character */
    u64 f = spin_lock_irqsave(&inq_lock);
    if (inq_head - inq_tail < sizeof inq) inq[inq_head++ % sizeof inq] = c;
    spin_unlock_irqrestore(&inq_lock, f);
    kevent_set(&con_in_ready);
    kevent_set(&input_ready);
}

extern int timer_running, sched_running;

/* Wait for one character from the PS/2 keyboard or the serial port. */
int con_readkey(void)
{
    init_input();
    show_cursor(1);
    for (;;) {
        u64 f = spin_lock_irqsave(&inq_lock);
        if (inq_tail != inq_head) {
            int c = inq[inq_tail++ % sizeof inq];
            if (inq_tail == inq_head) kevent_reset(&con_in_ready);
            spin_unlock_irqrestore(&inq_lock, f);
            show_cursor(0);
            return c;
        }
        spin_unlock_irqrestore(&inq_lock, f);
        if (sched_running && current_thread() != this_cpu()->idle) {
            if (kevent_wait(&input_ready, KWAIT_INFINITE) < 0) { show_cursor(0); return -1; }
        } else if (timer_running) __asm__ volatile("sti; hlt" ::: "memory");
        else { serial_poll(); kbd_poll(); }
    }
}

/* Read one line with echo and backspace. Returns its length. con_noecho: a password is being typed
 * (se.c: the console's sign-in, the credential question of User Account Control): nothing is shown. */
int con_noecho;
int con_readline(char *buf, int size)
{
    static int last_cr;
    int n = 0;
    for (;;) {
        int c = con_readkey();
        if (c < 0) { buf[n] = 0; return -1; }
        if (c == '\n' && last_cr) { last_cr = 0; continue; }   /* CR LF from a terminal = one Enter */
        last_cr = (c == '\r');
        if (c == '\r' || c == '\n') { con_puts("\n"); buf[n] = 0; return n; }
        if (c == 8 || c == 127) {
            if (n > 0) { n--; if (!con_noecho) con_puts("\b \b"); }
            continue;
        }
        if (c >= 32 && c < 127 && n < size - 1) {
            char ch = (char)c;
            buf[n++] = ch;
            if (!con_noecho) con_write(&ch, 1);
        }
    }
}

/* ---- kprintf ----------------------------------------------------------- */
typedef struct { char b[256]; int n; } kbuf;

static void kout(void *ctx, char c)
{
    kbuf *k = ctx;
    k->b[k->n++] = c;
    if (k->n == (int)sizeof k->b) { con_write(k->b, k->n); k->n = 0; }
}

int kprintf(const char *fmt, ...)
{
    kbuf k; k.n = 0;
    va_list ap; va_start(ap, fmt);
    int r = fmt_vformat(kout, &k, fmt, ap);
    va_end(ap);
    if (k.n) con_write(k.b, k.n);
    return r;
}
