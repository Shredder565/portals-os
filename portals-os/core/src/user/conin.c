/*
 * conin.c - kernel32's console input: lines (ReadConsole, ReadFile on
 * the console), single keys (ReadConsoleInput, PeekConsoleInput, the raw modes
 * of SetConsoleMode), Ctrl+C handlers and screen buffers.
 *
 * The console sends characters and VT sequences (a serial terminal, the
 * keyboard of the text console, terminal.exe's window); this file makes key
 * events of them for the programs that ask for INPUT_RECORDs, and hands
 * them on as they are to those that ask for VT input
 * (ENABLE_VIRTUAL_TERMINAL_INPUT). As long as a program has line input on, the
 * line is edited and echoed by the console itself (con_readline).
 */
#include "user.h"
#include "kio.h"

typedef int BOOL;
typedef u32 DWORD;
typedef void *HANDLE;
#define H_STDIN  ((HANDLE)0x100)
#define H_STDOUT ((HANDLE)0x104)
#define H_STDERR ((HANDLE)0x108)
#define H_ALTBUF ((HANDLE)0x10C)               /* CreateConsoleScreenBuffer */
#define E_HANDLE 6
#define E_PARAM  87
static void set_err(DWORD e) { TEB_LAST_ERROR(teb()) = e; }

#define M_PROCESSED 1
#define M_LINE      2
#define M_ECHO      4
#define M_VTINPUT   0x200
static u32 in_mode = 0x1F7, out_mode = 3;      /* as the console starts them */
static ulock_t in_lock;

/* ---- the modes ---- */
static int is_out(HANDLE h) { return h == H_STDOUT || h == H_STDERR || h == H_ALTBUF; }
static BOOL WINAPI GetConsoleMode(HANDLE h, DWORD *m)
{
    if (h != H_STDIN && !is_out(h)) { set_err(E_HANDLE); return 0; }
    *m = h == H_STDIN ? in_mode : out_mode;
    return 1;
}
static u32 raw_told;
static void tell_raw(u32 v) { if (v != raw_told) { raw_told = v; sys_console(5, v, NULL); } }
static u32 raw_of(u32 m) { return m & M_LINE ? 0 : 1u | (m & M_PROCESSED ? 0 : 2u); }
static BOOL WINAPI SetConsoleMode(HANDLE h, DWORD m)
{
    if (h == H_STDIN) {
        if (m & ~0x3FFu || (m & M_ECHO && !(m & M_LINE))) { set_err(E_PARAM); return 0; }
        in_mode = m;
        tell_raw(raw_of(m));
        return 1;
    }
    if (!is_out(h)) { set_err(E_HANDLE); return 0; }
    if (m & ~0x1Fu) { set_err(E_PARAM); return 0; }
    out_mode = m;                              /* one screen: stdout and stderr are the same */
    return 1;
}

/* ---- characters ---- */
static char inbuf[1024];                       /* typed and not read yet (UTF-8) */
static int in_len, in_pos;
static int read_raw(char *b, int max, int peek) { return max > 0 ? (int)sys_console(4, (u64)(u32)max | (u64)peek << 32, b) : 0; }
static void compact(void) { if (in_pos) { memmove(inbuf, inbuf + in_pos, (size_t)(in_len - in_pos)); in_len -= in_pos; in_pos = 0; } }
static void take_raw(void)                     /* what was typed so far, without waiting */
{
    compact();
    int room = (int)sizeof inbuf - in_len;
    if (room > 0) in_len += read_raw(inbuf + in_len, room > 256 ? 256 : room, 0);
}
/* Wait for input; the lock is held on entry and on return. 0: none will come (or ms is over). */
static int wait_raw(u32 ms)
{
    u64 h = 0x100;
    take_raw();
    while (in_pos == in_len) {
        uunlock(&in_lock);
        proc_flush_stdout();
        u64 r = kio_wait(1, &h, 0, ms, 0, 0);
        ulock(&in_lock);
        take_raw();
        if (r != 0 || in_pos == in_len) return in_pos != in_len;     /* the console is gone: signalled and empty */
    }
    return 1;
}
static int fill_line(void)
{
    if (in_pos < in_len) return 1;
    proc_flush_stdout();
    char b[260];
    uunlock(&in_lock);
    int n = con_readline(b, 256);
    ulock(&in_lock);
    if (n < 0) return 0;                       /* no keyboard: end of input */
    b[n++] = '\r'; b[n++] = '\n';
    compact();
    if (n > (int)sizeof inbuf - in_len) n = (int)sizeof inbuf - in_len;
    memcpy(inbuf + in_len, b, (size_t)n);
    in_len += n;
    return 1;
}
/* the bytes of the character (or VT sequence, seq = 1) at in_pos */
static int char_len(int seq)
{
    int left = in_len - in_pos;
    const u8 *p = (const u8 *)inbuf + in_pos;
    if (left < 1) return 0;
    int l = p[0] < 0xC0 ? 1 : p[0] < 0xE0 ? 2 : p[0] < 0xF0 ? 3 : 4;
    if (seq && p[0] == 0x1B && left > 1) {
        if (p[1] == '[') { for (l = 2; l < left && (p[l] < 0x40 || p[l] > 0x7E); l++) { } l++; }
        else if (p[1] == 'O') l = 3;
        else l = 2;
    }
    return l > left ? left : l;
}
static int get_input(void)
{
    if (in_mode & M_LINE) return fill_line();
    if (!wait_raw(0xFFFFFFFF)) return 0;
    if (!(in_mode & M_VTINPUT))                /* a program that did not ask for them gets no arrow keys here */
        while (in_pos < in_len && inbuf[in_pos] == 0x1B && char_len(1) > 1) { in_pos += char_len(1); if (in_pos == in_len && !wait_raw(0xFFFFFFFF)) return 0; }
    return 1;
}
int k32_read_stdin(char *buf, int n)           /* ReadFile on the console (files.c) */
{
    if (n <= 0) return 0;
    ulock(&in_lock);
    int k = 0;
    if (get_input()) while (k < n && in_pos < in_len) buf[k++] = inbuf[in_pos++];
    uunlock(&in_lock);
    return k;
}
int k32_stdin_left(void) { return in_len - in_pos; }
static BOOL WINAPI ReadConsoleA(HANDLE h, void *buf, DWORD n, DWORD *got, void *ctl)
{
    (void)ctl;
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    int k = k32_read_stdin(buf, (int)n);
    if (got) *got = (DWORD)k;
    return 1;
}
static BOOL WINAPI ReadConsoleW(HANDLE h, wchar *buf, DWORD n, DWORD *got, void *ctl)
{
    (void)ctl;
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    DWORD k = 0;
    ulock(&in_lock);
    if (n && get_input())
        while (in_pos < in_len) {              /* one character at a time: it must fit whole */
            int l = char_len(0);
            wchar w[2];
            size_t u = utf8_to_utf16(inbuf + in_pos, (size_t)l, w, 2);
            if (k + u > n) break;
            memcpy(buf + k, w, u * 2);
            k += (DWORD)u; in_pos += l;
        }
    uunlock(&in_lock);
    if (got) *got = k;
    return 1;
}

/* ---- INPUT_RECORDs ---- */
typedef struct { u16 type, pad; union { struct { BOOL down; u16 repeat, vk, scan; u16 ch; DWORD ctrl; } key; u32 raw[4]; } u; } input_rec;
_Static_assert(sizeof(input_rec) == 20, "INPUT_RECORD");
static input_rec recs[256];
static u32 rh, rt;                             /* head (write), tail (read) */
static void push_rec(const input_rec *r) { if (rh - rt < 256) recs[rh++ & 255] = *r; }
static void push_key(u16 vk, u16 scan, u16 ch, u32 ctrl)
{
    input_rec r;
    memset(&r, 0, sizeof r);
    r.type = 1; r.u.key.down = 1; r.u.key.repeat = 1; r.u.key.vk = vk; r.u.key.scan = scan; r.u.key.ch = ch; r.u.key.ctrl = ctrl;
    push_rec(&r);
    r.u.key.down = 0;
    push_rec(&r);
}
#define K_SHIFT 0x10
#define K_CTRL  8
#define K_ALT   2
#define K_ENH   0x100
static const u8 letter_scan[26] = { 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };
static void push_char(u16 c, u32 mods)
{
    static const struct { char c; u8 vk, scan, shift; } t[] = {
        { ' ', 0x20, 0x39, 0 }, { ';', 0xBA, 0x27, 0 }, { ':', 0xBA, 0x27, 1 }, { '=', 0xBB, 0x0D, 0 }, { '+', 0xBB, 0x0D, 1 }, { ',', 0xBC, 0x33, 0 },
        { '<', 0xBC, 0x33, 1 }, { '-', 0xBD, 0x0C, 0 }, { '_', 0xBD, 0x0C, 1 }, { '.', 0xBE, 0x34, 0 }, { '>', 0xBE, 0x34, 1 }, { '/', 0xBF, 0x35, 0 },
        { '?', 0xBF, 0x35, 1 }, { '`', 0xC0, 0x29, 0 }, { '~', 0xC0, 0x29, 1 }, { '[', 0xDB, 0x1A, 0 }, { '{', 0xDB, 0x1A, 1 }, { '\\', 0xDC, 0x2B, 0 },
        { '|', 0xDC, 0x2B, 1 }, { ']', 0xDD, 0x1B, 0 }, { '}', 0xDD, 0x1B, 1 }, { '\'', 0xDE, 0x28, 0 }, { '"', 0xDE, 0x28, 1 },
        { ')', '0', 0x0B, 1 }, { '!', '1', 2, 1 }, { '@', '2', 3, 1 }, { '#', '3', 4, 1 }, { '$', '4', 5, 1 }, { '%', '5', 6, 1 }, { '^', '6', 7, 1 },
        { '&', '7', 8, 1 }, { '*', '8', 9, 1 }, { '(', '9', 10, 1 } };
    if (c == '\r' || c == '\n') { push_key(0x0D, 0x1C, '\r', mods); return; }
    if (c == 8 || c == 127) { push_key(8, 0x0E, 8, mods); return; }
    if (c == 9) { push_key(9, 0x0F, 9, mods); return; }
    if (c == 27) { push_key(27, 1, 27, mods); return; }
    if (c >= 1 && c <= 26) { push_key((u16)('A' + c - 1), letter_scan[c - 1], c, mods | K_CTRL); return; }
    if ((c | 32) >= 'a' && (c | 32) <= 'z') { push_key((u16)(c & ~32), letter_scan[(c | 32) - 'a'], c, mods | (c & 32 ? 0 : K_SHIFT)); return; }
    if (c >= '0' && c <= '9') { push_key(c, (u16)(c == '0' ? 0x0B : c - '0' + 1), c, mods); return; }
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i].c == c) { push_key(t[i].vk, t[i].scan, c, mods | (t[i].shift ? K_SHIFT : 0)); return; }
    push_key(0, 0, c, mods);
}
static void push_seq(const u8 *p, int l)       /* a VT sequence -> its key */
{
    if (l == 2) { push_char(p[1], K_ALT); return; }
    static const struct { char f; u8 vk, scan; } fin[] = { { 'A', 0x26, 0x48 }, { 'B', 0x28, 0x50 }, { 'C', 0x27, 0x4D }, { 'D', 0x25, 0x4B }, { 'H', 0x24, 0x47 },
        { 'F', 0x23, 0x4F }, { 'P', 0x70, 0x3B }, { 'Q', 0x71, 0x3C }, { 'R', 0x72, 0x3D }, { 'S', 0x73, 0x3E } };
    static const struct { u8 n, vk, scan; } til[] = { { 1, 0x24, 0x47 }, { 2, 0x2D, 0x52 }, { 3, 0x2E, 0x53 }, { 4, 0x23, 0x4F }, { 5, 0x21, 0x49 }, { 6, 0x22, 0x51 },
        { 15, 0x74, 0x3F }, { 17, 0x75, 0x40 }, { 18, 0x76, 0x41 }, { 19, 0x77, 0x42 }, { 20, 0x78, 0x43 }, { 21, 0x79, 0x44 }, { 23, 0x7A, 0x57 }, { 24, 0x7B, 0x58 } };
    int n[2] = { 0, 0 }, k = 0;
    for (int i = 2; i < l - 1; i++) { if (p[i] == ';') { if (k < 1) k++; } else if (p[i] >= '0' && p[i] <= '9' && n[k] < 1000) n[k] = n[k] * 10 + p[i] - '0'; }
    int m = n[1] > 1 ? n[1] - 1 : 0;
    u32 mods = (m & 1 ? K_SHIFT : 0) | (m & 2 ? K_ALT : 0) | (m & 4 ? K_CTRL : 0);
    char f = (char)p[l - 1];
    if (f == '~') { for (unsigned i = 0; i < sizeof til / sizeof til[0]; i++) if (til[i].n == n[0]) push_key(til[i].vk, til[i].scan, 0, mods | (n[0] < 7 ? K_ENH : 0)); }
    else if (f == 'Z') push_key(9, 0x0F, 9, K_SHIFT);
    else for (unsigned i = 0; i < sizeof fin / sizeof fin[0]; i++) if (fin[i].f == f) push_key(fin[i].vk, fin[i].scan, 0, mods | (f < 'P' ? K_ENH : 0));
}
static void make_recs(void)                    /* typed bytes -> records */
{
    take_raw();
    while (in_pos < in_len && rh - rt < 250) {
        const u8 *p = (const u8 *)inbuf + in_pos;
        int l;
        if (in_mode & M_VTINPUT) {             /* the sequence itself, one record per character */
            l = char_len(0);
            wchar w[2];
            size_t u = utf8_to_utf16(inbuf + in_pos, (size_t)l, w, 2);
            for (size_t i = 0; i < u; i++) if (w[i] == 27 || u > 1) push_key(0, 0, w[i], 0); else push_char(w[i], 0);
        } else if (p[0] == 0x1B && (l = char_len(1)) > 1) push_seq(p, l);
        else {
            l = char_len(0);
            wchar w[2];
            size_t u = utf8_to_utf16(inbuf + in_pos, (size_t)l, w, 2);
            for (size_t i = 0; i < u; i++) push_char(w[i], 0);
        }
        in_pos += l;
    }
}
static BOOL read_recs(HANDLE h, input_rec *out, DWORD n, DWORD *got, int wide, int take, int wait)
{
    if (got) *got = 0;
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    ulock(&in_lock);
    tell_raw(raw_of(in_mode & ~(u32)M_LINE));      /* it reads keys: the console must not keep them back for a line */
    make_recs();
    while (wait && n && rh == rt) { if (!wait_raw(0xFFFFFFFF)) break; make_recs(); }
    DWORD k = 0;
    for (u32 t = rt; k < n && t != rh; t++, k++) {
        out[k] = recs[t & 255];
        if (!wide && out[k].type == 1 && out[k].u.key.ch > 127) {
            char u[4];
            wchar w = out[k].u.key.ch;
            u[0] = 0;
            utf16_to_utf8(&w, 1, u, 4);
            out[k].u.key.ch = (u8)u[0];
        }
    }
    if (take) rt += k;
    uunlock(&in_lock);
    if (got) *got = k;
    return 1;
}
static BOOL WINAPI ReadConsoleInputW(HANDLE h, input_rec *r, DWORD n, DWORD *got) { return read_recs(h, r, n, got, 1, 1, 1); }
static BOOL WINAPI ReadConsoleInputA(HANDLE h, input_rec *r, DWORD n, DWORD *got) { return read_recs(h, r, n, got, 0, 1, 1); }
static BOOL WINAPI ReadConsoleInputExW(HANDLE h, input_rec *r, DWORD n, DWORD *got, u16 f) { return read_recs(h, r, n, got, 1, !(f & 1), !(f & 2)); }
static BOOL WINAPI PeekConsoleInputW(HANDLE h, input_rec *r, DWORD n, DWORD *got) { return read_recs(h, r, n, got, 1, 0, 0); }
static BOOL WINAPI PeekConsoleInputA(HANDLE h, input_rec *r, DWORD n, DWORD *got) { return read_recs(h, r, n, got, 0, 0, 0); }
static BOOL WINAPI GetNumberOfConsoleInputEvents(HANDLE h, DWORD *n)
{
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    ulock(&in_lock);
    if (raw_told) make_recs();                 /* otherwise a line may be half typed: it stays with the console */
    *n = rh - rt;
    uunlock(&in_lock);
    return 1;
}
static BOOL WINAPI WriteConsoleInputW(HANDLE h, const input_rec *r, DWORD n, DWORD *done)
{
    if (done) *done = 0;
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    ulock(&in_lock);
    DWORD i = 0;
    for (; i < n && rh - rt < 256; i++) push_rec(&r[i]);
    uunlock(&in_lock);
    if (done) *done = i;
    return 1;
}
static BOOL WINAPI FlushConsoleInputBuffer(HANDLE h)
{
    if (h != H_STDIN) { set_err(E_HANDLE); return 0; }
    char b[256];
    ulock(&in_lock);
    while (read_raw(b, sizeof b, 0) > 0) { }
    in_pos = in_len = 0;
    rt = rh;
    uunlock(&in_lock);
    return 1;
}
static BOOL WINAPI GetNumberOfConsoleMouseButtons(DWORD *n) { *n = 0; return 1; }

/* _getch and its relatives (crtfile.c): one key; extended keys are two codes, 0xE0 and the scan code */
static int getch_next = -1;
int con_kbhit(void)
{
    if (getch_next >= 0) return 1;
    input_rec r;
    DWORD n;
    for (;;) {
        if (!read_recs(H_STDIN, &r, 1, &n, 1, 0, 0) || !n) return 0;
        if (r.type == 1 && r.u.key.down && (r.u.key.ch || (r.u.key.ctrl & K_ENH) || (r.u.key.vk >= 0x70 && r.u.key.vk <= 0x7B))) return 1;
        read_recs(H_STDIN, &r, 1, &n, 1, 1, 0);
    }
}
int con_getch(void)
{
    if (getch_next >= 0) { int c = getch_next; getch_next = -1; return c; }
    input_rec r;
    DWORD n;
    int c = -1;
    u32 was = raw_told;
    for (;;) {
        if (!read_recs(H_STDIN, &r, 1, &n, 1, 1, 1) || !n) break;
        if (r.type != 1 || !r.u.key.down) continue;
        if (r.u.key.ch) { c = r.u.key.ch; break; }
        if (r.u.key.ctrl & K_ENH) { getch_next = r.u.key.scan; c = 0xE0; break; }
        if (r.u.key.vk >= 0x70 && r.u.key.vk <= 0x7B) { getch_next = r.u.key.scan; c = 0; break; }
    }
    if (!was) tell_raw(0);
    return c;
}
int con_ungetch(int c) { if (getch_next >= 0 || c < 0) return -1; getch_next = c; return c; }

/* ---- Ctrl+C and the like: the kernel starts a thread at ctrl_thread (process_ctrl_event) ---- */
typedef BOOL (WINAPI *ctrl_fn)(DWORD);
static ctrl_fn handlers[32];
static int n_handlers, ignore_c;
static ulock_t h_lock;
static u32 WINAPI ctrl_thread(void *arg)
{
    DWORD ev = (DWORD)(u64)arg;
    if (ev == 0 && ignore_c) return 0;
    ctrl_fn fns[32];
    ulock(&h_lock);
    int n = n_handlers;
    memcpy(fns, handlers, sizeof fns);
    uunlock(&h_lock);
    while (n--) if (fns[n](ev)) return 0;      /* the last one added is asked first */
    sys_exit_process(0xC000013A);              /* STATUS_CONTROL_C_EXIT, like the default handler */
}
static void ctrl_tell(void) { sys_console(6, n_handlers || ignore_c ? (u64)ctrl_thread : 0, NULL); }
static BOOL WINAPI SetConsoleCtrlHandler(ctrl_fn fn, BOOL add)
{
    BOOL r = 1;
    ulock(&h_lock);
    if (!fn) ignore_c = add != 0;
    else if (add) { if (n_handlers < 32) handlers[n_handlers++] = fn; else r = 0; }
    else {
        int i = n_handlers - 1;
        while (i >= 0 && handlers[i] != fn) i--;
        if (i < 0) r = 0;
        else { for (; i + 1 < n_handlers; i++) handlers[i] = handlers[i + 1]; n_handlers--; }
    }
    uunlock(&h_lock);
    if (!r) { set_err(E_PARAM); return 0; }
    ctrl_tell();
    return 1;
}

/* ---- screen buffers: the screen and one more (the terminal's alternate screen) ---- */
static HANDLE active = H_STDOUT;
static HANDLE WINAPI CreateConsoleScreenBuffer(DWORD acc, DWORD share, void *sa, DWORD flags, void *data)
{
    (void)acc; (void)share; (void)sa; (void)data;
    if (flags != 1) { set_err(E_PARAM); return (HANDLE)~0ull; }     /* CONSOLE_TEXTMODE_BUFFER */
    return H_ALTBUF;
}
static BOOL WINAPI SetConsoleActiveScreenBuffer(HANDLE h)
{
    if (!is_out(h)) { set_err(E_HANDLE); return 0; }
    int on = h == H_ALTBUF, was = active == H_ALTBUF;
    active = h;
    proc_flush_stdout();
    if (on != was) sys_write(1, on ? "\x1b[?1049h" : "\x1b[?1049l", 8);
    return 1;
}
static BOOL WINAPI SetConsoleScreenBufferSize(HANDLE h, u32 size)     /* COORD by value */
{
    int c, r, x, y;
    if (!is_out(h)) { set_err(E_HANDLE); return 0; }
    con_get_size(&c, &r, &x, &y);
    if ((int)(short)size < c || (int)(short)(size >> 16) < r) { set_err(E_PARAM); return 0; }     /* smaller than the window */
    return (int)(short)size == c;              /* lines beyond the window scroll away; there are no wider ones */
}

#define E(f) { #f, (void *)f }
static const export_t conin_exports[] = {
    E(GetConsoleMode), E(SetConsoleMode), E(ReadConsoleA), E(ReadConsoleW), E(ReadConsoleInputA), E(ReadConsoleInputW), E(ReadConsoleInputExW),
    E(PeekConsoleInputA), E(PeekConsoleInputW), E(GetNumberOfConsoleInputEvents), E(WriteConsoleInputW), E(FlushConsoleInputBuffer),
    E(GetNumberOfConsoleMouseButtons), E(SetConsoleCtrlHandler), E(CreateConsoleScreenBuffer), E(SetConsoleActiveScreenBuffer),
    E(SetConsoleScreenBufferSize),
    { NULL, NULL }
};
USER_DLL(conin, "kernel32.dll", conin_exports);
