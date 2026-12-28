/*
 * svcapi.c - advapi32's service functions. The service control manager is a
 * process of its own (services.exe, win32/services/apps/services.c); these
 * functions pack each call into a message for its port (src/svc_abi.h).
 *
 *   clients   OpenSCManager, CreateService, OpenService, StartService,
 *             ControlService, QueryServiceStatus(Ex), DeleteService,
 *             ChangeServiceConfig(2), QueryServiceConfig(2),
 *             EnumServicesStatus(Ex), CloseServiceHandle
 *   services  StartServiceCtrlDispatcher, RegisterServiceCtrlHandler(Ex),
 *             SetServiceStatus (one service per process)
 *   Portals   PortalsLpc*: the message ports themselves, for services.exe and
 *             other programs of ours (exported from advapi32.dll; found with
 *             GetProcAddress).
 */
#include "user.h"
#include "../se_abi.h"
#include "../svc_abi.h"

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0

USER_SYSCALL(lpc_create, 0x1B40);
USER_SYSCALL(lpc_connect, 0x1B41);
USER_SYSCALL(lpc_call, 0x1B42);
USER_SYSCALL(lpc_send, 0x1B43);
USER_SYSCALL(lpc_result, 0x1B44);
USER_SYSCALL(lpc_receive, 0x1B45);
USER_SYSCALL(lpc_reply, 0x1B46);
USER_SYSCALL(lpc_impersonate, 0x1B47);

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }

/* ---- the ports, for programs ---------------------------------------------------------------- */
USER_SYSCALL(lpc_peer_sys, 0x1B48);
static DWORD WINAPI PortalsLpcCreate(const char *name, HANDLE *port) { return (DWORD)OUT_HANDLE(port, KCALL(lpc_create, U(name), U(&wide_), U(0))); }
static DWORD WINAPI PortalsLpcConnect(const char *name, HANDLE *conn) { return (DWORD)OUT_HANDLE(conn, KCALL(lpc_connect, U(name), U(&wide_), U(0))); }
/* sddl: who may connect ("D:(A;;GA;;;WD)": everyone; NULL: the owner, SYSTEM, administrators). 5 for a
 * well-known name (\PORTALS\..., \RPC Control\...) when the caller is not SYSTEM or an elevated administrator. */
static DWORD WINAPI PortalsLpcCreateEx(const char *name, const char *sddl, HANDLE *port) { return (DWORD)OUT_HANDLE(port, KCALL(lpc_create, U(name), U(&wide_), U(sddl))); }
/* server_sid: the account the server must run as (a SID), or NULL */
static DWORD WINAPI PortalsLpcConnectEx(const char *name, const void *server_sid, HANDLE *conn) { return (DWORD)OUT_HANDLE(conn, KCALL(lpc_connect, U(name), U(&wide_), U(server_sid))); }
/* who is on the other side: (connection, 0, out) the server; (port, connection id from lpc_msg.conn, out) that client */
static DWORD WINAPI PortalsLpcPeer(HANDLE h, u64 conn, lpc_peer *out) { return (DWORD)KCALL(lpc_peer_sys, U(h), U(conn), U(out)); }
static DWORD WINAPI PortalsLpcCall(HANDLE c, const void *req, DWORD len, void *reply, DWORD max, DWORD *rlen) { return (DWORD)KCALL(lpc_call, U(c), U(req), U(len), U(reply), U(max), U(rlen)); }
static DWORD WINAPI PortalsLpcSend(HANDLE c, const void *req, DWORD len, HANDLE ev, u64 *id) { return (DWORD)KCALL(lpc_send, U(c), U(req), U(len), U(ev), U(id)); }
static DWORD WINAPI PortalsLpcResult(HANDLE c, u64 id, void *reply, DWORD max, DWORD *rlen) { return (DWORD)KCALL(lpc_result, U(c), U(id), U(reply), U(max), U(rlen)); }
static DWORD WINAPI PortalsLpcReceive(HANDLE p, lpc_msg *hdr, void *buf, DWORD max, DWORD timeout) { return (DWORD)KCALL(lpc_receive, U(p), U(hdr), U(buf), U(max), U(timeout)); }
static DWORD WINAPI PortalsLpcReply(HANDLE p, u64 id, const void *data, DWORD len) { return (DWORD)KCALL(lpc_reply, U(p), U(id), U(data), U(len)); }
static DWORD WINAPI PortalsLpcImpersonate(HANDLE p, u64 conn) { return (DWORD)KCALL(lpc_impersonate, U(p), U(conn)); }

/* ---- messages --------------------------------------------------------------------------------- */
#define MSG_MAX 16384
typedef struct { u8 *b; u32 n; } mbuf;
static HANDLE scm_conn;
static ulock_t conn_lock;

static int m_begin(mbuf *m, u32 op, u32 h, u32 a, u32 b, u32 c, u32 d)
{
    m->b = proc_alloc(MSG_MAX);
    if (!m->b) return 0;
    scm_hdr *hd = (scm_hdr *)m->b;
    hd->op = op; hd->h = h; hd->a = a; hd->b = b; hd->c = c; hd->d = d;
    m->n = sizeof *hd;
    return 1;
}
static void m_str(mbuf *m, const wchar *s)
{
    wchar nul[2] = { SCM_NULL_STR, 0 };
    if (!s) s = nul;
    size_t l = wcslen(s);
    if (m->n + (l + 1) * 2 > MSG_MAX - 64) l = 0;
    memcpy(m->b + m->n, s, l * 2);
    m->n += (u32)l * 2;
    m->b[m->n++] = 0; m->b[m->n++] = 0;
}
static void m_multi(mbuf *m, const wchar *ms)              /* a double-NUL list -> names separated by 1 */
{
    wchar tmp[1024];
    u32 k = 0;
    if (!ms) { m_str(m, NULL); return; }
    for (const wchar *p = ms; *p && k < 1000; p += wcslen(p) + 1) {
        if (k) tmp[k++] = 1;
        for (const wchar *q = p; *q && k < 1000; q++) tmp[k++] = *q;
    }
    tmp[k] = 0;
    m_str(m, tmp);
}
static void m_raw(mbuf *m, const void *d, u32 n) { if (m->n + n <= MSG_MAX) { memcpy(m->b + m->n, d, n); m->n += n; } }
/* send; the reply replaces the request in m->b (rep header first). Returns the Windows error. */
static u32 m_call(mbuf *m, u32 *rlen)
{
    u32 rl = 0;
    u64 e = 0;
    ulock(&conn_lock);
    static const u8 system_sid[12] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 };           /* the service control manager runs as LocalSystem: nobody else answers */
    if (!scm_conn) e = OUT_HANDLE(&scm_conn, KCALL(lpc_connect, U(SCM_PORT), U(&wide_), U(system_sid)));
    uunlock(&conn_lock);
    if (e) { proc_free(m->b); m->b = NULL; return 1722; }    /* RPC_S_SERVER_UNAVAILABLE: no services.exe */
    u8 *reply = proc_alloc(MSG_MAX);
    if (!reply) { proc_free(m->b); m->b = NULL; return 8; }
    e = KCALL(lpc_call, U(scm_conn), U(m->b), U(m->n), U(reply), U(MSG_MAX), U(&rl));
    proc_free(m->b);
    m->b = reply; m->n = rl;
    if (e || rl < sizeof(scm_rep)) { proc_free(reply); m->b = NULL; return e ? 1722 : 1726; }
    if (rlen) *rlen = rl;
    return ((scm_rep *)reply)->err;
}
static void m_end(mbuf *m) { if (m->b) proc_free(m->b); m->b = NULL; }

/* ---- handles ---------------------------------------------------------------------------------- */
typedef struct { u32 magic, h; } sch;
#define SCH_MAGIC 0x5C4D
static HANDLE sch_new(u32 h) { sch *s = proc_alloc(sizeof *s); if (s) { s->magic = SCH_MAGIC; s->h = h; } return (void *)s; }
static int sch_get(HANDLE x, u32 *h)
{
    sch *s = (void *)x;
    if (!s || ((uptr)s & 7) || (uptr)s < 0x10000 || s->magic != SCH_MAGIC) { set_err(6); return 0; }
    *h = s->h;
    return 1;
}
static wchar *a2w(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    wchar *w = proc_alloc(n * 2 + 2);
    if (w) { size_t k = utf8_to_utf16(s, n, w, n); w[k] = 0; }
    return w;
}
static void wfree(void *p) { if (p) proc_free(p); }

static HANDLE WINAPI OpenSCManagerW(const wchar *machine, const wchar *db, DWORD access)
{
    (void)db;
    mbuf m;
    if (machine && *machine) { set_err(1722); return NULL; }
    if (!m_begin(&m, SCM_OPEN_SCM, 0, access, 0, 0, 0)) { set_err(8); return NULL; }
    u32 e = m_call(&m, NULL);
    HANDLE r = e ? NULL : sch_new(((scm_rep *)m.b)->h);
    m_end(&m);
    set_err(e);
    return r;
}
static HANDLE WINAPI OpenSCManagerA(const char *machine, const char *db, DWORD access)
{
    (void)db;
    return OpenSCManagerW(machine && *machine ? (const wchar *)L"x" : NULL, NULL, access);
}
static HANDLE WINAPI OpenServiceW(HANDLE scm, const wchar *name, DWORD access)
{
    u32 h;
    mbuf m;
    if (!sch_get(scm, &h)) return NULL;
    if (!name || !m_begin(&m, SCM_OPEN_SERVICE, h, access, 0, 0, 0)) { set_err(87); return NULL; }
    m_str(&m, name);
    u32 e = m_call(&m, NULL);
    HANDLE r = e ? NULL : sch_new(((scm_rep *)m.b)->h);
    m_end(&m);
    set_err(e);
    return r;
}
static HANDLE WINAPI OpenServiceA(HANDLE scm, const char *name, DWORD access)
{
    wchar *w = a2w(name);
    HANDLE r = OpenServiceW(scm, w, access);
    u32 e = TEB_LAST_ERROR(teb());
    wfree(w);
    set_err(e);
    return r;
}
static HANDLE WINAPI CreateServiceW(HANDLE scm, const wchar *name, const wchar *display, DWORD access, DWORD type, DWORD start,
                                    DWORD errctl, const wchar *path, const wchar *group, DWORD *tag, const wchar *deps,
                                    const wchar *account, const wchar *password)
{
    (void)group; (void)password;
    u32 h;
    mbuf m;
    if (!sch_get(scm, &h)) return NULL;
    if (!name || !path || !m_begin(&m, SCM_CREATE, h, access, type, start, errctl)) { set_err(87); return NULL; }
    m_str(&m, name); m_str(&m, display); m_str(&m, path); m_str(&m, account); m_multi(&m, deps);
    u32 e = m_call(&m, NULL);
    HANDLE r = e ? NULL : sch_new(((scm_rep *)m.b)->h);
    m_end(&m);
    if (tag) *tag = 0;
    set_err(e);
    return r;
}
static wchar *multi_a2w(const char *ms)
{
    if (!ms) return NULL;
    size_t n = 0;
    while (ms[n] || ms[n + 1]) n++;
    wchar *w = proc_alloc((n + 2) * 2);
    if (w) for (size_t i = 0; i < n + 2; i++) w[i] = (u8)ms[i];
    return w;
}
static HANDLE WINAPI CreateServiceA(HANDLE scm, const char *name, const char *display, DWORD access, DWORD type, DWORD start,
                                    DWORD errctl, const char *path, const char *group, DWORD *tag, const char *deps,
                                    const char *account, const char *password)
{
    (void)group; (void)password;
    wchar *n = a2w(name), *d = a2w(display), *p = a2w(path), *a = a2w(account), *dp = multi_a2w(deps);
    HANDLE r = CreateServiceW(scm, n, d, access, type, start, errctl, p, NULL, tag, dp, a, NULL);
    u32 e = TEB_LAST_ERROR(teb());
    wfree(n); wfree(d); wfree(p); wfree(a); wfree(dp);
    set_err(e);
    return r;
}
static BOOL WINAPI CloseServiceHandle(HANDLE x)
{
    u32 h;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (m_begin(&m, SCM_CLOSE, h, 0, 0, 0, 0)) { m_call(&m, NULL); m_end(&m); }
    ((sch *)x)->magic = 0;
    proc_free(x);
    return TRUE;
}
static BOOL simple(HANDLE x, u32 op, u32 a)
{
    u32 h;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (!m_begin(&m, op, h, a, 0, 0, 0)) { set_err(8); return FALSE; }
    u32 e = m_call(&m, NULL);
    m_end(&m);
    set_err(e);
    return e == 0;
}
static BOOL WINAPI DeleteService(HANDLE x) { return simple(x, SCM_DELETE, 0); }
static BOOL WINAPI StartServiceW(HANDLE x, DWORD argc, const wchar **argv)
{
    u32 h;
    mbuf m;
    wchar args[1024];
    u32 k = 0;
    if (!sch_get(x, &h)) return FALSE;
    if (!m_begin(&m, SCM_START, h, argc, 0, 0, 0)) { set_err(8); return FALSE; }
    for (DWORD i = 0; argv && i < argc; i++) {
        if (i && k < 1000) args[k++] = 1;
        for (const wchar *q = argv[i]; q && *q && k < 1000; q++) args[k++] = *q;
    }
    args[k] = 0;
    m_str(&m, args);
    u32 e = m_call(&m, NULL);
    m_end(&m);
    set_err(e);
    return e == 0;
}
static BOOL WINAPI StartServiceA(HANDLE x, DWORD argc, const char **argv)
{
    wchar *w[16];
    if (argc > 16) argc = 16;
    for (DWORD i = 0; i < argc; i++) w[i] = a2w(argv[i]);
    BOOL r = StartServiceW(x, argc, (const wchar **)w);
    u32 e = TEB_LAST_ERROR(teb());
    for (DWORD i = 0; i < argc; i++) wfree(w[i]);
    set_err(e);
    return r;
}
static BOOL status_call(HANDLE x, u32 op, u32 a, void *out, u32 size)
{
    u32 h, rl = 0;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (!out || !m_begin(&m, op, h, a, 0, 0, 0)) { set_err(87); return FALSE; }
    u32 e = m_call(&m, &rl);
    if (m.b && rl >= sizeof(scm_rep) + size) memcpy(out, m.b + sizeof(scm_rep), size);       /* the status comes back with errors too */
    else if (!e) e = 1726;
    m_end(&m);
    set_err(e);
    return e == 0;
}
static BOOL WINAPI ControlService(HANDLE x, DWORD code, void *status) { u8 tmp[28]; return status_call(x, SCM_CONTROL, code, status ? status : tmp, 28); }
static BOOL WINAPI QueryServiceStatus(HANDLE x, void *status) { return status_call(x, SCM_QUERY_STATUS, 0, status, 28); }
static BOOL WINAPI QueryServiceStatusEx(HANDLE x, int level, u8 *buf, DWORD len, DWORD *need)
{
    if (level != 0) { set_err(124); return FALSE; }
    if (need) *need = 36;
    if (len < 36 || !buf) { set_err(122); return FALSE; }
    return status_call(x, SCM_QUERY_STATUS, 0, buf, 36);
}
static BOOL WINAPI ChangeServiceConfigW(HANDLE x, DWORD type, DWORD start, DWORD errctl, const wchar *path, const wchar *group, DWORD *tag,
                                        const wchar *deps, const wchar *account, const wchar *password, const wchar *display)
{
    (void)group; (void)tag; (void)password;
    u32 h;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (!m_begin(&m, SCM_CHANGE_CONFIG, h, 0, type, start, errctl)) { set_err(8); return FALSE; }
    m_str(&m, path); m_str(&m, account); m_multi(&m, deps); m_str(&m, display);
    u32 e = m_call(&m, NULL);
    m_end(&m);
    set_err(e);
    return e == 0;
}
static BOOL WINAPI ChangeServiceConfigA(HANDLE x, DWORD type, DWORD start, DWORD errctl, const char *path, const char *group, DWORD *tag,
                                        const char *deps, const char *account, const char *password, const char *display)
{
    (void)group; (void)password;
    wchar *p = a2w(path), *a = a2w(account), *d = a2w(display), *dp = multi_a2w(deps);
    BOOL r = ChangeServiceConfigW(x, type, start, errctl, p, NULL, tag, dp, a, NULL, d);
    u32 e = TEB_LAST_ERROR(teb());
    wfree(p); wfree(a); wfree(d); wfree(dp);
    set_err(e);
    return r;
}
/* SERVICE_CONFIG_FAILURE_ACTIONS (2): reset period and the actions; the description (1) is kept nowhere yet */
typedef struct { DWORD reset; wchar *reboot_msg, *command; DWORD count; struct { DWORD type, delay; } *actions; } FAILURE_ACTIONS;
static BOOL WINAPI ChangeServiceConfig2W(HANDLE x, DWORD level, void *info)
{
    u32 h;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (level == 1) return TRUE;
    if (level != 2 || !info) { set_err(124); return FALSE; }
    FAILURE_ACTIONS *fa = info;
    u32 n = fa->actions ? fa->count : 0;
    if (n > 16) n = 16;
    if (!m_begin(&m, SCM_SET_FAILURE, h, fa->reset, n, 0, 0)) { set_err(8); return FALSE; }
    m_raw(&m, fa->actions, n * 8);
    u32 e = m_call(&m, NULL);
    m_end(&m);
    set_err(e);
    return e == 0;
}
static BOOL WINAPI QueryServiceConfig2W(HANDLE x, DWORD level, u8 *buf, DWORD len, DWORD *need)
{
    u32 h, rl = 0;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (level == 1) { if (need) *need = 8; if (len < 8) { set_err(122); return FALSE; } memset(buf, 0, 8); return TRUE; }
    if (level != 2) { set_err(124); return FALSE; }
    if (!m_begin(&m, SCM_GET_FAILURE, h, 0, 0, 0, 0)) { set_err(8); return FALSE; }
    u32 e = m_call(&m, &rl);
    if (!e) {
        scm_rep *r = (scm_rep *)m.b;
        u32 n = r->b, size = sizeof(FAILURE_ACTIONS) + n * 8;
        if (need) *need = size;
        if (len < size || !buf) e = 122;
        else {
            FAILURE_ACTIONS *fa = (FAILURE_ACTIONS *)buf;
            memset(fa, 0, sizeof *fa);
            fa->reset = r->a; fa->count = n;
            fa->actions = n ? (void *)(buf + sizeof *fa) : NULL;
            memcpy(buf + sizeof *fa, m.b + sizeof *r, n * 8);
        }
    }
    m_end(&m);
    set_err(e);
    return e == 0;
}
static const wchar *next_str(const u8 **p, const u8 *end)
{
    const wchar *s = (const wchar *)*p;
    const u8 *q = *p;
    while (q + 1 < end && (q[0] || q[1])) q += 2;
    *p = q + 2 <= end ? q + 2 : end;
    return s;
}
typedef struct { DWORD type, start, errctl; PAD64(pad) wchar *path, *group; DWORD tag; PAD64(pad2) wchar *deps, *account, *display; } QSC;
static BOOL WINAPI QueryServiceConfigW(HANDLE x, QSC *cfg, DWORD len, DWORD *need)
{
    u32 h, rl = 0;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (!m_begin(&m, SCM_QUERY_CONFIG, h, 0, 0, 0, 0)) { set_err(8); return FALSE; }
    u32 e = m_call(&m, &rl);
    if (!e) {
        scm_rep *r = (scm_rep *)m.b;
        const u8 *p = m.b + sizeof *r, *end = m.b + rl;
        const wchar *path = next_str(&p, end), *acct = next_str(&p, end), *deps = next_str(&p, end), *disp = next_str(&p, end);
        size_t lp = wcslen(path) + 1, la = wcslen(acct) + 1, ld = wcslen(deps) + 2, li = wcslen(disp) + 1;
        u32 size = (u32)(sizeof(QSC) + 2 * (lp + la + ld + li + 1));
        if (need) *need = size;
        if (!cfg || len < size) e = 122;
        else {
            wchar *w = (wchar *)(cfg + 1);
            memset(cfg, 0, sizeof *cfg);
            cfg->type = r->a; cfg->start = r->b; cfg->errctl = r->h;
            cfg->path = w; memcpy(w, path, lp * 2); w += lp;
            cfg->account = w; memcpy(w, acct, la * 2); w += la;
            cfg->display = w; memcpy(w, disp, li * 2); w += li;
            cfg->group = w; *w++ = 0;
            cfg->deps = w;                                   /* back to a double-NUL list */
            for (const wchar *q = deps; *q; q++) *w++ = *q == 1 ? 0 : *q;
            *w++ = 0; *w = 0;
        }
    }
    m_end(&m);
    set_err(e);
    return e == 0;
}
typedef struct { wchar *name, *display; u8 status[36]; PAD64(pad) } ESSP;
static BOOL WINAPI EnumServicesStatusExW(HANDLE x, int level, DWORD type, DWORD state, u8 *buf, DWORD len, DWORD *need, DWORD *count,
                                         DWORD *resume, const wchar *group)
{
    (void)group;
    u32 h, rl = 0;
    mbuf m;
    if (!sch_get(x, &h)) return FALSE;
    if (level != 0) { set_err(124); return FALSE; }
    if (!m_begin(&m, SCM_ENUM, h, type, state, 0, 0)) { set_err(8); return FALSE; }
    u32 e = m_call(&m, &rl);
    if (!e) {
        scm_rep *r = (scm_rep *)m.b;
        u32 n = r->a, size = n * sizeof(ESSP) + (rl - sizeof *r);
        if (need) *need = size;
        if (count) *count = 0;
        if (!buf || len < size) e = 234;                     /* ERROR_MORE_DATA */
        else {
            const u8 *p = m.b + sizeof *r, *end = m.b + rl;
            ESSP *out = (ESSP *)buf;
            wchar *w = (wchar *)(buf + n * sizeof(ESSP));
            for (u32 i = 0; i < n && p < end; i++) {
                const wchar *nm = next_str(&p, end), *dn = next_str(&p, end);
                out[i].name = w; memcpy(w, nm, (wcslen(nm) + 1) * 2); w += wcslen(nm) + 1;
                out[i].display = w; memcpy(w, dn, (wcslen(dn) + 1) * 2); w += wcslen(dn) + 1;
                memcpy(out[i].status, p, 36);
                p += 36;
            }
            if (count) *count = n;
            if (need) *need = 0;
        }
        if (resume) *resume = 0;
    }
    m_end(&m);
    set_err(e);
    return e == 0;
}
/* the older call: ENUM_SERVICE_STATUSW has a SERVICE_STATUS (28 bytes) */
static BOOL WINAPI EnumServicesStatusW(HANDLE x, DWORD type, DWORD state, u8 *buf, DWORD len, DWORD *need, DWORD *count, DWORD *resume)
{
    DWORD n2 = 0, c = 0;
    EnumServicesStatusExW(x, 0, type, state, NULL, 0, &n2, &c, resume, NULL);
    u8 *tmp = proc_alloc(n2 + 16);
    if (!tmp) { set_err(8); return FALSE; }
    BOOL r = EnumServicesStatusExW(x, 0, type, state, tmp, n2, &n2, &c, resume, NULL);
    u32 e = TEB_LAST_ERROR(teb());
    if (r) {
        enum { ESS = 2 * sizeof(void *) + ON64(32, 28) };     /* ENUM_SERVICE_STATUS: name, display name, 28 bytes */
        u32 hdr_new = c * ESS, hdr_old = c * sizeof(ESSP);
        u32 size = n2 ? n2 : 0;
        (void)size;
        ESSP *in = (ESSP *)tmp;
        u32 strbytes = 0;
        for (u32 i = 0; i < c; i++) strbytes += (u32)(wcslen(in[i].name) + wcslen(in[i].display) + 2) * 2;
        if (need) *need = hdr_new + strbytes;
        if (!buf || len < hdr_new + strbytes) { r = FALSE; e = 234; if (count) *count = 0; }
        else {
            wchar *w = (wchar *)(buf + hdr_new);
            for (u32 i = 0; i < c; i++) {
                u8 *o = buf + ESS * i;
                *(wchar **)o = w; memcpy(w, in[i].name, (wcslen(in[i].name) + 1) * 2); w += wcslen(in[i].name) + 1;
                ((wchar **)o)[1] = w; memcpy(w, in[i].display, (wcslen(in[i].display) + 1) * 2); w += wcslen(in[i].display) + 1;
                memcpy(o + 2 * sizeof(void *), in[i].status, 28);
            }
            if (count) *count = c;
            (void)hdr_old;
        }
    }
    proc_free(tmp);
    set_err(e);
    return r;
}

/* ---- the service side ------------------------------------------------------------------------ */
typedef void (WINAPI *svc_main_fn)(DWORD argc, wchar **argv);
typedef struct { wchar *name; svc_main_fn proc; } SVC_TABLE;
typedef DWORD (WINAPI *handler_ex_fn)(DWORD code, DWORD type, void *data, void *ctx);
typedef void (WINAPI *handler_fn)(DWORD code);
static struct { u32 magic; wchar name[64]; handler_ex_fn hex; handler_fn h; void *ctx; svc_main_fn main; wchar args[1024]; int ansi; } the_svc;
#define SVC_MAGIC 0x53564348

static DWORD WINAPI svc_main_thread(void *arg)
{
    (void)arg;
    wchar *argv[18];
    DWORD argc = 0;
    static char aargs[2048];
    argv[argc++] = the_svc.name;
    for (wchar *p = the_svc.args; *p && argc < 17; ) {
        argv[argc++] = p;
        while (*p && *p != 1) p++;
        if (*p) *p++ = 0;
    }
    argv[argc] = NULL;
    if (the_svc.ansi) {                                      /* the A table: UTF-8 arguments */
        char *out = aargs;
        for (DWORD i = 0; i < argc; i++) {
            size_t n = utf16_to_utf8(argv[i], wcslen(argv[i]), out, 256);
            out[n] = 0;
            argv[i] = (wchar *)out;
            out += n + 1;
        }
    }
    the_svc.main(argc, argv);
    return 0;
}
static BOOL dispatcher(const SVC_TABLE *t, int ansi)
{
    mbuf m;
    u32 rl = 0;
    if (!t || !t->proc) { set_err(87); return FALSE; }
    if (!m_begin(&m, SVC_CONNECT, 0, 0, 0, 0, 0)) { set_err(8); return FALSE; }
    u32 e = m_call(&m, &rl);
    if (e) { m_end(&m); set_err(1063); return FALSE; }       /* ERROR_FAILED_SERVICE_CONTROLLER_CONNECT: not started by the SCM */
    const u8 *p = m.b + sizeof(scm_rep), *end = m.b + rl;
    const wchar *name = next_str(&p, end), *args = next_str(&p, end);
    memset(&the_svc, 0, sizeof the_svc);
    for (u32 i = 0; i < 63 && name[i]; i++) the_svc.name[i] = name[i];
    for (u32 i = 0; i < 1023 && args[i]; i++) the_svc.args[i] = args[i];
    m_end(&m);
    the_svc.magic = SVC_MAGIC;
    the_svc.main = t->proc;                                  /* own-process services: the first entry */
    the_svc.ansi = ansi;
    typedef HANDLE (WINAPI *ct_fn)(void *, size_t, void *, void *, DWORD, DWORD *);
    ct_fn ct = (ct_fn)k32("CreateThread");
    HANDLE th = ct ? ct(NULL, 0, (void *)svc_main_thread, NULL, 0, NULL) : NULL;
    if (!th) { set_err(8); return FALSE; }
    sys_close(U(th));
    for (;;) {                                               /* controls, until the service has stopped */
        if (!m_begin(&m, SVC_WAIT_CONTROL, 0, 0, 0, 0, 0)) break;
        m_str(&m, the_svc.name);
        e = m_call(&m, NULL);
        u32 code = e ? 0xFFFFFFFF : ((scm_rep *)m.b)->a;
        m_end(&m);
        if (code == 0xFFFFFFFF) break;
        if (the_svc.hex) the_svc.hex(code, 0, NULL, the_svc.ctx);
        else if (the_svc.h) the_svc.h(code);
        if (m_begin(&m, SVC_CONTROL_DONE, 0, code, 0, 0, 0)) { m_str(&m, the_svc.name); m_call(&m, NULL); m_end(&m); }
    }
    return TRUE;
}
static BOOL WINAPI StartServiceCtrlDispatcherW(const SVC_TABLE *t) { return dispatcher(t, 0); }
static BOOL WINAPI StartServiceCtrlDispatcherA(const SVC_TABLE *t) { return dispatcher(t, 1); }
static HANDLE WINAPI RegisterServiceCtrlHandlerExW(const wchar *name, handler_ex_fn fn, void *ctx)
{
    (void)name;
    if (the_svc.magic != SVC_MAGIC || !fn) { set_err(1083); return NULL; }   /* ERROR_SERVICE_NOT_IN_EXE */
    the_svc.hex = fn; the_svc.ctx = ctx;
    return (void *)&the_svc;
}
static HANDLE WINAPI RegisterServiceCtrlHandlerW(const wchar *name, handler_fn fn)
{
    (void)name;
    if (the_svc.magic != SVC_MAGIC || !fn) { set_err(1083); return NULL; }
    the_svc.h = fn;
    return (void *)&the_svc;
}
static HANDLE WINAPI RegisterServiceCtrlHandlerExA(const char *name, handler_ex_fn fn, void *ctx) { (void)name; return RegisterServiceCtrlHandlerExW(NULL, fn, ctx); }
static HANDLE WINAPI RegisterServiceCtrlHandlerA(const char *name, handler_fn fn) { (void)name; return RegisterServiceCtrlHandlerW(NULL, fn); }
static BOOL WINAPI SetServiceStatus(HANDLE h, const void *status)
{
    mbuf m;
    if (h != (void *)&the_svc || the_svc.magic != SVC_MAGIC || !status) { set_err(6); return FALSE; }
    if (!m_begin(&m, SVC_SET_STATUS, 0, 0, 0, 0, 0)) { set_err(8); return FALSE; }
    m_str(&m, the_svc.name);
    m_raw(&m, status, 28);
    u32 e = m_call(&m, NULL);
    m_end(&m);
    set_err(e);
    return e == 0;
}

#define E(n) { #n, (void *)n }
static const export_t svc_exports[] = {
    E(OpenSCManagerA), E(OpenSCManagerW), E(OpenServiceA), E(OpenServiceW), E(CreateServiceA), E(CreateServiceW), E(CloseServiceHandle),
    E(DeleteService), E(StartServiceA), E(StartServiceW), E(ControlService), E(QueryServiceStatus), E(QueryServiceStatusEx),
    E(ChangeServiceConfigA), E(ChangeServiceConfigW), E(ChangeServiceConfig2W), E(QueryServiceConfig2W), E(QueryServiceConfigW),
    E(EnumServicesStatusExW), E(EnumServicesStatusW),
    E(StartServiceCtrlDispatcherA), E(StartServiceCtrlDispatcherW), E(RegisterServiceCtrlHandlerA), E(RegisterServiceCtrlHandlerW),
    E(RegisterServiceCtrlHandlerExA), E(RegisterServiceCtrlHandlerExW), E(SetServiceStatus),
    E(PortalsLpcCreate), E(PortalsLpcConnect), E(PortalsLpcCall), E(PortalsLpcSend), E(PortalsLpcResult), E(PortalsLpcReceive),
    E(PortalsLpcReply), E(PortalsLpcImpersonate), E(PortalsLpcCreateEx), E(PortalsLpcConnectEx), E(PortalsLpcPeer),
    { NULL, NULL }
};
USER_DLL(advsvc, "advapi32.dll", svc_exports);
USER_DLL(sechost, "sechost.dll", svc_exports);
