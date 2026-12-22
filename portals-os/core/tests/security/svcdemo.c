/*
 * svcdemo.c - a small Windows service for the tests (tests/security/run.sh).
 * One program, any service name: it reports RUNNING, accepts STOP and
 * PAUSE/CONTINUE, and says in the kernel log (OutputDebugString) who it runs
 * as. A service whose name starts with "crash" ends abruptly the first time
 * it runs (a counter in HKLM\SOFTWARE\PortalsSvcDemo), to try the failure
 * actions.
 */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static SERVICE_STATUS_HANDLE sh;
static SERVICE_STATUS st;
static HANDLE stop_ev;
static char name[64];

static void say(const char *fmt, ...)
{
    char b[300];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(b, sizeof b, "[svcdemo] %s: ", name);
    vsnprintf(b + n, sizeof b - n - 2, fmt, ap);
    va_end(ap);
    strcat(b, "\n");
    OutputDebugStringA(b);
}
static void report(DWORD state, DWORD accept)
{
    st.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    st.dwCurrentState = state;
    st.dwControlsAccepted = accept;
    SetServiceStatus(sh, &st);
}
static DWORD WINAPI handler(DWORD code, DWORD type, void *data, void *ctx)
{
    (void)type; (void)data; (void)ctx;
    switch (code) {
    case SERVICE_CONTROL_STOP: say("control STOP"); report(SERVICE_STOP_PENDING, 0); SetEvent(stop_ev); return NO_ERROR;
    case SERVICE_CONTROL_PAUSE: say("control PAUSE"); report(SERVICE_PAUSED, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PAUSE_CONTINUE); return NO_ERROR;
    case SERVICE_CONTROL_CONTINUE: say("control CONTINUE"); report(SERVICE_RUNNING, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PAUSE_CONTINUE); return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE: SetServiceStatus(sh, &st); return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}
static void WINAPI service_main(DWORD argc, wchar_t **argv)
{
    char user[64] = "?";
    DWORD n = sizeof user;
    WideCharToMultiByte(CP_UTF8, 0, argv[0], -1, name, sizeof name, NULL, NULL);
    stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    sh = RegisterServiceCtrlHandlerExW(argv[0], handler, NULL);
    if (!sh) { say("RegisterServiceCtrlHandlerEx failed %lu", GetLastError()); return; }
    report(SERVICE_START_PENDING, 0);
    GetUserNameA(user, &n);
    HANDLE t;
    DWORD il = 0, elev = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        BYTE buf[64];
        if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) il = *GetSidSubAuthority(((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid, 0);
        GetTokenInformation(t, TokenElevation, &elev, 4, &n);
        CloseHandle(t);
    }
    report(SERVICE_RUNNING, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PAUSE_CONTINUE);
    say("running as %s (integrity 0x%lx), pid %lu, %lu argument(s)%s%ls", user, il, GetCurrentProcessId(), argc - 1, argc > 1 ? ": " : "", argc > 1 ? argv[1] : L"");
    HANDLE src = RegisterEventSourceA(NULL, name);
    const char *msg[1] = { "the demo service started" };
    ReportEventA(src, EVENTLOG_INFORMATION_TYPE, 0, 100, NULL, 1, 0, msg, NULL);
    DeregisterEventSource(src);
    if (!_strnicmp(name, "crash", 5)) {
        HKEY k;
        DWORD runs = 0;
        n = 4;
        RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PortalsSvcDemo", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        RegQueryValueExA(k, name, NULL, NULL, (BYTE *)&runs, &n);
        runs++;
        RegSetValueExA(k, name, 0, REG_DWORD, (BYTE *)&runs, 4);
        RegCloseKey(k);
        if (runs == 1) { say("run 1: ending without telling the service control manager"); Sleep(300); ExitProcess(3); }
        say("run %lu: staying up", runs);
    }
    WaitForSingleObject(stop_ev, INFINITE);
    say("stopping");
    report(SERVICE_STOPPED, 0);
}
int wmain(void)
{
    wchar_t empty[] = L"";
    SERVICE_TABLE_ENTRYW table[] = { { empty, service_main }, { NULL, NULL } };
    if (!StartServiceCtrlDispatcherW(table)) {
        printf("svcdemo: this is a service; start it with \"sc start <name>\" (error %lu)\n", GetLastError());
        return (int)GetLastError();
    }
    return 0;
}
