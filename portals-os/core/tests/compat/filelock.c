/* filelock.c - byte range locks: LockFile, LockFileEx (shared, exclusive, waiting), what they do to reads and writes,
 * and that they end with the handle. Another open of the file and another process count as "others". */
#include <windows.h>
#include "t.h"

static HANDLE op(const char *f) { return CreateFileA(f, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL); }
static BOOL lk(HANDLE h, DWORD fl, DWORD at, DWORD n) { OVERLAPPED o = { .Offset = at }; return LockFileEx(h, fl, 0, n, 0, &o); }
static BOOL ul(HANDLE h, DWORD at, DWORD n) { OVERLAPPED o = { .Offset = at }; return UnlockFileEx(h, 0, n, 0, &o); }
static DWORD wr(HANDLE h, DWORD at, DWORD n) { OVERLAPPED o = { .Offset = at }; char b[64] = "xyz"; DWORD d; return WriteFile(h, b, n, &d, &o) ? 0 : GetLastError(); }
static DWORD rd(HANDLE h, DWORD at, DWORD n) { OVERLAPPED o = { .Offset = at }; char b[64]; DWORD d; return ReadFile(h, b, n, &d, &o) ? 0 : GetLastError(); }
#define EX LOCKFILE_EXCLUSIVE_LOCK
#define NOW LOCKFILE_FAIL_IMMEDIATELY
static HANDLE wait_h;
static DWORD WINAPI waiter(void *a) { (void)a; return lk(wait_h, EX, 0, 10); }

int main(int argc, char **argv)
{
    char f[MAX_PATH], me[MAX_PATH], cmd[2 * MAX_PATH];
    if (argc > 1) {                                            /* the child: is 0..9 taken? */
        HANDLE h = op(argv[1]);
        return LockFile(h, 0, 0, 10, 0) ? 1 : GetLastError() == ERROR_LOCK_VIOLATION ? 33 : 2;
    }
    GetTempPathA(sizeof f, f);
    strcat(f, "filelock.dat");
    DeleteFileA(f);
    HANDLE a = op(f), b = op(f);
    CHECK(a != INVALID_HANDLE_VALUE && b != INVALID_HANDLE_VALUE && !wr(a, 0, 64));

    CHECK(LockFile(a, 0, 0, 10, 0));
    CHECK(!LockFile(b, 9, 0, 5, 0) && GetLastError() == ERROR_LOCK_VIOLATION);
    CHECK(!LockFile(a, 0, 0, 10, 0));                          /* not twice either */
    CHECK(LockFile(b, 10, 0, 5, 0));
    CHECK(!wr(a, 0, 10) && !rd(a, 0, 10));
    CHECK(rd(b, 5, 1) == ERROR_LOCK_VIOLATION && wr(b, 0, 20) == ERROR_LOCK_VIOLATION && !rd(b, 20, 10));
    CHECK(rd(a, 0, 11) == ERROR_LOCK_VIOLATION);
    CHECK(!UnlockFile(a, 0, 0, 9, 0) && GetLastError() == ERROR_NOT_LOCKED);

    STARTUPINFOA si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 0;
    GetModuleFileNameA(NULL, me, sizeof me);
    sprintf(cmd, "\"%s\" \"%s\"", me, f);
    CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CHECK(code == 33);

    /* a waiting exclusive lock gets its turn when the other one goes */
    wait_h = b;
    HANDLE t = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    CHECK(WaitForSingleObject(t, 60) == WAIT_TIMEOUT);
    CHECK(UnlockFile(a, 0, 0, 10, 0));
    CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code) && code == 1);
    CHECK(!lk(a, NOW, 0, 1) && GetLastError() == ERROR_LOCK_VIOLATION);
    CHECK(ul(b, 0, 10) && ul(b, 10, 5) && !ul(b, 10, 5));

    /* shared locks: many readers, no writer, not even the owner */
    CHECK(lk(a, NOW, 100, 50) && lk(b, NOW, 100, 50));
    CHECK(!lk(b, EX | NOW, 120, 1) && wr(a, 100, 4) == ERROR_LOCK_VIOLATION && !wr(a, 99, 1));
    CHECK(ul(a, 100, 50) && ul(b, 100, 50) && lk(b, EX | NOW, 120, 1));
    CHECK(!lk(a, NOW, 120, 1));
    CloseHandle(b);                                            /* its locks end with it */
    CHECK(lk(a, EX | NOW, 120, 1));
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    OVERLAPPED o = { .Offset = 0, .OffsetHigh = 1, .hEvent = ev };      /* far behind the end: SQLite does this */
    CHECK(LockFileEx(a, EX, 0, 1, 0, &o) && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
    CloseHandle(a);
    CHECK(DeleteFileA(f));
    DONE("filelock");
}
