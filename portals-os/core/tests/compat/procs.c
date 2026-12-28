/* procs.c - CreateProcess in detail: current folder, environment block, attribute lists, suspended
 * starts, jobs, snapshots, the thread contexts debuggers and garbage collectors use. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#ifdef _WIN64
#define IP Rip
#define SP Rsp
#else
#define IP Eip
#define SP Esp
#endif
#include <tlhelp32.h>
#include <psapi.h>
#include "t.h"

static volatile LONG spins, hijacked;
static DWORD WINAPI spinner(void *a) { (void)a; for (;;) spins++; return 0; }
static void landed(void) { hijacked = 1; ExitThread(99); }

int main(int argc, char **argv)
{
    char self[MAX_PATH], cmd[600], dir[MAX_PATH], v[64];
    GetModuleFileNameA(NULL, self, MAX_PATH);
    if (argc > 1 && !strcmp(argv[1], "where")) {           /* child: is everything as the parent said? */
        GetCurrentDirectoryA(MAX_PATH, dir);
        GetEnvironmentVariableA("ONLY", v, sizeof v);
        STARTUPINFOA si;
        GetStartupInfoA(&si);
        HANDLE h = (HANDLE)(ULONG_PTR)strtoull(argv[2], NULL, 10), h2 = (HANDLE)(ULONG_PTR)strtoull(argv[3], NULL, 10);
        DWORD fl;
        int bad = (_stricmp(dir, "C:\\PORTALS") != 0) | (strcmp(v, "this") != 0) << 1 | (getenv("PATH") != NULL) << 2 | !SetEvent(h) << 3 |
                  (GetHandleInformation(h2, &fl) != 0) << 4 | (!si.lpTitle || strcmp(si.lpTitle, "a title")) << 5;
        return bad ? 100 + bad : 21;
    }
    if (argc > 1 && !strcmp(argv[1], "sleep")) { Sleep(60000); return 0; }
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE e1 = CreateEventA(&sa, TRUE, FALSE, NULL), e2 = CreateEventA(&sa, TRUE, FALSE, NULL);
    DWORD n, code;
    /* only e1 is in the handle list */
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    STARTUPINFOEXA si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.lpTitle = "a title";
    si.lpAttributeList = malloc(size);
    CHECK(InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size));
    CHECK(UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &e1, sizeof e1, NULL, NULL));
    PROCESS_INFORMATION pi;
    sprintf(cmd, "\"%s\" where %llu %llu", self, (unsigned long long)(ULONG_PTR)e1, (unsigned long long)(ULONG_PTR)e2);
    CHECK(CreateProcessA(self, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, "ONLY=this\0SystemRoot=C:\\PORTALS\0", "C:\\PORTALS", &si.StartupInfo, &pi));
    CHECK(WaitForSingleObject(e1, 200) == WAIT_TIMEOUT);    /* it is suspended */
    CHECK(ResumeThread(pi.hThread) == 1);
    CHECK(WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code) && code == 21);
    CHECK(WaitForSingleObject(e1, 0) == WAIT_OBJECT_0);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);

    /* a job that takes its processes along */
    HANDLE job = CreateJobObjectA(NULL, NULL), port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    CHECK(SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li));
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT ap = { (void *)5, port };
    CHECK(SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &ap, sizeof ap));
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si.StartupInfo;
    sprintf(cmd, "\"%s\" sleep", self);
    CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si.StartupInfo, &pi));
    BOOL in = 0;
    CHECK(AssignProcessToJobObject(job, pi.hProcess) && IsProcessInJob(pi.hProcess, job, &in) && in);
    ResumeThread(pi.hThread);
    ULONG_PTR key; OVERLAPPED *o;
    CHECK(GetQueuedCompletionStatus(port, &n, &key, &o, 5000) && n == JOB_OBJECT_MSG_NEW_PROCESS && key == 5 && (DWORD)(ULONG_PTR)o == pi.dwProcessId);
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION ac;
    CHECK(QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &ac, sizeof ac, NULL) && ac.ActiveProcesses == 1);
    CHECK(WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT);
    CloseHandle(job);
    CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);

    /* another process's memory, and the modules of this one */
    int here = 1234, there = 0;
    SIZE_T got;
    HANDLE me = OpenProcess(PROCESS_ALL_ACCESS, FALSE, GetCurrentProcessId());
    CHECK(me && ReadProcessMemory(me, &here, &there, sizeof here, &got) && there == 1234 && got == 4);
    CHECK(!ReadProcessMemory(me, (void *)8, &there, 4, &got) && GetLastError() == ERROR_PARTIAL_COPY);
    HMODULE mods[64];
    CHECK(EnumProcessModules(me, mods, sizeof mods, &n) && n >= 16 && mods[0] == GetModuleHandleA(NULL));
    CHECK(GetModuleBaseNameA(me, GetModuleHandleA("kernel32.dll"), v, sizeof v) && !_stricmp(v, "kernel32.dll"));
    CloseHandle(me);

    /* stop a running thread, look where it is, send it elsewhere */
    HANDLE t = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    while (!spins) Sleep(1);
    CHECK(SuspendThread(t) == 0);
    CONTEXT *c = _aligned_malloc(sizeof *c, 16);
    memset(c, 0, sizeof *c);
    c->ContextFlags = CONTEXT_FULL;
    CHECK(GetThreadContext(t, c));
    LONG s0 = spins;
    Sleep(30);
    CHECK(spins == s0);
    CHECK(c->IP >= (DWORD_PTR)spinner && c->IP < (DWORD_PTR)spinner + 256);
    c->IP = (DWORD_PTR)landed;
    c->SP = (c->SP & ~(DWORD_PTR)15) - sizeof(void *);
    CHECK(SetThreadContext(t, c) && ResumeThread(t) == 1);
    CHECK(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && hijacked && GetExitCodeThread(t, &code) && code == 99);
    DONE("procs");
}
