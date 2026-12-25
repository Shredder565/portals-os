/* pipeio.c - pipes, redirected children, overlapped I/O, I/O completion ports. */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include "t.h"

static HANDLE spawn(const char *args, HANDLE in, HANDLE out)
{
    char self[MAX_PATH], cmd[MAX_PATH + 100];
    GetModuleFileNameA(NULL, self, MAX_PATH);
    snprintf(cmd, sizeof cmd, "\"%s\" %s", self, args);
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in; si.hStdOutput = out; si.hStdError = out;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return NULL;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static DWORD WINAPI late_writer(void *h) { DWORD n; Sleep(50); WriteFile(h, "late", 4, &n, NULL); return 0; }
static VOID CALLBACK on_read(DWORD err, DWORD n, OVERLAPPED *o) { (void)err; o->Offset = n; o->Pointer = o->Pointer; o->OffsetHigh = 77; }

int main(int argc, char **argv)
{
    DWORD n, avail;
    char b[256];
    if (argc > 1 && !strcmp(argv[1], "upper")) {           /* the child: stdin to upper case on stdout */
        int c;
        while ((c = getchar()) != EOF) putchar(c >= 'a' && c <= 'z' ? c - 32 : c);
        return 5;
    }
    /* anonymous pipes to a child and back */
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE cr, pw, pr, cw;
    CHECK(CreatePipe(&cr, &pw, &sa, 0) && CreatePipe(&pr, &cw, &sa, 0));
    SetHandleInformation(pw, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(pr, HANDLE_FLAG_INHERIT, 0);
    HANDLE p = spawn("upper", cr, cw);
    CHECK(p != NULL);
    CloseHandle(cr); CloseHandle(cw);
    CHECK(WriteFile(pw, "hello pipe\n", 11, &n, NULL) && n == 11);
    CloseHandle(pw);
    int got = 0;
    while (ReadFile(pr, b + got, sizeof b - 1 - (DWORD)got, &n, NULL) && n) got += (int)n;
    CHECK(GetLastError() == ERROR_BROKEN_PIPE);
    b[got] = 0;
    CHECK(!strncmp(b, "HELLO PIPE", 10));
    WaitForSingleObject(p, INFINITE);
    CHECK(GetExitCodeProcess(p, &n) && n == 5);
    CloseHandle(p); CloseHandle(pr);
    /* a file as the child's output */
    HANDLE f = CreateFileA("C:\\PIPEIO.TXT", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, 0, NULL);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, 3, &sa, OPEN_EXISTING, 0, NULL);
    CHECK(nul != INVALID_HANDLE_VALUE && ReadFile(nul, b, 1, &n, NULL) && n == 0 && WriteFile(nul, b, 9, &n, NULL) && n == 9);
    CreatePipe(&cr, &pw, &sa, 0);
    SetHandleInformation(pw, HANDLE_FLAG_INHERIT, 0);
    p = spawn("upper", cr, f);
    CloseHandle(cr);
    WriteFile(pw, "to a file", 9, &n, NULL);
    CloseHandle(pw);
    WaitForSingleObject(p, INFINITE);
    CloseHandle(p);
    SetFilePointer(f, 0, NULL, FILE_BEGIN);
    CHECK(ReadFile(f, b, sizeof b, &n, NULL) && n == 9 && !memcmp(b, "TO A FILE", 9));
    CloseHandle(f);

    /* a named pipe, overlapped, with a completion port */
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    HANDLE s = CreateNamedPipeA("\\\\.\\pipe\\portals-test", PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE, 2, 4096, 4096, 0, NULL);
    CHECK(s != INVALID_HANDLE_VALUE && port && CreateIoCompletionPort(s, port, 42, 0) == port);
    OVERLAPPED o = { 0 }, o2 = { 0 }, *po;
    ULONG_PTR key;
    CHECK(!ConnectNamedPipe(s, &o) && GetLastError() == ERROR_IO_PENDING);
    CHECK(!GetQueuedCompletionStatus(port, &n, &key, &po, 10) && GetLastError() == WAIT_TIMEOUT && !po);
    HANDLE c = CreateFileA("\\\\.\\pipe\\portals-test", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(c != INVALID_HANDLE_VALUE);
    CHECK(GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && key == 42 && po == &o);
    CHECK(WriteFile(c, "one", 3, &n, NULL) && WriteFile(c, "second", 6, &n, NULL));
    CHECK(PeekNamedPipe(s, NULL, 0, NULL, &avail, NULL) && avail == 9);
    BOOL r = ReadFile(s, b, 100, &n, &o);                   /* one message at a time */
    CHECK((r || GetLastError() == ERROR_IO_PENDING) && GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && n == 3 && !memcmp(b, "one", 3));
    r = ReadFile(s, b, 4, &n, &o);                          /* too small for the message */
    CHECK(!r && GetLastError() == ERROR_MORE_DATA);
    CHECK(!GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && po == &o && GetLastError() == ERROR_MORE_DATA);
    r = ReadFile(s, b, 100, &n, &o);
    CHECK((r || GetLastError() == ERROR_IO_PENDING) && GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && n == 2);
    CHECK(!ReadFile(s, b, 100, &n, &o2) && GetLastError() == ERROR_IO_PENDING);
    CHECK(CancelIoEx(s, &o2));
    CHECK(!GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && po == &o2 && GetLastError() == ERROR_OPERATION_ABORTED);
    CHECK(PostQueuedCompletionStatus(port, 7, 8, &o) && GetQueuedCompletionStatus(port, &n, &key, &po, 0) && n == 7 && key == 8 && po == &o);
    HANDLE t = CreateThread(NULL, 0, late_writer, c, 0, NULL);
    CHECK(!ReadFile(s, b, 100, &n, &o) && GetLastError() == ERROR_IO_PENDING);
    CHECK(GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && n == 4 && !memcmp(b, "late", 4));
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t); CloseHandle(c);
    r = ReadFile(s, b, 100, &n, &o);
    if (!r && GetLastError() == ERROR_IO_PENDING) r = GetQueuedCompletionStatus(port, &n, &key, &po, 5000);
    CHECK(!r && GetLastError() == ERROR_BROKEN_PIPE);
    CHECK(DisconnectNamedPipe(s));
    CloseHandle(s);

    /* overlapped file reads: events, a port, a completion routine */
    f = CreateFileA("C:\\PIPEIO.TXT", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    CHECK(f != INVALID_HANDLE_VALUE);
    memset(&o, 0, sizeof o);
    o.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    o.Offset = 3;
    r = ReadFile(f, b, 1, NULL, &o);
    CHECK((r || GetLastError() == ERROR_IO_PENDING) && GetOverlappedResult(f, &o, &n, TRUE) && n == 1 && b[0] == 'A' && WaitForSingleObject(o.hEvent, 0) == WAIT_OBJECT_0);
    o.Offset = 1000;
    r = ReadFile(f, b, 1, NULL, &o);
    if (!r && GetLastError() == ERROR_IO_PENDING) r = GetOverlappedResult(f, &o, &n, TRUE);
    CHECK(!r && GetLastError() == ERROR_HANDLE_EOF);
    memset(&o, 0, sizeof o);
    CHECK(ReadFileEx(f, b, 2, &o, on_read));
    CHECK(SleepEx(1000, TRUE) == WAIT_IO_COMPLETION && o.OffsetHigh == 77 && o.Offset == 2 && !memcmp(b, "TO", 2));
    CloseHandle(f);
    CHECK(GetFileAttributesA("C:\\PIPEIO.TXT") == INVALID_FILE_ATTRIBUTES);
    CloseHandle(port);
    DONE("pipeio");
}
