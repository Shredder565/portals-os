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
 *   ScrollConsoleScreenBufferW (no-op), FlushConsoleInputBuffer,
 *   GetNumberOfConsoleInputEvents, GenerateConsoleCtrlEvent, GetConsoleProcessList:
 *                       VT sequences into the session's output (a session's
 *                       host understands them); on the kernel console they fail
 *   PortalsConhost      private: the system call itself, for console hosts
 */
#include "../../../src/user/user.h"
#include "../conhost_abi.h"

typedef int BOOL;
typedef unsigned int DWORD;
typedef void *HANDLE;
USER_SYSCALL(NtConhost, 0x1E00);
_Static_assert(CONHOST_SYS == 0x1E00, "conhost system call number");

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static u64 WINAPI PortalsConhost(u64 op, u64 a, u64 b, u64 c, u64 d) { return NtConhost(op, a, b, c, d); }
static int in_session(void) { return NtConhost((u64)CH_MINE, 0, 0, 0, 0) != 0; }
static void vt(const char *s) { proc_flush_stdout(); sys_write(1, s, strlen(s)); }

typedef BOOL (WINAPI *cp_fn)(const wchar *, wchar *, void *, void *, BOOL, DWORD, void *, const wchar *, void *, void *);
static BOOL WINAPI AllocConsole(void)
{
    if (in_session()) { set_err(5); return 0; }            /* it has one already */
    cp_fn cp = (cp_fn)find_export(find_dll("kernel32.dll"), "CreateProcessW");
    if (!cp) return 0;
    wchar cmd[64];
    char a[64];
    fmt_snprintf(a, sizeof a, "terminal.exe /attach %u", (u32)*(u64 *)(teb() + 0x40));
    cmd[utf8_to_utf16(a, strlen(a), cmd, 63)] = 0;
    u8 si[104], pi[24];
    memset(si, 0, sizeof si); memset(pi, 0, sizeof pi);
    *(u32 *)si = 104;
    if (!cp(NULL, cmd, NULL, NULL, 0, 0, NULL, NULL, si, pi)) return 0;
    sys_close(*(u64 *)pi); sys_close(*(u64 *)(pi + 8));
    for (int i = 0; i < 100; i++) { if (in_session()) return 1; sys_sleep(50); }
    set_err(1460);
    return 0;
}
static BOOL WINAPI FreeConsole(void) { proc_flush_stdout(); NtConhost((u64)CH_DETACH, 0, 0, 0, 0); return 1; }
static BOOL WINAPI AttachConsole(DWORD pid)
{
    if (in_session()) { set_err(5); return 0; }
    if (pid == 0xFFFFFFFF) { set_err(6); return 0; }       /* ATTACH_PARENT_PROCESS: a child of a session is in it from the start */
    if (NtConhost((u64)CH_ATTACH, 0, (u64)pid, 0, 0)) return 1;
    set_err(6);
    return 0;
}
static void *WINAPI GetConsoleWindow(void) { return (void *)NtConhost((u64)CH_WINDOW, 0, 0, 0, 0); }
static BOOL WINAPI SetConsoleTitleW(const wchar *t)
{
    if (!t) return 0;
    return NtConhost((u64)CH_TITLE, 1, (u64)t, (u64)wcslen(t), 0) != 0;
}
static DWORD WINAPI GetConsoleTitleW(wchar *buf, DWORD n)
{
    if (!buf || !n) return 0;
    buf[0] = 0;
    if (!NtConhost((u64)CH_TITLE, 0, (u64)buf, (u64)n, 0)) return 0;
    return (DWORD)wcslen(buf);
}
typedef struct { short X, Y; } COORD_;
static BOOL WINAPI SetConsoleCursorPosition(HANDLE h, COORD_ c)
{
    (void)h;
    if (!in_session()) { set_err(50); return 0; }
    char s[32];
    fmt_snprintf(s, sizeof s, "\x1b[%d;%dH", c.Y + 1, c.X + 1);
    vt(s);
    return 1;
}
typedef struct { DWORD dwSize; BOOL bVisible; } CCI_;
static BOOL WINAPI SetConsoleCursorInfo(HANDLE h, const CCI_ *c)
{
    (void)h;
    if (!c || !in_session()) { set_err(50); return 0; }
    vt(c->bVisible ? "\x1b[?25h" : "\x1b[?25l");
    return 1;
}
static BOOL WINAPI GetConsoleCursorInfo(HANDLE h, CCI_ *c) { (void)h; if (!c) return 0; c->dwSize = 25; c->bVisible = 1; return 1; }
static BOOL fill(wchar ch, DWORD n, COORD_ at, DWORD *done)
{
    if (done) *done = 0;
    if (!in_session()) { set_err(50); return 0; }
    char s[64], u[8];
    fmt_snprintf(s, sizeof s, "\x1b" "7\x1b[%d;%dH", at.Y + 1, at.X + 1);       /* save the cursor, go there */
    vt(s);
    int ul = (int)utf16_to_utf8(&ch, 1, u, 7);
    if (ch == ' ' && n >= 80 * 20) vt("\x1b[J");           /* "cls": erase to the end of the screen */
    else for (DWORD i = 0; i < n; i++) sys_write(1, u, (u64)ul);
    vt("\x1b" "8");
    if (done) *done = n;
    return 1;
}
static BOOL WINAPI FillConsoleOutputCharacterW(HANDLE h, wchar ch, DWORD n, COORD_ at, DWORD *done) { (void)h; return fill(ch, n, at, done); }
static BOOL WINAPI FillConsoleOutputCharacterA(HANDLE h, char ch, DWORD n, COORD_ at, DWORD *done) { (void)h; return fill((wchar)(u8)ch, n, at, done); }
static BOOL WINAPI FillConsoleOutputAttribute(HANDLE h, u16 attr, DWORD n, COORD_ at, DWORD *done) { (void)h; (void)attr; (void)at; if (done) *done = n; return in_session(); }
static BOOL WINAPI FlushConsoleInputBuffer(HANDLE h) { (void)h; return 1; }
static BOOL WINAPI GetNumberOfConsoleInputEvents(HANDLE h, DWORD *n) { (void)h; if (n) *n = 0; return 1; }
static BOOL WINAPI GenerateConsoleCtrlEvent(DWORD ev, DWORD group) { (void)ev; (void)group; set_err(50); return 0; }
static DWORD WINAPI GetConsoleProcessList(DWORD *list, DWORD n) { if (list && n) list[0] = (DWORD)*(u64 *)(teb() + 0x40); return 1; }

#define E(n) { #n, (void *)n }
static const export_t conapi_exports[] = {
    E(AllocConsole), E(AttachConsole), E(FillConsoleOutputAttribute), E(FillConsoleOutputCharacterA), E(FillConsoleOutputCharacterW),
    E(FlushConsoleInputBuffer), E(FreeConsole), E(GenerateConsoleCtrlEvent), E(GetConsoleCursorInfo), E(GetConsoleProcessList),
    E(GetConsoleTitleW), E(GetConsoleWindow), E(GetNumberOfConsoleInputEvents), E(PortalsConhost), E(SetConsoleCursorInfo),
    E(SetConsoleCursorPosition), E(SetConsoleTitleW),
    { NULL, NULL }
};
USER_DLL(conapi, "kernel32.dll", conapi_exports);
