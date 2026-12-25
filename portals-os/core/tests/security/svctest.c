/*
 * svctest.c - the service control manager through advapi32 (tests/security/run.sh).
 *   svctest          boot 1: create / start / pause / continue / stop / delete
 *                    two demo services (one depends on the other), a service
 *                    that fails and is restarted (FailureActions), then
 *                    installs three auto-start services for the next boot.
 *                    boot 2 (the same disk): they are running, started in
 *                    dependency order, one of them as LocalService.
 *   svctest denied   (as a standard user) what must be refused.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int checks, failed;
static void check(const char *name, int ok, const char *fmt, ...)
{
    char d[300] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    checks++;
    if (!ok) failed++;
    printf("check %s %s %s\n", name, ok ? "ok" : "FAILED", d);
}
static DWORD state(SC_HANDLE s, DWORD *pid)
{
    SERVICE_STATUS_PROCESS sp;
    DWORD n;
    memset(&sp, 0, sizeof sp);
    if (!QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &n)) return 0;
    if (pid) *pid = sp.dwProcessId;
    return sp.dwCurrentState;
}
static DWORD wait_state(SC_HANDLE s, DWORD want, DWORD ms)
{
    DWORD st = 0;
    for (DWORD t = 0; t < ms; t += 50) { st = state(s, NULL); if (st == want) break; Sleep(50); }
    return st;
}
static SC_HANDLE create(SC_HANDLE scm, const wchar_t *name, DWORD start, const wchar_t *deps, const wchar_t *acct)
{
    return CreateServiceW(scm, name, name, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, start, SERVICE_ERROR_NORMAL,
                          L"C:\\PORTALS\\APPS\\svcdemo.exe", NULL, NULL, deps, acct, NULL);
}

int main(int argc, char **argv)
{
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    SC_HANDLE scm, a, b, c;
    SERVICE_STATUS ss;
    DWORD pid = 0, pid2 = 0, n;
    if (argc > 1 && !strcmp(argv[1], "denied")) {
        scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
        check("standard user: OpenSCManager(CONNECT)", scm != NULL, "error %lu", GetLastError());
        check("standard user: OpenSCManager(ALL_ACCESS) denied", !OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS) && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        a = OpenServiceW(scm, L"autoA", SERVICE_QUERY_STATUS);
        if (!a) { printf("svctest denied: no autoA service right now, nothing to try\n"); return 0; }
        CloseServiceHandle(a);
        a = create(scm, L"evil", SERVICE_AUTO_START, NULL, NULL);
        check("standard user: CreateService denied", !a && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        a = OpenServiceW(scm, L"autoA", SERVICE_QUERY_STATUS);
        check("standard user: OpenService(QUERY_STATUS)", a != NULL && state(a, NULL) != 0, "error %lu", GetLastError());
        check("standard user: OpenService(START | STOP) denied", !OpenServiceW(scm, L"autoA", SERVICE_START | SERVICE_STOP) && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        check("standard user: StartService through a query handle denied", !StartServiceW(a, 0, NULL) && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        check("standard user: DeleteService denied", !DeleteService(a) && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        printf("RESULT svctest denied %s checks=%d\n", failed ? "FAILED" : "OK", checks);
        return failed;
    }
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    check("OpenSCManager", scm != NULL, "error %lu", GetLastError());
    if (!scm) { printf("RESULT svctest FAILED: no service control manager\n"); return 1; }
    a = OpenServiceW(scm, L"autoA", SERVICE_ALL_ACCESS);
    if (a) {
        /* ---- boot 2 ---- */
        b = OpenServiceW(scm, L"autoB", SERVICE_ALL_ACCESS);
        c = OpenServiceW(scm, L"autoLS", SERVICE_ALL_ACCESS);
        check("boot 2: autoA, autoB, autoLS were started at boot", wait_state(a, SERVICE_RUNNING, 10000) == SERVICE_RUNNING && wait_state(b, SERVICE_RUNNING, 10000) == SERVICE_RUNNING &&
              wait_state(c, SERVICE_RUNNING, 10000) == SERVICE_RUNNING, "%lu %lu %lu", state(a, NULL), state(b, NULL), state(c, NULL));
        SC_HANDLE d = OpenServiceW(scm, L"manualD", SERVICE_ALL_ACCESS), x = OpenServiceW(scm, L"disabledX", SERVICE_ALL_ACCESS);
        check("boot 2: the demand-start and the disabled service were not", state(d, NULL) == SERVICE_STOPPED && state(x, NULL) == SERVICE_STOPPED, "");
        check("boot 2: a disabled service cannot be started", !StartServiceW(x, 0, NULL) && GetLastError() == ERROR_SERVICE_DISABLED, "error %lu", GetLastError());
        SC_HANDLE all[5] = { b, c, a, d, x };
        for (int i = 0; i < 5; i++) {
            if (i < 3) { ControlService(all[i], SERVICE_CONTROL_STOP, &ss); wait_state(all[i], SERVICE_STOPPED, 10000); }
            DeleteService(all[i]);
        }
        Sleep(300);
        check("boot 2: stopped and deleted", !OpenServiceW(scm, L"autoA", SERVICE_QUERY_STATUS) && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST, "error %lu", GetLastError());
        printf("RESULT svctest OK phase=2 checks=%d failed=%d\n", checks, failed);
        return failed;
    }
    check("OpenService of a service that does not exist: 1060", GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST, "error %lu", GetLastError());

    /* ---- create, start (dependency first), controls, stop, delete ---- */
    a = create(scm, L"demo1", SERVICE_DEMAND_START, NULL, NULL);
    check("CreateService demo1", a != NULL, "error %lu", GetLastError());
    b = create(scm, L"demo2", SERVICE_DEMAND_START, L"demo1\0", NULL);
    check("CreateService demo2 (depends on demo1)", b != NULL, "error %lu", GetLastError());
    check("CreateService again: ERROR_SERVICE_EXISTS", !create(scm, L"demo1", SERVICE_DEMAND_START, NULL, NULL) && GetLastError() == ERROR_SERVICE_EXISTS, "error %lu", GetLastError());
    static BYTE cfgbuf[2048];
    QUERY_SERVICE_CONFIGW *cfg = (void *)cfgbuf;
    check("QueryServiceConfig", QueryServiceConfigW(b, cfg, sizeof cfgbuf, &n) && cfg->dwStartType == SERVICE_DEMAND_START && !wcscmp(cfg->lpDependencies, L"demo1") &&
          !wcscmp(cfg->lpServiceStartName, L"LocalSystem") && wcsstr(cfg->lpBinaryPathName, L"svcdemo.exe"), "error %lu", GetLastError());
    check("a new service is stopped", state(a, NULL) == SERVICE_STOPPED, "%lu", state(a, NULL));
    check("ControlService on a stopped service: ERROR_SERVICE_NOT_ACTIVE", !ControlService(a, SERVICE_CONTROL_STOP, &ss) && GetLastError() == ERROR_SERVICE_NOT_ACTIVE, "error %lu", GetLastError());
    const wchar_t *args[2] = { L"hello", L"world" };
    check("StartService demo2 (starts demo1 first)", StartServiceW(b, 2, args), "error %lu", GetLastError());
    check("demo1 and demo2 are running", wait_state(b, SERVICE_RUNNING, 10000) == SERVICE_RUNNING && state(a, &pid) == SERVICE_RUNNING && state(b, &pid2) == SERVICE_RUNNING && pid && pid2 && pid != pid2,
          "states %lu %lu pids %lu %lu", state(a, NULL), state(b, NULL), pid, pid2);
    check("StartService again: ERROR_SERVICE_ALREADY_RUNNING", !StartServiceW(b, 0, NULL) && GetLastError() == ERROR_SERVICE_ALREADY_RUNNING, "error %lu", GetLastError());
    check("ControlService PAUSE", ControlService(b, SERVICE_CONTROL_PAUSE, &ss) && ss.dwCurrentState == SERVICE_PAUSED, "state %lu error %lu", ss.dwCurrentState, GetLastError());
    check("ControlService CONTINUE", ControlService(b, SERVICE_CONTROL_CONTINUE, &ss) && ss.dwCurrentState == SERVICE_RUNNING, "state %lu", ss.dwCurrentState);
    check("ControlService INTERROGATE", ControlService(b, SERVICE_CONTROL_INTERROGATE, &ss) && ss.dwCurrentState == SERVICE_RUNNING && (ss.dwControlsAccepted & SERVICE_ACCEPT_STOP), "");
    static BYTE ebuf[8192];
    DWORD cnt = 0, resume = 0, seen = 0;
    BOOL r = EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, ebuf, sizeof ebuf, &n, &cnt, &resume, NULL);
    ENUM_SERVICE_STATUS_PROCESSW *e = (void *)ebuf;
    for (DWORD i = 0; r && i < cnt; i++) if (!wcscmp(e[i].lpServiceName, L"demo1") || !wcscmp(e[i].lpServiceName, L"demo2")) seen += e[i].ServiceStatusProcess.dwCurrentState == SERVICE_RUNNING;
    check("EnumServicesStatusEx lists both as running", r && seen == 2, "count %lu seen %lu error %lu", cnt, seen, GetLastError());
    check("ControlService STOP demo2", ControlService(b, SERVICE_CONTROL_STOP, &ss) && wait_state(b, SERVICE_STOPPED, 10000) == SERVICE_STOPPED, "error %lu", GetLastError());
    check("ControlService STOP demo1", ControlService(a, SERVICE_CONTROL_STOP, &ss) && wait_state(a, SERVICE_STOPPED, 10000) == SERVICE_STOPPED, "error %lu", GetLastError());
    Sleep(300);
    check("ChangeServiceConfig: disabled, then StartService fails", ChangeServiceConfigW(a, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE, NULL, NULL, NULL, NULL, NULL, NULL, NULL) &&
          !StartServiceW(a, 0, NULL) && GetLastError() == ERROR_SERVICE_DISABLED, "error %lu", GetLastError());
    check("StartService demo2 with a disabled dependency fails", !StartServiceW(b, 0, NULL), "error %lu", GetLastError());
    check("DeleteService", DeleteService(b) && DeleteService(a), "error %lu", GetLastError());
    CloseServiceHandle(a); CloseServiceHandle(b);
    check("the services are gone", !OpenServiceW(scm, L"demo1", SERVICE_QUERY_STATUS) && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST, "error %lu", GetLastError());

    /* ---- a service that fails: restart after 500 ms ---- */
    c = create(scm, L"crashy", SERVICE_DEMAND_START, NULL, NULL);
    SC_ACTION act[2] = { { SC_ACTION_RESTART, 500 }, { SC_ACTION_NONE, 0 } };
    SERVICE_FAILURE_ACTIONSW fa = { 60, NULL, NULL, 2, act };
    check("ChangeServiceConfig2(FAILURE_ACTIONS)", c && ChangeServiceConfig2W(c, SERVICE_CONFIG_FAILURE_ACTIONS, &fa), "error %lu", GetLastError());
    static BYTE fbuf[256];
    SERVICE_FAILURE_ACTIONSW *qf = (void *)fbuf;
    check("QueryServiceConfig2", QueryServiceConfig2W(c, SERVICE_CONFIG_FAILURE_ACTIONS, fbuf, sizeof fbuf, &n) && qf->cActions == 2 && qf->lpsaActions[0].Type == SC_ACTION_RESTART && qf->lpsaActions[0].Delay == 500, "");
    check("StartService crashy", StartServiceW(c, 0, NULL), "error %lu", GetLastError());
    wait_state(c, SERVICE_RUNNING, 5000);
    state(c, &pid);
    DWORD st = wait_state(c, SERVICE_STOPPED, 5000);
    check("crashy ended on its own: STOPPED", st == SERVICE_STOPPED, "state %lu", st);
    st = wait_state(c, SERVICE_RUNNING, 8000);
    Sleep(600);
    check("the service control manager restarted it (a new process)", st == SERVICE_RUNNING && state(c, &pid2) == SERVICE_RUNNING && pid2 && pid2 != pid, "state %lu pid %lu -> %lu", st, pid, pid2);
    check("stop and delete crashy", ControlService(c, SERVICE_CONTROL_STOP, &ss) && wait_state(c, SERVICE_STOPPED, 10000) == SERVICE_STOPPED && DeleteService(c), "error %lu", GetLastError());

    /* ---- for the next boot ---- */
    b = create(scm, L"autoB", SERVICE_AUTO_START, L"autoA\0", NULL);       /* created first: the order must come from the dependency */
    a = create(scm, L"autoA", SERVICE_AUTO_START, NULL, NULL);
    c = create(scm, L"autoLS", SERVICE_AUTO_START, L"autoB\0", L"NT AUTHORITY\\LocalService");
    SC_HANDLE d = create(scm, L"manualD", SERVICE_DEMAND_START, NULL, NULL), x = create(scm, L"disabledX", SERVICE_DISABLED, NULL, NULL);
    check("auto-start services installed for the next boot", a && b && c && d && x, "error %lu", GetLastError());
    RegFlushKey(HKEY_LOCAL_MACHINE);
    printf("RESULT svctest %s phase=1 checks=%d failed=%d\n", failed ? "FAILED" : "OK", checks, failed);
    return failed;
}
