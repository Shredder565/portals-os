/*
 * conapi.c - kernel32's console API on console sessions (../conhost_abi.h,
 * ../kernel/conhost.c). Output and input already go through SYS_WRITE /
 * SYS_READLINE (WriteConsole, ReadConsole, the C runtime); the kernel routes
 * them to the session's host window. Here is the rest:
 *
 *   AllocConsole        a program without a console window gets one: it
 *                       starts terminal.exe, which attaches the caller to a
 *                       new session (TRUE at once when it has one, or when
 *                       the text console is the screen)
 *   FreeConsole, AttachConsole, GetConsoleWindow
 *   SetConsoleTitleW, GetConsoleTitleW
 *   SetConsoleCursorPosition, SetConsoleCursorInfo, GetConsoleCursorInfo,
 *   FillConsoleOutputCharacterW/A, FillConsoleOutputAttribute,
 *   ScrollConsoleScreenBuffer, WriteConsoleOutput:
 *                       VT sequences into the output (the session's host and the
 *                       kernel console, src/console.c, understand them)
 *   GenerateConsoleCtrlEvent, GetConsoleProcessList
 *   PortalsConhost      private: the system call itself, for console hosts
 */
#include "../../../src/user/user.h"
#include "../conhost_abi.h"

typedef int BOOL;
typedef unsigned int DWORD;
typedef khandle HANDLE;
USER_SYSCALL(NtConhost, 0x1E00);
_Static_assert(CONHOST_SYS == 0x1E00, "conhost system call number");

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static u64 WINAPI PortalsConhost(u64 op, u64 a, u64 b, u64 c, u64 d) { return KCALL(NtConhost, op, a, b, c, d); }
static int in_session(void) { return KCALL(NtConhost, KA(CH_MINE), 0, 0, 0, 0) != 0; }
static void vt(const char *s) { proc_flush_stdout(); sys_write(1, s, strlen(s)); }

typedef BOOL (WINAPI *cp_fn)(const wchar *, wchar *, void *, void *, BOOL, DWORD, void *, const wchar *, void *, void *);
static BOOL WINAPI AllocConsole(void)
{
    if (in_session()) { set_err(5); return 0; }            /* it has one already */
    cp_fn cp = (cp_fn)find_export(find_dll("kernel32.dll"), "CreateProcessW");
    if (!cp) return 0;
    wchar cmd[64];
    char a[64];
    fmt_snprintf(a, sizeof a, "terminal.exe /attach %u", (u32)TEB_PID(teb()));
    cmd[utf8_to_utf16(a, strlen(a), cmd, 63)] = 0;
    u8 si[ON64(104, 68)];
    HANDLE pi[4];
    memset(si, 0, sizeof si); memset(pi, 0, sizeof pi);
    *(u32 *)si = sizeof si;
    if (!cp(NULL, cmd, NULL, NULL, 0, 0, NULL, NULL, si, pi)) return 0;
    sys_close(KA(pi[0])); sys_close(KA(pi[1]));
    for (int i = 0; i < 100; i++) { if (in_session()) return 1; sys_sleep(50); }
    set_err(1460);
    return 0;
}
static BOOL WINAPI FreeConsole(void) { proc_flush_stdout(); KCALL(NtConhost, KA(CH_DETACH), 0, 0, 0, 0); return 1; }
static BOOL WINAPI AttachConsole(DWORD pid)
{
    if (in_session()) { set_err(5); return 0; }
    if (pid == 0xFFFFFFFF) { set_err(6); return 0; }       /* ATTACH_PARENT_PROCESS: a child of a session is in it from the start */
    if (KCALL(NtConhost, KA(CH_ATTACH), 0, KA(pid), 0, 0)) return 1;
    set_err(6);
    return 0;
}
static void *WINAPI GetConsoleWindow(void) { return (void *)KCALL(NtConhost, KA(CH_WINDOW), 0, 0, 0, 0); }
static BOOL WINAPI SetConsoleTitleW(const wchar *t)
{
    if (!t) return 0;
    return KCALL(NtConhost, KA(CH_TITLE), 1, KA(t), KA(wcslen(t)), 0) != 0;
}
static DWORD WINAPI GetConsoleTitleW(wchar *buf, DWORD n)
{
    if (!buf || !n) return 0;
    buf[0] = 0;
    if (!KCALL(NtConhost, KA(CH_TITLE), 0, KA(buf), KA(n), 0)) return 0;
    return (DWORD)wcslen(buf);
}
typedef struct { short X, Y; } COORD_;
static BOOL WINAPI SetConsoleCursorPosition(HANDLE h, COORD_ c)
{
    (void)h;
    char s[32];
    fmt_snprintf(s, sizeof s, "\x1b[%d;%dH", c.Y + 1, c.X + 1);
    vt(s);
    return 1;
}
typedef struct { DWORD dwSize; BOOL bVisible; } CCI_;
static BOOL WINAPI SetConsoleCursorInfo(HANDLE h, const CCI_ *c)
{
    (void)h;
    if (!c) { set_err(87); return 0; }
    vt(c->bVisible ? "\x1b[?25h" : "\x1b[?25l");
    return 1;
}
static BOOL WINAPI GetConsoleCursorInfo(HANDLE h, CCI_ *c) { (void)h; if (!c) return 0; c->dwSize = 25; c->bVisible = 1; return 1; }
static BOOL fill(wchar ch, DWORD n, COORD_ at, DWORD *done)
{
    if (done) *done = 0;
    char s[64], u[8];
    fmt_snprintf(s, sizeof s, "\x1b" "7\x1b[%d;%dH", at.Y + 1, at.X + 1);       /* save the cursor, go there */
    vt(s);
    int ul = (int)utf16_to_utf8(&ch, 1, u, 7);
    if (ch == ' ' && n >= 80 * 20) vt("\x1b[J");           /* "cls": erase to the end of the screen */
    else for (DWORD i = 0; i < n; i++) sys_write(1, u, KA(ul));
    vt("\x1b" "8");
    if (done) *done = n;
    return 1;
}
static BOOL WINAPI FillConsoleOutputCharacterW(HANDLE h, wchar ch, DWORD n, COORD_ at, DWORD *done) { (void)h; return fill(ch, n, at, done); }
static BOOL WINAPI FillConsoleOutputCharacterA(HANDLE h, char ch, DWORD n, COORD_ at, DWORD *done) { (void)h; return fill((wchar)(u8)ch, n, at, done); }
static BOOL WINAPI FillConsoleOutputAttribute(HANDLE h, u16 attr, DWORD n, COORD_ at, DWORD *done) { (void)h; (void)attr; (void)at; if (done) *done = n; return 1; }
static BOOL WINAPI GenerateConsoleCtrlEvent(DWORD ev, DWORD group)
{
    if (ev > 1) { set_err(87); return 0; }
    if (KCALL(NtConhost, KA(CH_EVENT), KA(ev), KA(group), 0, 0)) return 1;
    set_err(87);
    return 0;
}
static DWORD WINAPI GetConsoleProcessList(DWORD *list, DWORD n) { if (list && n) list[0] = (DWORD)TEB_PID(teb()); return 1; }

/* CHAR_INFO rectangles (no attributes yet): the text of each line, the cursor stays where it was */
typedef struct { u16 ch, attr; } CHARINFO;
typedef struct { short l, t, r, b; } SRECT;
static BOOL put_rect(const CHARINFO *ci, COORD_ size, COORD_ from, SRECT *at, int wide)
{
    if (!ci || !at || size.X <= 0) { set_err(87); return 0; }
    vt("\x1b" "7");
    for (int y = at->t, sy = from.Y; y <= at->b && sy < size.Y; y++, sy++) {
        char s[32], line[1024];
        int n = 0;
        fmt_snprintf(s, sizeof s, "\x1b[%d;%dH", y + 1, at->l + 1);
        vt(s);
        for (int x = at->l, sx = from.X; x <= at->r && sx < size.X && n < 1020; x++, sx++) {
            wchar w = ci[sy * size.X + sx].ch;
            if (!wide) line[n++] = (char)w;
            else n += (int)utf16_to_utf8(&w, 1, line + n, 4);
        }
        sys_write(1, line, KA(n));
    }
    vt("\x1b" "8");
    return 1;
}
static BOOL WINAPI WriteConsoleOutputW(HANDLE h, const CHARINFO *ci, COORD_ size, COORD_ from, SRECT *at) { (void)h; return put_rect(ci, size, from, at, 1); }
static BOOL WINAPI WriteConsoleOutputA(HANDLE h, const CHARINFO *ci, COORD_ size, COORD_ from, SRECT *at) { (void)h; return put_rect(ci, size, from, at, 0); }
static BOOL WINAPI WriteConsoleOutputCharacterW(HANDLE h, const wchar *s, DWORD n, COORD_ at, DWORD *done)
{
    (void)h;
    char b[32], u[4];
    if (done) *done = 0;
    fmt_snprintf(b, sizeof b, "\x1b" "7\x1b[%d;%dH", at.Y + 1, at.X + 1);
    vt(b);
    for (DWORD i = 0; i < n; ) { size_t k = s[i] >= 0xD800 && s[i] < 0xDC00 && i + 1 < n ? 2 : 1; sys_write(1, u, utf16_to_utf8(s + i, k, u, 4)); i += (DWORD)k; }
    vt("\x1b" "8");
    if (done) *done = n;
    return 1;
}
/* whole lines up or down: what programs do with it (the lines that stay blank get the fill character's place) */
static BOOL WINAPI ScrollConsoleScreenBufferW(HANDLE h, const SRECT *r, const SRECT *clip, COORD_ to, const CHARINFO *f)
{
    (void)h; (void)clip; (void)f;
    if (!r) { set_err(87); return 0; }
    int d = to.Y - r->t, top = d < 0 ? to.Y : r->t, bot = d < 0 ? r->b : r->b + d;
    if (to.X != r->l) { set_err(50); return 0; }
    if (!d) return 1;
    char s[80];
    fmt_snprintf(s, sizeof s, "\x1b" "7\x1b[%d;%dr\x1b[%d%c\x1b[r\x1b" "8", top + 1, bot + 1, d < 0 ? -d : d, d < 0 ? 'S' : 'T');
    vt(s);
    return 1;
}

#define E(n) { #n, (void *)n }
static const export_t conapi_exports[] = {
    E(AllocConsole), E(AttachConsole), E(FillConsoleOutputAttribute), E(FillConsoleOutputCharacterA), E(FillConsoleOutputCharacterW),
    E(FreeConsole), E(GenerateConsoleCtrlEvent), E(GetConsoleCursorInfo), E(GetConsoleProcessList),
    E(GetConsoleTitleW), E(GetConsoleWindow), E(PortalsConhost), E(SetConsoleCursorInfo),
    E(SetConsoleCursorPosition), E(SetConsoleTitleW), E(WriteConsoleOutputA), E(WriteConsoleOutputW), E(WriteConsoleOutputCharacterW),
    E(ScrollConsoleScreenBufferW), { "ScrollConsoleScreenBufferA", (void *)ScrollConsoleScreenBufferW },
    { NULL, NULL }
};
USER_DLL(conapi, "kernel32.dll", conapi_exports);
