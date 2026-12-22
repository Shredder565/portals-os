/*
 * sc.c - sc.exe: talk to the service control manager from the shell.
 *   sc query [name]            sc qc name            sc start name [args]
 *   sc stop|pause|continue|interrogate name
 *   sc create name binPath= <program> [start= auto|demand|disabled]
 *             [depend= a/b] [obj= LocalSystem|"NT AUTHORITY\LocalService"] [DisplayName= text]
 *   sc config name [start= ..] [binPath= ..] [depend= ..] [obj= ..]
 *   sc failure name reset= <seconds> actions= restart/<ms>[/restart/<ms>...]
 *   sc qfailure name           sc delete name
 * Options are written like on Windows: "start= auto" (the value is the next word).
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static void pw(const wchar_t *s)
{
    char a[600];
    WideCharToMultiByte(CP_UTF8, 0, s ? s : L"", -1, a, sizeof a, NULL, NULL);
    printf("%s", a);
}
static const char *state_name(DWORD s)
{
    static const char *const n[] = { "?", "STOPPED", "START_PENDING", "STOP_PENDING", "RUNNING", "CONTINUE_PENDING", "PAUSE_PENDING", "PAUSED" };
    return s < 8 ? n[s] : "?";
}
static void print_status(const wchar_t *name, const SERVICE_STATUS_PROCESS *st)
{
    printf("\nSERVICE_NAME: "); pw(name);
    printf("\n        TYPE               : %lx  %s\n", st->dwServiceType, st->dwServiceType & 0x10 ? "WIN32_OWN_PROCESS" : "WIN32_SHARE_PROCESS");
    printf("        STATE              : %lu  %s\n", st->dwCurrentState, state_name(st->dwCurrentState));
    printf("                                (%s, %s)\n", st->dwControlsAccepted & SERVICE_ACCEPT_STOP ? "STOPPABLE" : "NOT_STOPPABLE",
           st->dwControlsAccepted & SERVICE_ACCEPT_PAUSE_CONTINUE ? "PAUSABLE" : "NOT_PAUSABLE");
    printf("        WIN32_EXIT_CODE    : %lu  (0x%lx)\n", st->dwWin32ExitCode, st->dwWin32ExitCode);
    printf("        SERVICE_EXIT_CODE  : %lu  (0x%lx)\n", st->dwServiceSpecificExitCode, st->dwServiceSpecificExitCode);
    printf("        CHECKPOINT         : 0x%lx\n        WAIT_HINT          : 0x%lx\n", st->dwCheckPoint, st->dwWaitHint);
    printf("        PID                : %lu\n", st->dwProcessId);
}
static int fail(const char *what)
{
    DWORD e = GetLastError();
    const char *t = e == 5 ? "Access is denied." : e == 1060 ? "The specified service does not exist as an installed service." :
                    e == 1056 ? "An instance of the service is already running." : e == 1062 ? "The service has not been started." :
                    e == 1073 ? "The specified service already exists." : e == 1058 ? "The service cannot be started: it is disabled." :
                    e == 1068 ? "The dependency service or group failed to start." : e == 1053 ? "The service did not respond to the start or control request in a timely fashion." :
                    e == 1072 ? "The specified service has been marked for deletion." : e == 1061 ? "The service cannot accept control messages at this time." :
                    e == 1052 ? "The requested control is not valid for this service." : e == 1722 ? "The service control manager is not running." : "";
    printf("[SC] %s FAILED %lu:\n\n%s\n", what, e, t);
    return (int)e;
}
static const wchar_t *opt(int argc, wchar_t **argv, const wchar_t *name)
{
    for (int i = 3; i + 1 < argc; i++) if (!_wcsicmp(argv[i], name)) return argv[i + 1];
    return NULL;
}
static DWORD start_type(const wchar_t *s)
{
    if (!s) return SERVICE_NO_CHANGE;
    return !_wcsicmp(s, L"auto") ? SERVICE_AUTO_START : !_wcsicmp(s, L"disabled") ? SERVICE_DISABLED : SERVICE_DEMAND_START;
}
static wchar_t *deps_of(const wchar_t *s, wchar_t *buf)           /* a/b -> a\0b\0\0 */
{
    if (!s) return NULL;
    int n = 0;
    for (; *s && n < 250; s++) buf[n++] = *s == '/' ? 0 : *s;
    buf[n++] = 0; buf[n] = 0;
    return buf;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 2) {
        printf("usage: sc query [name] | qc name | start name [args] | stop name | pause name | continue name |\n"
               "          create name binPath= <program> [start= auto|demand|disabled] [depend= a/b] [obj= account] |\n"
               "          config name [start= ..] [binPath= ..] | failure name reset= <s> actions= restart/<ms> | qfailure name | delete name\n");
        return 1;
    }
    const wchar_t *cmd = argv[1], *name = argc > 2 ? argv[2] : NULL;
    int create = !_wcsicmp(cmd, L"create");
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, create ? SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT : SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm) return fail("OpenSCManager");
    wchar_t dbuf[260];
    if (!_wcsicmp(cmd, L"query") && !name) {
        DWORD need = 0, n = 0, resume = 0;
        EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, NULL, 0, &need, &n, &resume, NULL);
        BYTE *buf = malloc(need + 16);
        if (!EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_STATE_ALL, buf, need, &need, &n, &resume, NULL)) return fail("EnumServicesStatusEx");
        ENUM_SERVICE_STATUS_PROCESSW *e = (void *)buf;
        for (DWORD i = 0; i < n; i++) { print_status(e[i].lpServiceName, &e[i].ServiceStatusProcess); }
        printf("\n[SC] %lu service(s)\n", n);
        return 0;
    }
    if (!name) { printf("sc: which service?\n"); return 1; }
    if (create) {
        const wchar_t *bin = opt(argc, argv, L"binPath=");
        if (!bin) { printf("sc create: binPath= is missing\n"); return 1; }
        DWORD st = start_type(opt(argc, argv, L"start="));
        SC_HANDLE s = CreateServiceW(scm, name, opt(argc, argv, L"DisplayName="), SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                     st == SERVICE_NO_CHANGE ? SERVICE_DEMAND_START : st, SERVICE_ERROR_NORMAL, bin, NULL, NULL,
                                     deps_of(opt(argc, argv, L"depend="), dbuf), opt(argc, argv, L"obj="), NULL);
        if (!s) return fail("CreateService");
        printf("[SC] CreateService SUCCESS\n");
        return 0;
    }
    DWORD access = !_wcsicmp(cmd, L"start") ? SERVICE_START | SERVICE_QUERY_STATUS : !_wcsicmp(cmd, L"stop") ? SERVICE_STOP | SERVICE_QUERY_STATUS :
                   (!_wcsicmp(cmd, L"pause") || !_wcsicmp(cmd, L"continue")) ? SERVICE_PAUSE_CONTINUE | SERVICE_QUERY_STATUS :
                   !_wcsicmp(cmd, L"interrogate") ? SERVICE_INTERROGATE | SERVICE_QUERY_STATUS : !_wcsicmp(cmd, L"delete") ? DELETE :
                   (!_wcsicmp(cmd, L"config") || !_wcsicmp(cmd, L"failure")) ? SERVICE_CHANGE_CONFIG :
                   (!_wcsicmp(cmd, L"qc") || !_wcsicmp(cmd, L"qfailure")) ? SERVICE_QUERY_CONFIG : SERVICE_QUERY_STATUS;
    SC_HANDLE s = OpenServiceW(scm, name, access);
    if (!s) return fail("OpenService");
    SERVICE_STATUS_PROCESS sp;
    DWORD need;
    memset(&sp, 0, sizeof sp);
    if (!_wcsicmp(cmd, L"query") || !_wcsicmp(cmd, L"queryex")) {
        if (!QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &need)) return fail("QueryServiceStatus");
        print_status(name, &sp);
    } else if (!_wcsicmp(cmd, L"start")) {
        if (!StartServiceW(s, (DWORD)(argc - 3), (const wchar_t **)argv + 3)) return fail("StartService");
        for (int i = 0; i < 50; i++) {                         /* show it running when it gets there quickly */
            QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &need);
            if (sp.dwCurrentState != SERVICE_START_PENDING) break;
            Sleep(100);
        }
        print_status(name, &sp);
    } else if (!_wcsicmp(cmd, L"stop") || !_wcsicmp(cmd, L"pause") || !_wcsicmp(cmd, L"continue") || !_wcsicmp(cmd, L"interrogate")) {
        DWORD code = !_wcsicmp(cmd, L"stop") ? SERVICE_CONTROL_STOP : !_wcsicmp(cmd, L"pause") ? SERVICE_CONTROL_PAUSE :
                     !_wcsicmp(cmd, L"continue") ? SERVICE_CONTROL_CONTINUE : SERVICE_CONTROL_INTERROGATE;
        if (!ControlService(s, code, (SERVICE_STATUS *)&sp)) return fail("ControlService");
        for (int i = 0; code == SERVICE_CONTROL_STOP && i < 50; i++) {
            QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &need);
            if (sp.dwCurrentState == SERVICE_STOPPED) break;
            Sleep(100);
        }
        print_status(name, &sp);
    } else if (!_wcsicmp(cmd, L"delete")) {
        if (!DeleteService(s)) return fail("DeleteService");
        printf("[SC] DeleteService SUCCESS\n");
    } else if (!_wcsicmp(cmd, L"qc")) {
        static BYTE buf[4096];
        QUERY_SERVICE_CONFIGW *c = (void *)buf;
        if (!QueryServiceConfigW(s, c, sizeof buf, &need)) return fail("QueryServiceConfig");
        printf("[SC] QueryServiceConfig SUCCESS\n\nSERVICE_NAME: "); pw(name);
        printf("\n        TYPE               : %lx  WIN32_OWN_PROCESS\n", c->dwServiceType);
        printf("        START_TYPE         : %lu   %s\n", c->dwStartType, c->dwStartType == 2 ? "AUTO_START" : c->dwStartType == 3 ? "DEMAND_START" : c->dwStartType == 4 ? "DISABLED" : "?");
        printf("        ERROR_CONTROL      : %lu\n        BINARY_PATH_NAME   : ", c->dwErrorControl); pw(c->lpBinaryPathName);
        printf("\n        DISPLAY_NAME       : "); pw(c->lpDisplayName);
        printf("\n        DEPENDENCIES       : ");
        for (const wchar_t *d = c->lpDependencies; d && *d; d += wcslen(d) + 1) { pw(d); printf(" "); }
        printf("\n        SERVICE_START_NAME : "); pw(c->lpServiceStartName);
        printf("\n");
    } else if (!_wcsicmp(cmd, L"config")) {
        if (!ChangeServiceConfigW(s, SERVICE_NO_CHANGE, start_type(opt(argc, argv, L"start=")), SERVICE_NO_CHANGE, opt(argc, argv, L"binPath="),
                                  NULL, NULL, deps_of(opt(argc, argv, L"depend="), dbuf), opt(argc, argv, L"obj="), NULL, opt(argc, argv, L"DisplayName=")))
            return fail("ChangeServiceConfig");
        printf("[SC] ChangeServiceConfig SUCCESS\n");
    } else if (!_wcsicmp(cmd, L"failure")) {
        SC_ACTION act[8];
        SERVICE_FAILURE_ACTIONSW fa;
        const wchar_t *a = opt(argc, argv, L"actions="), *r = opt(argc, argv, L"reset=");
        memset(&fa, 0, sizeof fa);
        fa.dwResetPeriod = r ? (DWORD)_wtoi(r) : 0;
        fa.lpsaActions = act;
        while (a && *a && fa.cActions < 8) {                   /* restart/1000/restart/5000/... */
            act[fa.cActions].Type = !_wcsnicmp(a, L"restart", 7) ? SC_ACTION_RESTART : SC_ACTION_NONE;
            while (*a && *a != '/') a++;
            if (*a) a++;
            act[fa.cActions++].Delay = (DWORD)_wtoi(a);
            while (*a && *a != '/') a++;
            if (*a) a++;
        }
        if (!ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &fa)) return fail("ChangeServiceConfig2");
        printf("[SC] ChangeServiceConfig2 SUCCESS\n");
    } else if (!_wcsicmp(cmd, L"qfailure")) {
        static BYTE buf[512];
        SERVICE_FAILURE_ACTIONSW *fa = (void *)buf;
        if (!QueryServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, buf, sizeof buf, &need)) return fail("QueryServiceConfig2");
        printf("[SC] QueryServiceConfig2 SUCCESS\n\nSERVICE_NAME: "); pw(name);
        printf("\n        RESET_PERIOD (in seconds)    : %lu\n        FAILURE_ACTIONS              :", fa->dwResetPeriod);
        for (DWORD i = 0; i < fa->cActions; i++) printf(" %s -- Delay = %lu milliseconds.", fa->lpsaActions[i].Type == SC_ACTION_RESTART ? "RESTART" : "NONE", fa->lpsaActions[i].Delay);
        printf("\n");
    } else { printf("sc: unknown command\n"); return 1; }
    CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return 0;
}
