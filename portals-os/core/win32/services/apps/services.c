/*
 * services.c - services.exe, the Portals service control manager.
 *
 * Started by the kernel at boot (src/se.c se_boot) as SYSTEM. It owns the
 * message port \PORTALS\scm (src/lpc.c); advapi32's service functions
 * (src/user/svcapi.c) are its clients, and so are the service programs it
 * starts (StartServiceCtrlDispatcher). Messages: src/svc_abi.h.
 *
 *   database   HKLM\SYSTEM\CurrentControlSet\Services\<name>: Type, Start
 *              (2 auto, 3 demand, 4 disabled), ErrorControl, ImagePath,
 *              DisplayName, ObjectName (LocalSystem or NT AUTHORITY\
 *              LocalService), DependOnService, FailureActions
 *   start      own-process services: one program per service. A service
 *              waits for the services it depends on to be RUNNING; auto-start
 *              services are started at boot in that order.
 *   control    STOP / PAUSE / CONTINUE / INTERROGATE reach the program's
 *              handler through a held-back request of its dispatcher.
 *   failure    a service program that ends without reporting STOPPED has
 *              failed: FailureActions (restart after a delay) apply; the event
 *              log gets a line (source "Service Control Manager").
 *   security   each client is impersonated for an access check: connecting
 *              and reading is for everyone, creating/changing/starting/stopping
 *              services for administrators and SYSTEM.
 * One thread, one loop: the port, the service processes and the timers.
 */
#include <windows.h>
#include <sddl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "../../../src/svc_abi.h"

typedef struct { unsigned type, len; unsigned long long id, conn; unsigned pid, tid; } lpc_msg;
#define LPC_REQUEST 1
#define LPC_CLOSED 2
static DWORD (WINAPI *LpcCreate)(const char *, HANDLE *);
static DWORD (WINAPI *LpcReceive)(HANDLE, lpc_msg *, void *, DWORD, DWORD);
static DWORD (WINAPI *LpcReply)(HANDLE, unsigned long long, const void *, DWORD);
static DWORD (WINAPI *LpcImpersonate)(HANDLE, unsigned long long);

#define SERVICES_KEY L"SYSTEM\\CurrentControlSet\\Services"
#define MAXSVC 48
#define MAXH 256
#define MSG_MAX 16384

typedef struct svc {
    int used;
    wchar_t name[64];
    SERVICE_STATUS st;
    DWORD pid;
    HANDLE proc;
    int connected;
    unsigned long long poll_id; int have_poll;      /* the dispatcher's held-back request */
    DWORD ctlq[8]; int nctl;
    unsigned long long ctl_id; int ctl_waiting; DWORD ctl_deadline;      /* a client waiting in ControlService */
    unsigned long long start_id; int start_waiting; DWORD start_deadline; /* a client waiting in StartService */
    int want_start;                                 /* waits for its dependencies */
    int stopping;                                   /* a STOP control was sent */
    int fails; DWORD last_fail, restart_at; int restart_pending;
    int delete_pending;
    wchar_t args[512];
} svc;
static svc svcs[MAXSVC];
static struct hnd { int kind; unsigned long long conn; svc *s; DWORD access; } hnds[MAXH];
static HANDLE port, evlog;
static PSECURITY_DESCRIPTOR scm_sd, svc_sd;
static GENERIC_MAPPING scm_map = { 0x20014, 0x20002, 0x20009, 0xF003F }, svc_map = { 0x2008D, 0x20002, 0x20170, 0xF01FF };

static void key_path(wchar_t *out, const wchar_t *name)
{
    wcscpy(out, SERVICES_KEY L"\\");
    wcsncat(out, name, 64);
}
static void logf_(const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(b, 8, "[scm] ");
    vsnprintf(b + n, sizeof b - n - 2, fmt, ap);
    va_end(ap);
    strcat(b, "\n");
    OutputDebugStringA(b);
}
static void event(WORD type, DWORD id, const char *fmt, ...)
{
    char b[400];
    wchar_t w[400];
    const wchar_t *strs[1] = { w };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    MultiByteToWideChar(CP_UTF8, 0, b, -1, w, 400);
    if (evlog) ReportEventW(evlog, type, 0, id, NULL, 1, 0, strs, NULL);
}

/* ---- the registry ----------------------------------------------------------------------- */
static HKEY svc_key(const wchar_t *name, REGSAM sam)
{
    wchar_t path[200];
    HKEY k;
    key_path(path, name);
    return RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, sam, &k) ? NULL : k;
}
static DWORD reg_dw(HKEY k, const wchar_t *v, DWORD def)
{
    DWORD d = def, n = 4, t;
    if (RegQueryValueExW(k, v, NULL, &t, (BYTE *)&d, &n) || t != REG_DWORD) return def;
    return d;
}
static void reg_str(HKEY k, const wchar_t *v, wchar_t *out, DWORD cch)
{
    DWORD n = (cch - 2) * 2, t;
    memset(out, 0, cch * 2);
    if (RegQueryValueExW(k, v, NULL, &t, (BYTE *)out, &n)) out[0] = 0;
}
static svc *find(const wchar_t *name, int add)
{
    svc *freeslot = NULL;
    for (int i = 0; i < MAXSVC; i++) {
        if (svcs[i].used && !_wcsicmp(svcs[i].name, name)) return &svcs[i];
        if (!svcs[i].used && !freeslot) freeslot = &svcs[i];
    }
    if (!add || !freeslot) return NULL;
    HKEY k = svc_key(name, KEY_READ);
    if (!k) return NULL;
    memset(freeslot, 0, sizeof *freeslot);
    freeslot->used = 1;
    wcsncpy(freeslot->name, name, 63);
    freeslot->st.dwServiceType = reg_dw(k, L"Type", SERVICE_WIN32_OWN_PROCESS);
    freeslot->st.dwCurrentState = SERVICE_STOPPED;
    freeslot->st.dwWin32ExitCode = ERROR_SERVICE_NEVER_STARTED;
    RegCloseKey(k);
    return freeslot;
}
static void load_all(void)
{
    HKEY k;
    wchar_t name[128];
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SERVICES_KEY, 0, KEY_READ, &k)) return;
    for (DWORD i = 0;; i++) {
        DWORD n = 128;
        if (RegEnumKeyExW(k, i, name, &n, NULL, NULL, NULL, NULL)) break;
        HKEY sk = svc_key(name, KEY_READ);
        if (!sk) continue;
        DWORD type = reg_dw(sk, L"Type", 0);
        RegCloseKey(sk);
        if (type & 0x30) find(name, 1);                 /* Win32 services (not driver entries) */
    }
    RegCloseKey(k);
}

/* ---- replies -------------------------------------------------------------------------------- */
static BYTE out[MSG_MAX];
static DWORD outn;
static scm_rep *rep_begin(void) { memset(out, 0, sizeof(scm_rep)); outn = sizeof(scm_rep); return (scm_rep *)out; }
static void rep_str(const wchar_t *s)
{
    size_t n = (wcslen(s) + 1) * 2;
    if (outn + n > MSG_MAX) { s = L""; n = 2; }
    memcpy(out + outn, s, n);
    outn += (DWORD)n;
}
static void rep_raw(const void *p, DWORD n) { if (outn + n <= MSG_MAX) { memcpy(out + outn, p, n); outn += n; } }
static void reply_err(unsigned long long id, DWORD err) { scm_rep r = { err, 0, 0, 0 }; LpcReply(port, id, &r, sizeof r); }
static void reply_status(unsigned long long id, DWORD err, svc *s)
{
    scm_rep *r = rep_begin();
    r->err = err;
    rep_raw(&s->st, sizeof s->st);
    rep_raw(&s->pid, 4);
    DWORD flags = 0;
    rep_raw(&flags, 4);
    LpcReply(port, id, out, outn);
}

/* ---- access --------------------------------------------------------------------------------- */
static DWORD check(const lpc_msg *m, PSECURITY_DESCRIPTOR sd, GENERIC_MAPPING *map, DWORD desired, DWORD *granted)
{
    if (m->pid == 0) { *granted = map->GenericAll; return 0; }           /* the kernel */
    if (!desired) desired = MAXIMUM_ALLOWED;
    MapGenericMask(&desired, map);
    if (LpcImpersonate(port, m->conn)) return ERROR_ACCESS_DENIED;
    HANDLE tok;
    DWORD err = ERROR_ACCESS_DENIED;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok)) {
        PRIVILEGE_SET ps;
        DWORD pl = sizeof ps, g = 0;
        BOOL st = FALSE;
        if (AccessCheck(sd, tok, desired, map, &ps, &pl, &g, &st) && st) { *granted = g; err = 0; }
        CloseHandle(tok);
    }
    RevertToSelf();
    return err;
}
static DWORD new_handle(int kind, unsigned long long conn, svc *s, DWORD access)
{
    for (int i = 1; i < MAXH; i++) if (!hnds[i].kind) { hnds[i].kind = kind; hnds[i].conn = conn; hnds[i].s = s; hnds[i].access = access; return (DWORD)i; }
    return 0;
}
static struct hnd *get_handle(const lpc_msg *m, DWORD h, int kind, DWORD need, DWORD *err)
{
    if (h == 0 || h >= MAXH || hnds[h].kind != kind || hnds[h].conn != m->conn) { *err = ERROR_INVALID_HANDLE; return NULL; }
    if ((hnds[h].access & need) != need) { *err = ERROR_ACCESS_DENIED; return NULL; }
    if (kind == 2 && !hnds[h].s->used) { *err = ERROR_SERVICE_MARKED_FOR_DELETE; return NULL; }
    *err = 0;
    return &hnds[h];
}

/* ---- starting and stopping ------------------------------------------------------------------- */
static void set_stopped(svc *s, DWORD code)
{
    s->st.dwCurrentState = SERVICE_STOPPED;
    s->st.dwControlsAccepted = 0;
    s->st.dwWin32ExitCode = code;
    s->st.dwCheckPoint = s->st.dwWaitHint = 0;
    s->pid = 0;
    s->connected = 0;
    s->nctl = 0;
}
/* The service's port name "\RPC Control\<service>" belongs to the account the service runs as: the
 * kernel (src/lpc.c) lets only that account (or SYSTEM) create it, so nobody can answer in its place. */
static void reserve_port(const wchar_t *name, const wchar_t *acct, int on)
{
    static const wchar_t *const key = L"SYSTEM\\CurrentControlSet\\Control\\Portals\\PortOwners";
    wchar_t val[160];
    HKEY k;
    if (wcslen(name) > 120) return;
    wcscpy(val, L"\\RPC Control\\"); wcscat(val, name);
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)) return;
    if (on) {
        const wchar_t *sid = acct && acct[0] && _wcsicmp(acct, L"LocalSystem") && _wcsicmp(acct, L".\\LocalSystem") ? L"S-1-5-19" : L"S-1-5-18";   /* LocalService is the only other account */
        RegSetValueExW(k, val, 0, REG_SZ, (const BYTE *)sid, (DWORD)(wcslen(sid) + 1) * 2);
    } else RegDeleteValueW(k, val);
    RegCloseKey(k);
}
static void delete_now(svc *s)
{
    reserve_port(s->name, NULL, 0);
    wchar_t path[200];
    key_path(path, s->name);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, path);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, path);
    logf_("service %ls deleted", s->name);
    s->used = 0;
}
static DWORD start_service(svc *s, int depth);
static void fail_start(svc *s, DWORD err)
{
    if (s->start_waiting) { reply_err(s->start_id, err); s->start_waiting = 0; }
    s->want_start = 0;
    for (int i = 0; i < MAXSVC; i++) {                  /* services waiting for this one fail too */
        svc *d = &svcs[i];
        if (!d->used || !d->want_start || d == s) continue;
        wchar_t deps[512];
        HKEY k = svc_key(d->name, KEY_READ);
        if (!k) continue;
        reg_str(k, L"DependOnService", deps, 512);
        RegCloseKey(k);
        for (wchar_t *p = deps; *p; p += wcslen(p) + 1)
            if (!_wcsicmp(p, s->name)) { logf_("service %ls: dependency %ls failed", d->name, s->name); fail_start(d, ERROR_SERVICE_DEPENDENCY_FAIL); break; }
    }
}
static DWORD launch(svc *s)
{
    wchar_t path[600], exp[600], acct[128];
    HKEY k = svc_key(s->name, KEY_READ);
    if (!k) return ERROR_SERVICE_DOES_NOT_EXIST;
    reg_str(k, L"ImagePath", path, 600);
    reg_str(k, L"ObjectName", acct, 128);
    RegCloseKey(k);
    if (!path[0]) return ERROR_PATH_NOT_FOUND;
    ExpandEnvironmentStringsW(path, exp, 600);
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    BOOL ok;
    const wchar_t *who = L"LocalSystem";
    if (acct[0] && _wcsicmp(acct, L"LocalSystem") && _wcsicmp(acct, L".\\LocalSystem")) {
        HANDLE tok;
        const wchar_t *u = wcsrchr(acct, '\\') ? wcsrchr(acct, '\\') + 1 : acct;
        if (!LogonUserW(u, L"NT AUTHORITY", NULL, LOGON32_LOGON_SERVICE, LOGON32_PROVIDER_DEFAULT, &tok)) {
            logf_("service %ls: cannot log on as %ls (error %lu)", s->name, acct, GetLastError());
            return ERROR_SERVICE_LOGON_FAILED;
        }
        ok = CreateProcessAsUserW(tok, NULL, exp, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
        CloseHandle(tok);
        who = acct;
    } else ok = CreateProcessW(NULL, exp, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    if (!ok) {
        DWORD e = GetLastError();
        logf_("service %ls: cannot start %ls (error %lu)", s->name, exp, e);
        event(EVENTLOG_ERROR_TYPE, 7000, "The %ls service failed to start: error %lu.", s->name, e);
        return e ? e : ERROR_FILE_NOT_FOUND;
    }
    CloseHandle(pi.hThread);
    s->proc = pi.hProcess;
    s->pid = pi.dwProcessId;
    s->connected = 0; s->stopping = 0; s->nctl = 0; s->have_poll = 0;
    s->st.dwCurrentState = SERVICE_START_PENDING;
    s->st.dwWin32ExitCode = 0; s->st.dwServiceSpecificExitCode = 0;
    s->st.dwCheckPoint = 0; s->st.dwWaitHint = 2000;
    s->start_deadline = GetTickCount() + 30000;
    s->want_start = 0;
    logf_("starting %ls (process %lu, %ls)", s->name, s->pid, who);
    return 0;
}
/* 0 = launched, ERROR_IO_PENDING = waits for dependencies, else an error */
static DWORD start_service(svc *s, int depth)
{
    wchar_t deps[512];
    if (s->st.dwCurrentState != SERVICE_STOPPED) return ERROR_SERVICE_ALREADY_RUNNING;
    if (s->delete_pending) return ERROR_SERVICE_MARKED_FOR_DELETE;
    if (depth > 16) return ERROR_CIRCULAR_DEPENDENCY;
    HKEY k = svc_key(s->name, KEY_READ);
    if (!k) return ERROR_SERVICE_DOES_NOT_EXIST;
    DWORD start = reg_dw(k, L"Start", SERVICE_DEMAND_START);
    reg_str(k, L"DependOnService", deps, 512);
    RegCloseKey(k);
    if (start == SERVICE_DISABLED) return ERROR_SERVICE_DISABLED;
    int waiting = 0;
    s->restart_pending = 0;
    for (wchar_t *p = deps; *p; p += wcslen(p) + 1) {
        svc *d = find(p, 1);
        if (!d) { logf_("service %ls: dependency %ls does not exist", s->name, p); return ERROR_SERVICE_DEPENDENCY_DELETED; }
        if (d->st.dwCurrentState == SERVICE_RUNNING) continue;
        if (d->st.dwCurrentState == SERVICE_STOPPED && !d->want_start) {
            s->want_start = 1;                          /* (also stops cycles) */
            DWORD e = start_service(d, depth + 1);
            if (e && e != ERROR_IO_PENDING) { s->want_start = 0; return e == ERROR_CIRCULAR_DEPENDENCY ? e : ERROR_SERVICE_DEPENDENCY_FAIL; }
        }
        waiting = 1;
    }
    if (waiting) { s->want_start = 1; logf_("%ls waits for its dependencies", s->name); return ERROR_IO_PENDING; }
    return launch(s);
}
static void became_running(svc *s)
{
    logf_("service %ls is running (process %lu)", s->name, s->pid);
    event(EVENTLOG_INFORMATION_TYPE, 7036, "The %ls service entered the running state.", s->name);
    for (int i = 0; i < MAXSVC; i++) {
        svc *d = &svcs[i];
        if (!d->used || !d->want_start) continue;
        d->want_start = 0;
        DWORD e = start_service(d, 0);
        if (e && e != ERROR_IO_PENDING) fail_start(d, e);
    }
}
static void send_control(svc *s, DWORD code)
{
    if (s->have_poll) { scm_rep r = { 0, 0, code, 0 }; LpcReply(port, s->poll_id, &r, sizeof r); s->have_poll = 0; }
    else if (s->nctl < 8) s->ctlq[s->nctl++] = code;
}
static void process_ended(svc *s)
{
    DWORD code = 0;
    GetExitCodeProcess(s->proc, &code);
    CloseHandle(s->proc);
    s->proc = NULL;
    s->have_poll = 0;
    int was = (int)s->st.dwCurrentState;
    int clean = was == SERVICE_STOPPED || s->stopping;
    if (s->ctl_waiting) { DWORD st = s->st.dwCurrentState; if (clean) s->st.dwCurrentState = SERVICE_STOPPED; reply_status(s->ctl_id, 0, s); s->st.dwCurrentState = st; s->ctl_waiting = 0; }
    if (clean) {
        if (was != SERVICE_STOPPED) set_stopped(s, 0);
        s->pid = 0; s->connected = 0;
        logf_("service %ls stopped (process ended with code %lu)", s->name, code);
        s->fails = 0;
    } else {
        set_stopped(s, ERROR_PROCESS_ABORTED);
        s->fails++;
        s->last_fail = GetTickCount();
        logf_("service %ls terminated unexpectedly (exit code %lu, failure %d)", s->name, code, s->fails);
        event(EVENTLOG_ERROR_TYPE, 7031, "The %ls service terminated unexpectedly (exit code %lu). It has done this %d time(s).", s->name, code, s->fails);
        fail_start(s, ERROR_SERVICE_REQUEST_TIMEOUT);
        /* FailureActions: reset period, 2 unused, count, 1 unused, then (type, delay ms) pairs */
        DWORD fa[5 + 2 * 16], n = sizeof fa, t;
        HKEY k = svc_key(s->name, KEY_READ);
        if (k && !RegQueryValueExW(k, L"FailureActions", NULL, &t, (BYTE *)fa, &n) && n >= 20 && fa[3]) {
            DWORD cnt = fa[3] > 16 ? 16 : fa[3], i = (DWORD)s->fails - 1;
            if (i >= cnt) i = cnt - 1;
            if (n >= 20 + 8 * (i + 1) && fa[5 + 2 * i] == SC_ACTION_RESTART) {
                s->restart_pending = 1;
                s->restart_at = GetTickCount() + fa[6 + 2 * i];
                logf_("service %ls: restart in %lu ms (failure action)", s->name, fa[6 + 2 * i]);
            }
        }
        if (k) RegCloseKey(k);
    }
    s->stopping = 0;
    if (s->delete_pending) delete_now(s);
}

/* ---- requests ----------------------------------------------------------------------------- */
static const wchar_t *next_str(const BYTE **p, const BYTE *end)
{
    const wchar_t *s = (const wchar_t *)*p;
    const BYTE *q = *p;
    while (q + 1 < end && (q[0] || q[1])) q += 2;
    if (q + 2 > end) { *p = end; return L""; }
    *p = q + 2;
    return s;
}
static int is_null(const wchar_t *s) { return s[0] == SCM_NULL_STR && !s[1]; }
static void set_multi(HKEY k, const wchar_t *deps)             /* names separated by 1 -> REG_MULTI_SZ */
{
    wchar_t m[512];
    DWORD n = 0;
    for (const wchar_t *p = deps; *p && n < 500; p++) m[n++] = *p == 1 || *p == '/' ? 0 : *p;
    m[n++] = 0; m[n++] = 0;
    RegSetValueExW(k, L"DependOnService", 0, REG_MULTI_SZ, (BYTE *)m, n * 2);
}
static void sz(HKEY k, const wchar_t *name, const wchar_t *v, DWORD type) { RegSetValueExW(k, name, 0, type, (const BYTE *)v, (DWORD)(wcslen(v) + 1) * 2); }

static void handle_request(const lpc_msg *m, const BYTE *data)
{
    if (m->len < sizeof(scm_hdr)) { reply_err(m->id, ERROR_INVALID_PARAMETER); return; }
    const scm_hdr *h = (const scm_hdr *)data;
    const BYTE *p = data + sizeof *h, *end = data + m->len;
    DWORD err = 0, granted = 0;
    struct hnd *hd;
    svc *s;
    switch (h->op) {
    case SCM_OPEN_SCM: {
        err = check(m, scm_sd, &scm_map, h->a, &granted);
        scm_rep *r = rep_begin();
        if (!err && !(r->h = new_handle(1, m->conn, NULL, granted))) err = ERROR_NOT_ENOUGH_MEMORY;
        r->err = err;
        LpcReply(port, m->id, out, outn);
        return;
    }
    case SCM_OPEN_SERVICE: {
        const wchar_t *name = next_str(&p, end);
        if (!(hd = get_handle(m, h->h, 1, SC_MANAGER_CONNECT, &err))) break;
        if (!(s = find(name, 1)) || s->delete_pending) { err = ERROR_SERVICE_DOES_NOT_EXIST; break; }
        if ((err = check(m, svc_sd, &svc_map, h->a, &granted))) break;
        scm_rep *r = rep_begin();
        if (!(r->h = new_handle(2, m->conn, s, granted))) r->err = ERROR_NOT_ENOUGH_MEMORY;
        LpcReply(port, m->id, out, outn);
        return;
    }
    case SCM_CREATE: {
        const wchar_t *name = next_str(&p, end), *display = next_str(&p, end), *path = next_str(&p, end),
                      *acct = next_str(&p, end), *deps = next_str(&p, end);
        if (!(hd = get_handle(m, h->h, 1, SC_MANAGER_CREATE_SERVICE, &err))) break;
        if (!name[0] || wcslen(name) > 60 || wcschr(name, '\\') || wcschr(name, '/') || is_null(path) || !path[0]) { err = ERROR_INVALID_NAME; break; }
        if (!(h->b & 0x30) || (h->c != SERVICE_AUTO_START && h->c != SERVICE_DEMAND_START && h->c != SERVICE_DISABLED)) { err = ERROR_INVALID_PARAMETER; break; }
        if (find(name, 1)) { err = ERROR_SERVICE_EXISTS; break; }
        wchar_t key[200];
        HKEY k;
        key_path(key, name);
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)) { err = ERROR_ACCESS_DENIED; break; }
        DWORD type = h->b, start = h->c, ec = h->d;
        RegSetValueExW(k, L"Type", 0, REG_DWORD, (BYTE *)&type, 4);
        RegSetValueExW(k, L"Start", 0, REG_DWORD, (BYTE *)&start, 4);
        RegSetValueExW(k, L"ErrorControl", 0, REG_DWORD, (BYTE *)&ec, 4);
        sz(k, L"ImagePath", path, REG_EXPAND_SZ);
        sz(k, L"DisplayName", is_null(display) || !display[0] ? name : display, REG_SZ);
        sz(k, L"ObjectName", is_null(acct) || !acct[0] ? L"LocalSystem" : acct, REG_SZ);
        if (!is_null(deps) && deps[0]) set_multi(k, deps);
        RegCloseKey(k);
        reserve_port(name, is_null(acct) ? NULL : acct, 1);
        if (!(s = find(name, 1))) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
        logf_("service %ls created (%ls, start %lu)", name, path, start);
        granted = h->a ? h->a : SERVICE_ALL_ACCESS;
        MapGenericMask(&granted, &svc_map);
        if (granted & MAXIMUM_ALLOWED) granted = SERVICE_ALL_ACCESS;
        scm_rep *r = rep_begin();
        if (!(r->h = new_handle(2, m->conn, s, granted))) r->err = ERROR_NOT_ENOUGH_MEMORY;
        LpcReply(port, m->id, out, outn);
        return;
    }
    case SCM_CLOSE:
        if (h->h && h->h < MAXH && hnds[h->h].conn == m->conn) hnds[h->h].kind = 0;
        break;
    case SCM_START: {
        const wchar_t *args = next_str(&p, end);
        if (!(hd = get_handle(m, h->h, 2, SERVICE_START, &err))) break;
        s = hd->s;
        if (s->start_waiting || s->want_start) { err = ERROR_SERVICE_ALREADY_RUNNING; break; }
        wcsncpy(s->args, args, 511);
        s->fails = 0;
        err = start_service(s, 0);
        if (err && err != ERROR_IO_PENDING) break;
        s->start_waiting = 1; s->start_id = m->id;       /* answered when the program's dispatcher has connected */
        if (err == ERROR_IO_PENDING) s->start_deadline = GetTickCount() + 60000;
        return;
    }
    case SCM_CONTROL: {
        DWORD code = h->a;
        DWORD need = code == SERVICE_CONTROL_STOP ? SERVICE_STOP : code == SERVICE_CONTROL_INTERROGATE ? SERVICE_INTERROGATE :
                     (code == SERVICE_CONTROL_PAUSE || code == SERVICE_CONTROL_CONTINUE) ? SERVICE_PAUSE_CONTINUE : SERVICE_USER_DEFINED_CONTROL;
        if (!(hd = get_handle(m, h->h, 2, need, &err))) break;
        s = hd->s;
        DWORD st = s->st.dwCurrentState, acc = s->st.dwControlsAccepted;
        if (st == SERVICE_STOPPED) err = ERROR_SERVICE_NOT_ACTIVE;
        else if (!s->connected || st == SERVICE_START_PENDING || st == SERVICE_STOP_PENDING) err = ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
        else if (code == SERVICE_CONTROL_STOP && !(acc & SERVICE_ACCEPT_STOP)) err = ERROR_INVALID_SERVICE_CONTROL;
        else if ((code == SERVICE_CONTROL_PAUSE || code == SERVICE_CONTROL_CONTINUE) && !(acc & SERVICE_ACCEPT_PAUSE_CONTINUE)) err = ERROR_INVALID_SERVICE_CONTROL;
        else if (s->ctl_waiting) err = ERROR_SERVICE_REQUEST_TIMEOUT;
        if (err) { reply_status(m->id, err, s); return; }
        if (code == SERVICE_CONTROL_STOP) s->stopping = 1;
        s->ctl_waiting = 1; s->ctl_id = m->id; s->ctl_deadline = GetTickCount() + 10000;
        send_control(s, code);
        return;
    }
    case SCM_QUERY_STATUS:
        if (!(hd = get_handle(m, h->h, 2, SERVICE_QUERY_STATUS, &err))) break;
        reply_status(m->id, 0, hd->s);
        return;
    case SCM_DELETE:
        if (!(hd = get_handle(m, h->h, 2, DELETE, &err))) break;
        s = hd->s;
        if (s->delete_pending) { err = ERROR_SERVICE_MARKED_FOR_DELETE; break; }
        if (s->st.dwCurrentState != SERVICE_STOPPED || s->proc) { s->delete_pending = 1; logf_("service %ls marked for deletion", s->name); }
        else delete_now(s);
        break;
    case SCM_CHANGE_CONFIG: {
        const wchar_t *path = next_str(&p, end), *acct = next_str(&p, end), *deps = next_str(&p, end), *display = next_str(&p, end);
        if (!(hd = get_handle(m, h->h, 2, SERVICE_CHANGE_CONFIG, &err))) break;
        HKEY k = svc_key(hd->s->name, KEY_ALL_ACCESS);
        if (!k) { err = ERROR_SERVICE_DOES_NOT_EXIST; break; }
        DWORD type = h->b, start = h->c, ec = h->d;
        if (type != SERVICE_NO_CHANGE) { RegSetValueExW(k, L"Type", 0, REG_DWORD, (BYTE *)&type, 4); hd->s->st.dwServiceType = type; }
        if (start != SERVICE_NO_CHANGE) RegSetValueExW(k, L"Start", 0, REG_DWORD, (BYTE *)&start, 4);
        if (ec != SERVICE_NO_CHANGE) RegSetValueExW(k, L"ErrorControl", 0, REG_DWORD, (BYTE *)&ec, 4);
        if (!is_null(path)) sz(k, L"ImagePath", path, REG_EXPAND_SZ);
        if (!is_null(acct)) { sz(k, L"ObjectName", acct, REG_SZ); reserve_port(hd->s->name, acct, 1); }
        if (!is_null(deps)) set_multi(k, deps);
        if (!is_null(display)) sz(k, L"DisplayName", display, REG_SZ);
        RegCloseKey(k);
        break;
    }
    case SCM_QUERY_CONFIG: {
        wchar_t path[600], acct[128], deps[512], disp[128];
        if (!(hd = get_handle(m, h->h, 2, SERVICE_QUERY_CONFIG, &err))) break;
        HKEY k = svc_key(hd->s->name, KEY_READ);
        if (!k) { err = ERROR_SERVICE_DOES_NOT_EXIST; break; }
        scm_rep *r = rep_begin();
        r->a = reg_dw(k, L"Type", 0x10); r->b = reg_dw(k, L"Start", 3); r->h = reg_dw(k, L"ErrorControl", 1);
        reg_str(k, L"ImagePath", path, 600); reg_str(k, L"ObjectName", acct, 128);
        reg_str(k, L"DependOnService", deps, 512); reg_str(k, L"DisplayName", disp, 128);
        RegCloseKey(k);
        for (wchar_t *q = deps; q[0] || q[1]; q++) if (!*q) *q = 1;
        rep_str(path); rep_str(acct); rep_str(deps); rep_str(disp);
        LpcReply(port, m->id, out, outn);
        return;
    }
    case SCM_ENUM: {
        if (!(hd = get_handle(m, h->h, 1, SC_MANAGER_ENUMERATE_SERVICE, &err))) break;
        load_all();
        scm_rep *r = rep_begin();
        for (int i = 0; i < MAXSVC; i++) {
            s = &svcs[i];
            if (!s->used || !(s->st.dwServiceType & h->a)) continue;
            int active = s->st.dwCurrentState != SERVICE_STOPPED;
            if (!((h->b & SERVICE_ACTIVE) && active) && !((h->b & SERVICE_INACTIVE) && !active)) continue;
            wchar_t disp[128];
            HKEY k = svc_key(s->name, KEY_READ);
            disp[0] = 0;
            if (k) { reg_str(k, L"DisplayName", disp, 128); RegCloseKey(k); }
            if (outn + 400 > MSG_MAX) break;
            rep_str(s->name); rep_str(disp[0] ? disp : s->name);
            rep_raw(&s->st, sizeof s->st); rep_raw(&s->pid, 4);
            DWORD z = 0; rep_raw(&z, 4);
            r->a++;
        }
        LpcReply(port, m->id, out, outn);
        return;
    }
    case SCM_SET_FAILURE: {
        if (!(hd = get_handle(m, h->h, 2, SERVICE_CHANGE_CONFIG, &err))) break;
        DWORD n = h->b > 16 ? 16 : h->b, fa[5 + 32] = { h->a, 0, 0, n, 0 };
        if ((DWORD)(end - p) < n * 8) { err = ERROR_INVALID_PARAMETER; break; }
        memcpy(fa + 5, p, n * 8);
        HKEY k = svc_key(hd->s->name, KEY_ALL_ACCESS);
        if (!k) { err = ERROR_SERVICE_DOES_NOT_EXIST; break; }
        RegSetValueExW(k, L"FailureActions", 0, REG_BINARY, (BYTE *)fa, 20 + n * 8);
        RegCloseKey(k);
        break;
    }
    case SCM_GET_FAILURE: {
        if (!(hd = get_handle(m, h->h, 2, SERVICE_QUERY_CONFIG, &err))) break;
        DWORD fa[5 + 32] = { 0 }, n = sizeof fa, t;
        HKEY k = svc_key(hd->s->name, KEY_READ);
        if (k) { RegQueryValueExW(k, L"FailureActions", NULL, &t, (BYTE *)fa, &n); RegCloseKey(k); }
        scm_rep *r = rep_begin();
        r->a = fa[0]; r->b = fa[3] > 16 ? 16 : fa[3];
        rep_raw(fa + 5, r->b * 8);
        LpcReply(port, m->id, out, outn);
        return;
    }
    /* ---- from service programs: only the process we started for that service ---- */
    case SVC_CONNECT: {
        s = NULL;
        for (int i = 0; i < MAXSVC; i++) if (svcs[i].used && svcs[i].pid && svcs[i].pid == m->pid) s = &svcs[i];
        if (!s) { err = ERROR_FAILED_SERVICE_CONTROLLER_CONNECT; break; }
        s->connected = 1;
        rep_begin();
        rep_str(s->name); rep_str(s->args);
        LpcReply(port, m->id, out, outn);
        if (s->start_waiting) { reply_err(s->start_id, 0); s->start_waiting = 0; }
        return;
    }
    case SVC_WAIT_CONTROL: case SVC_SET_STATUS: case SVC_CONTROL_DONE: {
        const wchar_t *name = next_str(&p, end);
        s = find(name, 0);
        if (!s || !s->pid || s->pid != m->pid) { err = ERROR_ACCESS_DENIED; break; }
        if (h->op == SVC_WAIT_CONTROL) {
            if (s->st.dwCurrentState == SERVICE_STOPPED && s->connected == 2) { scm_rep r = { 0, 0, 0xFFFFFFFF, 0 }; LpcReply(port, m->id, &r, sizeof r); return; }
            if (s->nctl) {
                scm_rep r = { 0, 0, s->ctlq[0], 0 };
                memmove(s->ctlq, s->ctlq + 1, (size_t)--s->nctl * 4);
                LpcReply(port, m->id, &r, sizeof r);
                return;
            }
            s->poll_id = m->id; s->have_poll = 1;
            return;
        }
        if (h->op == SVC_CONTROL_DONE) {
            if (s->ctl_waiting) { reply_status(s->ctl_id, 0, s); s->ctl_waiting = 0; }
            break;
        }
        if ((DWORD)(end - p) < sizeof(SERVICE_STATUS)) { err = ERROR_INVALID_DATA; break; }
        SERVICE_STATUS ns;
        memcpy(&ns, p, sizeof ns);
        DWORD old = s->st.dwCurrentState;
        ns.dwServiceType = s->st.dwServiceType;
        s->st = ns;
        if (ns.dwCurrentState == SERVICE_RUNNING && old != SERVICE_RUNNING && old != SERVICE_PAUSED && old != SERVICE_CONTINUE_PENDING && old != SERVICE_PAUSE_PENDING) became_running(s);
        if (ns.dwCurrentState == SERVICE_STOPPED) {
            DWORD pid = s->pid;
            logf_("service %ls reported STOPPED (exit code %lu)", s->name, ns.dwWin32ExitCode);
            event(EVENTLOG_INFORMATION_TYPE, 7036, "The %ls service entered the stopped state.", s->name);
            s->stopping = 1;                                 /* the program may end now */
            s->connected = 2;
            s->pid = pid;                                    /* (kept until the process is gone) */
            if (s->have_poll) { scm_rep r = { 0, 0, 0xFFFFFFFF, 0 }; LpcReply(port, s->poll_id, &r, sizeof r); s->have_poll = 0; }
        }
        break;
    }
    default: err = ERROR_INVALID_FUNCTION; break;
    }
    reply_err(m->id, err);
}

int wmain(void)
{
    HMODULE adv = GetModuleHandleW(L"advapi32.dll");
    LpcCreate = (void *)GetProcAddress(adv, "PortalsLpcCreate");
    LpcReceive = (void *)GetProcAddress(adv, "PortalsLpcReceive");
    LpcReply = (void *)GetProcAddress(adv, "PortalsLpcReply");
    LpcImpersonate = (void *)GetProcAddress(adv, "PortalsLpcImpersonate");
    if (!LpcCreate || !LpcReceive || !LpcReply || !LpcImpersonate) { printf("services: this program needs Portals\n"); return 1; }
    DWORD e = LpcCreate(SCM_PORT, &port);
    if (e) { logf_("cannot create the port (error %lu): is another services.exe running?", e); return 1; }
    /* who may do what: everyone connects, lists and asks; administrators and SYSTEM do the rest */
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:(A;;0x20015;;;AU)(A;;0x20015;;;SU)(A;;KA;;;SY)(A;;KA;;;BA)", SDDL_REVISION_1, &scm_sd, NULL);
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:(A;;0x2008D;;;AU)(A;;0x2008D;;;SU)(A;;0xF01FF;;;SY)(A;;0xF01FF;;;BA)", SDDL_REVISION_1, &svc_sd, NULL);
    evlog = RegisterEventSourceW(NULL, L"Service Control Manager");
    load_all();
    int nauto = 0;
    for (int i = 0; i < MAXSVC; i++) {                       /* auto-start services, dependencies first */
        svc *s = &svcs[i];
        if (!s->used || s->st.dwCurrentState != SERVICE_STOPPED || s->want_start) continue;
        HKEY k = svc_key(s->name, KEY_READ);
        DWORD start = k ? reg_dw(k, L"Start", 3) : 3;
        if (k) RegCloseKey(k);
        if (start != SERVICE_AUTO_START) continue;
        nauto++;
        DWORD r = start_service(s, 0);
        if (r && r != ERROR_IO_PENDING) { logf_("auto-start of %ls failed: error %lu", s->name, r); event(EVENTLOG_ERROR_TYPE, 7000, "The %ls service failed to start: error %lu.", s->name, r); }
    }
    logf_("service control manager ready (%d auto-start service(s))", nauto);

    static BYTE buf[MSG_MAX];
    for (;;) {
        HANDLE hs[MAXIMUM_WAIT_OBJECTS];
        svc *who[MAXIMUM_WAIT_OBJECTS];
        DWORD n = 0, now = GetTickCount(), wait = 1000;
        hs[n++] = port;
        for (int i = 0; i < MAXSVC && n < MAXIMUM_WAIT_OBJECTS; i++) if (svcs[i].used && svcs[i].proc) { who[n] = &svcs[i]; hs[n++] = svcs[i].proc; }
        for (int i = 0; i < MAXSVC; i++) {                   /* timers */
            svc *s = &svcs[i];
            if (!s->used) continue;
            if (s->restart_pending) {
                if ((int)(s->restart_at - now) <= 0) {
                    s->restart_pending = 0;
                    logf_("restarting %ls after a failure", s->name);
                    DWORD r = start_service(s, 0);
                    if (r && r != ERROR_IO_PENDING) logf_("restart of %ls failed: error %lu", s->name, r);
                } else if (s->restart_at - now < wait) wait = s->restart_at - now;
            }
            if (s->ctl_waiting && (int)(s->ctl_deadline - now) <= 0) { reply_status(s->ctl_id, ERROR_SERVICE_REQUEST_TIMEOUT, s); s->ctl_waiting = 0; }
            if (s->start_waiting && (int)(s->start_deadline - now) <= 0) {
                logf_("service %ls did not connect in time", s->name);
                fail_start(s, ERROR_SERVICE_REQUEST_TIMEOUT);
            }
            if ((s->ctl_waiting || s->start_waiting) && wait > 200) wait = 200;
        }
        DWORD w = WaitForMultipleObjects(n, hs, FALSE, wait);
        if (w == WAIT_TIMEOUT) continue;
        if (w > WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + n) { process_ended(who[w - WAIT_OBJECT_0]); continue; }
        if (w != WAIT_OBJECT_0) { Sleep(50); continue; }
        lpc_msg m;
        while (LpcReceive(port, &m, buf, sizeof buf, 0) == 0) {
            if (m.type == LPC_CLOSED) { for (int i = 1; i < MAXH; i++) if (hnds[i].kind && hnds[i].conn == m.conn) hnds[i].kind = 0; }
            else if (m.type == LPC_REQUEST) handle_request(&m, buf);
        }
    }
}
