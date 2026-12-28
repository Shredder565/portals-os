/*
 * remote.c - COM between apartments and between processes (ole32 / combase).
 *
 *   Marshaling   CoMarshalInterface writes an object reference (our own
 *                format: process, apartment, object id, IID) and exports the
 *                object from its apartment; CoUnmarshalInterface gives the
 *                object itself when the caller is in that apartment, else a
 *                proxy. CoMarshalInterThreadInterfaceInStream /
 *                CoGetInterfaceAndReleaseStream are the same over a stream.
 *   Transport    every apartment that exported something has a message port
 *                (src/lpc.c) "\COM\A-<pid>-<apartment>" and a listener thread.
 *                MTA: each call runs on a worker thread. STA: calls are queued
 *                and run on the apartment's own thread - when its message loop
 *                dispatches the note our hidden window gets, while it waits in
 *                an outgoing call (so callbacks work), or in
 *                CoWaitForMultipleHandles.
 *   Proxies      one proxy manager per remote object (its identity, one
 *                reference on the server per client) with an interface proxy
 *                per IID. IUnknown (remote QueryInterface, reference counts),
 *                IClassFactory and IDispatch (Invoke with VARIANT arguments:
 *                integers, floats, BOOL, BSTR, interface pointers) are built
 *                in. Other interfaces: PortalsRegisterProxyStub with a
 *                hand-written proxy vtable and stub function (no NDR / MIDL
 *                proxy DLLs, no type-library marshaling yet).
 *   Servers      CoRegisterClassObject(CLSCTX_LOCAL_SERVER) publishes the
 *                class on the port "\COM\CLS-{clsid}"; CoGetClassObject /
 *                CoCreateInstance(CLSCTX_LOCAL_SERVER) connect to it, starting
 *                the program from HKCR\CLSID\{clsid}\LocalServer32 (with
 *                " -Embedding") when nobody listens. When a client goes away
 *                the kernel tells the server, which drops that client's
 *                references - so a server that leaves when its last object is
 *                released also leaves when its clients crash.
 */
#include "../com.h"
#include "../../../src/se_abi.h"

USER_SYSCALL(com_lpc_create, 0x1B40);
USER_SYSCALL(com_lpc_connect, 0x1B41);
USER_SYSCALL(com_lpc_call, 0x1B42);
USER_SYSCALL(com_lpc_send, 0x1B43);
USER_SYSCALL(com_lpc_result, 0x1B44);
USER_SYSCALL(com_lpc_receive, 0x1B45);
USER_SYSCALL(com_lpc_reply, 0x1B46);
USER_SYSCALL(com_lpc_impersonate, 0x1B47);
USER_SYSCALL(com_lpc_peer, 0x1B48);
USER_SYSCALL(com_lpc_check, 0x1B49);
USER_SYSCALL(com_thread_token, 0x1B04);
USER_SYSCALL(com_create_sd, 0x1B13);
USER_SYSCALL(com_se_info, 0x1B11);

#define RPC_E_DISCONNECTED ((HRESULT)0x80010108)
#define RPC_E_SERVER_DIED ((HRESULT)0x80010007)
#define RPC_E_WRONG_THREAD ((HRESULT)0x8001010E)
#define CO_E_SERVER_EXEC_FAILURE ((HRESULT)0x80080005)
#define CO_E_OBJNOTCONNECTED ((HRESULT)0x800401FD)
#define DISP_E_BADVARTYPE ((HRESULT)0x80020008)
#define DISP_E_EXCEPTION ((HRESULT)0x80020009)
#define RPC_S_CALLPENDING ((HRESULT)0x80010115)
DEFINE_GUID_(IID_IDispatch_, 0x00020400, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46);
DEFINE_GUID_(IID_PortalsProxy_, 0x9D2C7A10, 0x51B4, 0x4E0A, 0xA3, 0x5E, 0x10, 0x52, 0x54, 0x4C, 0x53, 0x01);

/* ole32.c */
int  com_apartment_model(u32 tid);                         /* 1 STA, 2 MTA, 0 not initialised */
int  com_reg_string(const wchar *sub, const wchar *name, wchar *out, int cch);

typedef khandle HANDLE;
typedef struct { u8 *data; u32 len, cap, pos; HRESULT err; } PORTALS_BUF;
typedef HRESULT (WINAPI *ps_stub_fn)(IUnknown *itf, u32 method, PORTALS_BUF *in, PORTALS_BUF *out);
typedef struct { u32 cbSize, methods; const void *const *proxy_vtbl; ps_stub_fn stub; } PORTALS_PS;

static void rlog(const char *fmt, ...)
{
    char b[300];
    va_list ap; va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    sys_debug(b);
}
static u32 my_pid(void) { return cur ? cur->pid : 0; }
typedef HANDLE (WINAPI *ct_fn)(void *, size_t, void *, void *, u32, u32 *);
static HANDLE new_thread(void *fn, void *arg)
{
    DLLFN(ct, "kernel32.dll", "CreateThread", ct_fn);
    return ct ? ct(NULL, 0, fn, arg, 0, NULL) : NULL;
}

/* ==== buffers ================================================================================ */
static void WINAPI PortalsBufInit(PORTALS_BUF *b) { memset(b, 0, sizeof *b); }
static void WINAPI PortalsBufFree(PORTALS_BUF *b) { if (b->data) proc_free(b->data); memset(b, 0, sizeof *b); }
static void WINAPI PortalsBufWrite(PORTALS_BUF *b, const void *p, u32 n)
{
    if (b->err) return;
    if (b->len + n > b->cap) {
        u32 nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + n) nc *= 2;
        if (nc > LPC_MAX_MSG - 64) { b->err = E_OUTOFMEMORY; return; }
        u8 *d = proc_realloc(b->data, nc);
        if (!d) { b->err = E_OUTOFMEMORY; return; }
        b->data = d; b->cap = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}
static void WINAPI PortalsBufRead(PORTALS_BUF *b, void *p, u32 n)
{
    if (b->err || b->pos + n > b->len) { b->err = b->err ? b->err : E_UNEXPECTED; memset(p, 0, n); return; }
    memcpy(p, b->data + b->pos, n);
    b->pos += n;
}
static void put32(PORTALS_BUF *b, u32 v) { PortalsBufWrite(b, &v, 4); }
static u32 get32(PORTALS_BUF *b) { u32 v; PortalsBufRead(b, &v, 4); return v; }
typedef wchar *(WINAPI *sysalloc_fn)(const wchar *, u32);
typedef void (WINAPI *sysfree_fn)(wchar *);
static wchar *bstr_alloc(const wchar *s, u32 n) { DLLFN(f, "oleaut32.dll", "SysAllocStringLen", sysalloc_fn); return f ? f(s, n) : NULL; }
static void bstr_free(wchar *s) { DLLFN(f, "oleaut32.dll", "SysFreeString", sysfree_fn); if (f && s) f(s); }
static void WINAPI PortalsBufWriteBSTR(PORTALS_BUF *b, const wchar *s)
{
    u32 n = s ? *(const u32 *)((const u8 *)s - 4) / 2 : 0xFFFFFFFF;       /* the BSTR length prefix; NULL stays NULL */
    put32(b, n);
    if (s && n) PortalsBufWrite(b, s, n * 2);
}
static wchar *WINAPI PortalsBufReadBSTR(PORTALS_BUF *b)
{
    u32 n = get32(b);
    if (n == 0xFFFFFFFF || b->err || b->pos + 2ull * n > b->len) { if (n != 0xFFFFFFFF) b->err = E_UNEXPECTED; return NULL; }
    wchar *s = bstr_alloc((const wchar *)(b->data + b->pos), n);
    b->pos += n * 2;
    return s;
}
static void put_wstr(PORTALS_BUF *b, const wchar *s) { u32 n = s ? (u32)wlen_(s) : 0; put32(b, n); PortalsBufWrite(b, s, n * 2); }
static wchar *get_wstr(PORTALS_BUF *b)                     /* proc_alloc'd */
{
    u32 n = get32(b);
    if (b->err || b->pos + 2ull * n > b->len) { b->err = E_UNEXPECTED; return NULL; }
    wchar *s = proc_alloc(n * 2 + 2);
    if (s) { memcpy(s, b->data + b->pos, n * 2); s[n] = 0; }
    b->pos += n * 2;
    return s;
}

/* ==== apartments, stubs ====================================================================== */
typedef struct { u32 magic, pid, apt, pad; u64 oid; IID iid; } OBJREF_;     /* 40 bytes on the wire */
#define OBJREF_MAGIC 0x4D4F4350                             /* "PCOM" */
typedef struct { u32 kind, method; u64 oid; IID iid; } req_hdr;
enum { RQ_CALL = 1, RQ_QI, RQ_ADDTRANSIT, RQ_DROPTRANSIT, RQ_CLAIM, RQ_RELEASE, RQ_GETCLASS, RQ_QUIT = 99 };

#define MAXSTUB 256
#define MAXCONNREF 8
typedef struct { u64 oid; IUnknown *unk; u32 transit; struct { u64 conn; u32 n; } refs[MAXCONNREF]; } stub_t;
typedef struct item { struct item *next; lpc_msg m; u8 *data; struct apt *apt; } item;
typedef struct apt {
    int used, model;
    u32 id;                                                 /* the STA's thread id; 0 = the MTA */
    HANDLE port, ev;                                        /* ev: queued calls (STA) */
    void *hwnd;
    item *head, *tail;
    stub_t stubs[MAXSTUB];
} apt;
#define MAXAPTS 16
static apt *apts_[MAXAPTS];
static ulock_t com_lk;
/* object ids are random 64-bit numbers: whoever has not been given a reference cannot name the object */
static u64 new_oid(void)
{
    typedef BOOL (WINAPI *rnd_fn)(void *, u32);
    static u64 ctr;
    u64 v = 0;
    DLLFN(rnd, "advapi32.dll", "SystemFunction036", rnd_fn);
    if (rnd) rnd(&v, 8);
    return v ? v : ++ctr;
}

/* ==== security ===================================================================================
 * Who may call the objects of this process. The ports COM listens on are made with the access
 * permission as their security descriptor, so the kernel refuses a caller at the connect
 * (E_ACCESSDENIED for the client) and each incoming call is checked again against the caller's token
 * (LPC_SYS_CHECK). Default: the same user, SYSTEM and administrators. A server widens or narrows it
 * with CoInitializeSecurity(security descriptor) or, for a class, with the registry:
 *   HKCR\CLSID\{clsid}  AppID = {appid};  HKCR\AppID\{appid}  AccessPermission / LaunchPermission = SDDL
 * (COM_RIGHTS_EXECUTE = 1; e.g. "D:(A;;0x1;;;WD)" everyone, "D:(A;;0x1;;;S-1-5-21-...-1004)" one user).
 * LaunchPermission is checked in the client before it starts the server program: the server then runs
 * as the client's own user, so this is the class's policy, not a boundary between users.
 * CoImpersonateClient / CoRevertToSelf / CoQueryClientBlanket work inside an incoming call. */
static u8 acc_sd[1024];                                     /* CoInitializeSecurity: self-relative */
static u32 acc_sdlen;
static char acc_sddl[400];                                  /* AppID AccessPermission */
u32 se_sd_to_rel(const void *sd, u8 *buf, u32 max);         /* src/user/security.c */
static u64 port_create(const char *name, HANDLE *port)
{
    if (acc_sdlen) KCALL(com_create_sd, U(acc_sd), U(acc_sdlen));  /* the port's descriptor (SE_SYS_CREATE_SD) */
    u64 e = OUT_HANDLE(port, KCALL(com_lpc_create, U(name), U(&wide_), U(!acc_sdlen && acc_sddl[0] ? acc_sddl : NULL)));
    if (acc_sdlen) KCALL(com_create_sd, 0, 0);
    return e;
}
HRESULT com_init_security(void *sd, u32 caps)
{
    if (!sd) return S_OK;                                   /* the default permission */
    if (caps & (4 | 8)) return E_INVALIDARG;                /* EOAC_ACCESS_CONTROL / EOAC_APPID: a descriptor only */
    u32 n = se_sd_to_rel(sd, acc_sd, sizeof acc_sd);
    if (!n || n > sizeof acc_sd) { acc_sdlen = 0; return E_INVALIDARG; }
    acc_sdlen = n;
    return S_OK;
}
/* the call a thread is running for a client: which port it came in on, from which connection */
#define MAXCALLS 32
static struct { u32 tid; HANDLE port; u64 conn; int imp; } calls[MAXCALLS];
static int call_slot(u32 tid) { for (int i = 0; i < MAXCALLS; i++) if (calls[i].tid == tid) return i; return -1; }
HRESULT com_impersonate_client(void)
{
    int i = call_slot(current_tid_u());
    if (i < 0) return (HRESULT)0x80010117;                  /* RPC_E_CALL_COMPLETE: not inside a call */
    u64 e = KCALL(com_lpc_impersonate, U(calls[i].port), U(calls[i].conn));
    if (e) return (HRESULT)(0x80070000u | (u32)e);
    calls[i].imp = 1;
    return S_OK;
}
HRESULT com_revert(void)
{
    int i = call_slot(current_tid_u());
    if (i >= 0) calls[i].imp = 0;
    KCALL(com_thread_token, 0, 0);                                 /* SetThreadToken(NULL, NULL) */
    return S_OK;
}
HRESULT WINAPI com_query_client_blanket(u32 *authn, u32 *authz, wchar **server, u32 *level, u32 *imp, void **privs, u32 *caps)
{
    static wchar names[MAXCALLS][80];
    int i = call_slot(current_tid_u());
    lpc_peer pr;
    if (i < 0) return (HRESULT)0x80010117;
    if (KCALL(com_lpc_peer, U(calls[i].port), U(calls[i].conn), U(&pr))) return RPC_E_DISCONNECTED;
    if (authn) *authn = 10;                                 /* RPC_C_AUTHN_WINNT */
    if (authz) *authz = 0;
    if (server) *server = NULL;
    if (level) *level = 6;
    if (imp) *imp = 0;                                      /* (not available for the server side, as on Windows) */
    if (caps) *caps = 0;
    if (privs) {                                            /* the client's name: DOMAIN\user */
        const char *dom = (pr.flags & LPCF_SYSTEM) ? "NT AUTHORITY\\" : "PORTALS\\";
        int n = 0;
        for (const char *c = dom; *c; c++) names[i][n++] = (wchar)*c;
        for (const char *c = pr.name; *c && n < 79; c++) names[i][n++] = (wchar)(u8)*c;
        names[i][n] = 0;
        *privs = names[i];
    }
    return S_OK;
}
/* a class's AppID value (AccessPermission / LaunchPermission) as UTF-8; 0 = none */
static int appid_value(const CLSID *clsid, const char *value, char *out, int max)
{
    wchar key[120], g[40], appid[80], v[40], sddl[400];
    static const wchar pre[] = { 'C', 'L', 'S', 'I', 'D', '\\', 0 }, ap[] = { 'A', 'p', 'p', 'I', 'D', 0 }, apk[] = { 'A', 'p', 'p', 'I', 'D', '\\', 0 };
    StringFromGUID2(clsid, g, 40);
    wcpy_(key, pre, 120);
    wcpy_(key + wlen_(key), g, 120 - wlen_(key));
    if (!com_reg_string(key, ap, appid, 80) || !appid[0]) return 0;
    wcpy_(key, apk, 120);
    wcpy_(key + wlen_(key), appid, 120 - wlen_(key));
    int n = 0;
    for (; value[n] && n < 39; n++) v[n] = (wchar)value[n];
    v[n] = 0;
    if (!com_reg_string(key, v, sddl, 400) || !sddl[0]) return 0;
    w2a_(sddl, out, max);
    return 1;
}

static u32 cur_apt_id(void) { return com_apartment_model(current_tid_u()) == 1 ? current_tid_u() : 0; }
static apt *apt_find(u32 id)
{
    for (int i = 0; i < MAXAPTS; i++) if (apts_[i] && apts_[i]->used && apts_[i]->id == id) return apts_[i];
    return NULL;
}
static void apt_port_name(u32 pid, u32 id, char *out) { fmt_snprintf(out, 64, "\\COM\\A-%u-%u", pid, id); }
static u32 WINAPI listener(void *arg);
static void run_item(item *it);
static void apt_run_pending(apt *a);

/* the hidden window of an STA: its message loop runs the queued calls */
typedef struct { u32 size, style; void *proc; int clsx, wndx; void *inst, *icon, *cursor, *brush; const wchar *menu, *name; void *iconsm; } WNDCLASSEXW_;
typedef u64 (WINAPI *wndproc_fn)(void *, u32, u64, u64);
static uptr WINAPI com_wndproc(void *h, u32 msg, uptr wp, uptr lp)
{
    if (msg == 0x0400) { apt *a = apt_find(current_tid_u()); if (a) apt_run_pending(a); return 0; }       /* WM_USER */
    DLLFN(def, "user32.dll", "DefWindowProcW", wndproc_fn);
    return def ? def(h, msg, wp, lp) : 0;
}
static void *make_window(void)
{
    typedef u16 (WINAPI *regc_fn)(const WNDCLASSEXW_ *);
    typedef void *(WINAPI *cw_fn)(u32, const wchar *, const wchar *, u32, int, int, int, int, void *, void *, void *, void *);
    DLLFN(rc, "user32.dll", "RegisterClassExW", regc_fn);
    DLLFN(cw, "user32.dll", "CreateWindowExW", cw_fn);
    if (!rc || !cw) return NULL;
    static int registered;
    static const wchar cls[] = { 'O', 'l', 'e', 'M', 'a', 'i', 'n', 'T', 'h', 'r', 'e', 'a', 'd', 'W', 'n', 'd', 'C', 'l', 'a', 's', 's', 0 };
    if (!registered) {
        WNDCLASSEXW_ wc;
        memset(&wc, 0, sizeof wc);
        wc.size = sizeof wc; wc.proc = (void *)com_wndproc; wc.name = cls;
        rc(&wc);
        registered = 1;
    }
    return cw(0, cls, cls, 0x80000000u, 0, 0, 0, 0, (void *)(s64)-3, NULL, NULL, NULL);       /* WS_POPUP, HWND_MESSAGE */
}

/* A listener blocked in its port is told to leave with a request from its own process. */
static void poke_quit(const char *name)
{
    HANDLE c = NULL;
    req_hdr h;
    u8 rep[16];
    u32 rl;
    memset(&h, 0, sizeof h);
    h.kind = RQ_QUIT;
    if (OUT_HANDLE(&c, KCALL(com_lpc_connect, U(name), U(&wide_), U(0)))) return;
    KCALL(com_lpc_call, U(c), U(&h), U(sizeof h), U(rep), U(sizeof rep), U(&rl));
    sys_close(U(c));
}

/* the calling thread's apartment with its port and listener (made on first use) */
static apt *apt_get(void)
{
    u32 id = cur_apt_id();
    ulock(&com_lk);
    apt *a = apt_find(id);
    if (!a) {
        for (int i = 0; i < MAXAPTS && !a; i++) if (!apts_[i] || (!apts_[i]->used && !apts_[i]->port)) {
            if (!apts_[i]) apts_[i] = proc_alloc(sizeof(apt));
            a = apts_[i];
        }
        if (a) {
            char name[64];
            memset(a, 0, sizeof *a);
            a->id = id; a->model = id ? 1 : 2;
            apt_port_name(my_pid(), id, name);
            if (port_create(name, &a->port)) a = NULL;
            else {
                a->used = 1;
                a->ev = (HANDLE)sys_create_event(0, 0);
                if (id) a->hwnd = make_window();
                HANDLE t = new_thread((void *)listener, a);
                if (t) sys_close(U(t));
                rlog("[com] apartment %s %u of process %u exports objects (port %s%s)\n", id ? "STA" : "MTA", id, my_pid(), name, a->hwnd ? ", message window" : "");
            }
        }
    }
    uunlock(&com_lk);
    return a;
}
/* ole32.c CoUninitialize: the thread's apartment is gone */
void com_apartment_gone(u32 tid)
{
    char name[64];
    ulock(&com_lk);
    apt *a = apt_find(tid);
    void *hwnd = NULL;
    if (a && a->id) { hwnd = a->hwnd; a->hwnd = NULL; a->used = 0; }
    else a = NULL;
    uunlock(&com_lk);
    if (!a) return;
    apt_port_name(my_pid(), tid, name);
    poke_quit(name);                                        /* the listener closes the port: callers get RPC_E_SERVER_DIED */
    if (hwnd) { typedef int (WINAPI *dw_fn)(void *); DLLFN(dw, "user32.dll", "DestroyWindow", dw_fn); if (dw) dw(hwnd); }
}

static stub_t *stub_find(apt *a, u64 oid) { for (int i = 0; i < MAXSTUB; i++) if (a->stubs[i].unk && a->stubs[i].oid == oid) return &a->stubs[i]; return NULL; }
static u32 stub_total(const stub_t *s) { u32 n = s->transit; for (int i = 0; i < MAXCONNREF; i++) n += s->refs[i].n; return n; }
/* change the reference counts of a stub (com_lk held); returns the object to release when it lost its last one */
static IUnknown *stub_adjust(stub_t *s, u64 conn, int dtransit, int dconn)
{
    if (dtransit < 0 && s->transit) s->transit--;
    if (dtransit > 0) s->transit++;
    if (dconn) {
        int k = -1, freeslot = -1;
        for (int i = 0; i < MAXCONNREF; i++) { if (s->refs[i].n && s->refs[i].conn == conn) k = i; if (!s->refs[i].n && freeslot < 0) freeslot = i; }
        if (k < 0 && dconn > 0) k = freeslot;
        if (k >= 0) { if (dconn > 0) { s->refs[k].conn = conn; s->refs[k].n++; } else if (s->refs[k].n) s->refs[k].n--; }
    }
    if (stub_total(s)) return NULL;
    IUnknown *u = s->unk;
    s->unk = NULL;
    return u;
}

/* ==== connections to other apartments ======================================================== */
#define MAXCONN 32
static struct { u32 pid, apt; HANDLE h; } conns[MAXCONN];
static int conn_denied;                                     /* the last connect was refused by the port's access permission */
static HANDLE conn_get(u32 pid, u32 aptid)
{
    HANDLE h = NULL;
    ulock(&com_lk);
    for (int i = 0; i < MAXCONN; i++) if (conns[i].h && conns[i].pid == pid && conns[i].apt == aptid) h = conns[i].h;
    if (!h) {
        char name[64];
        apt_port_name(pid, aptid, name);
        u64 ce = OUT_HANDLE(&h, KCALL(com_lpc_connect, U(name), U(&wide_), U(0)));
        conn_denied = ce == 5;
        if (ce == 0) {
            int put = 0;
            for (int i = 0; i < MAXCONN && !put; i++) if (!conns[i].h) { conns[i].pid = pid; conns[i].apt = aptid; conns[i].h = h; put = 1; }
            if (!put) { sys_close(U(h)); h = NULL; }
        } else h = NULL;
    }
    uunlock(&com_lk);
    return h;
}
static void conn_drop(u32 pid, u32 aptid)
{
    HANDLE h = NULL;
    ulock(&com_lk);
    for (int i = 0; i < MAXCONN; i++) if (conns[i].h && conns[i].pid == pid && conns[i].apt == aptid) { h = conns[i].h; conns[i].h = NULL; }
    uunlock(&com_lk);
    if (h) sys_close(U(h));
}

/* One request to an apartment: the reply (proc_alloc'd, HRESULT first). An STA thread keeps
 * running the calls that arrive for its own apartment while it waits. */
static HRESULT transact(u32 pid, u32 aptid, const u8 *req, u32 len, u8 **reply, u32 *rlen)
{
    HANDLE c = conn_get(pid, aptid);
    *reply = NULL; *rlen = 0;
    if (!c) return conn_denied ? E_ACCESSDENIED : RPC_E_DISCONNECTED;
    u8 *rb = proc_alloc(LPC_MAX_MSG);
    if (!rb) return E_OUTOFMEMORY;
    u32 rl = 0;
    u64 e;
    apt *mine = cur_apt_id() ? apt_find(cur_apt_id()) : NULL;
    if (!mine) e = KCALL(com_lpc_call, U(c), U(req), U(len), U(rb), U(LPC_MAX_MSG), U(&rl));
    else {
        u64 id = 0, ev = sys_create_event(1, 0);
        e = KCALL(com_lpc_send, U(c), U(req), U(len), U(ev), U(&id));
        while (!e) {
            u64 hs[2] = { ev, KA(mine->ev) };
            u64 w = sys_wait(2, hs, 0, 0xFFFFFFFF);
            if (w == 1) { apt_run_pending(mine); continue; }
            if (w != 0) { e = 995; break; }
            e = KCALL(com_lpc_result, U(c), U(id), U(rb), U(LPC_MAX_MSG), U(&rl));
            break;
        }
        sys_close(ev);
    }
    if (e || rl < 8) {
        proc_free(rb);
        if (e == 109 || e == 6) conn_drop(pid, aptid);
        return e == 109 || e == 6 ? RPC_E_SERVER_DIED : RPC_E_DISCONNECTED;
    }
    *reply = rb; *rlen = rl;
    return *(HRESULT *)rb;
}
static HRESULT simple_req(u32 pid, u32 aptid, u32 kind, u64 oid, const IID *iid)
{
    req_hdr h;
    u8 *r; u32 rl;
    memset(&h, 0, sizeof h);
    h.kind = kind; h.oid = oid;
    if (iid) h.iid = *iid;
    HRESULT hr = transact(pid, aptid, (u8 *)&h, sizeof h, &r, &rl);
    if (r) proc_free(r);
    return hr;
}

/* ==== proxy/stub descriptions ================================================================= */
#define MAXPS 64
static struct { IID iid; u32 methods; const void **vtbl; ps_stub_fn stub; } ps_tab[MAXPS];
static int n_ps;
static int ps_find(const IID *iid) { for (int i = 0; i < n_ps; i++) if (guid_eq(&ps_tab[i].iid, iid)) return i; return -1; }

/* ==== proxies ================================================================================= */
struct pmgr;
typedef struct iproxy { const void **vtbl; struct pmgr *mgr; IID iid; struct iproxy *next; } iproxy;
typedef struct pmgr { const void *const *vtbl; u32 refs; u32 pid, apt; u64 oid; iproxy *itfs; struct pmgr *next; } pmgr;
static pmgr *mgrs;

static u32 WINAPI pm_addref(pmgr *m) { return __atomic_add_fetch(&m->refs, 1, __ATOMIC_SEQ_CST); }
static u32 WINAPI pm_release(pmgr *m)
{
    ulock(&com_lk);
    u32 r = --m->refs;
    if (!r) for (pmgr **pp = &mgrs; *pp; pp = &(*pp)->next) if (*pp == m) { *pp = m->next; break; }
    uunlock(&com_lk);
    if (r) return r;
    simple_req(m->pid, m->apt, RQ_RELEASE, m->oid, NULL);    /* our one reference on the server */
    for (iproxy *p = m->itfs; p; ) { iproxy *n = p->next; proc_free(p); p = n; }
    proc_free(m);
    return 0;
}
static HRESULT WINAPI pm_qi(pmgr *m, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (guid_eq(iid, &IID_IUnknown_)) { pm_addref(m); *out = m; return S_OK; }
    if (guid_eq(iid, &IID_PortalsProxy_)) { *out = m; return S_OK; }      /* (private: no reference) */
    ulock(&com_lk);
    iproxy *p = m->itfs;
    while (p && !guid_eq(&p->iid, iid)) p = p->next;
    uunlock(&com_lk);
    if (!p) {
        int k = ps_find(iid);
        if (k < 0) return E_NOINTERFACE;                      /* no proxy/stub for this interface (PortalsRegisterProxyStub) */
        HRESULT hr = simple_req(m->pid, m->apt, RQ_QI, m->oid, iid);
        if (FAILED(hr)) return hr == RPC_E_DISCONNECTED || hr == RPC_E_SERVER_DIED ? hr : E_NOINTERFACE;
        p = proc_alloc(sizeof *p);
        if (!p) return E_OUTOFMEMORY;
        p->vtbl = ps_tab[k].vtbl; p->mgr = m; p->iid = *iid;
        ulock(&com_lk);
        p->next = m->itfs; m->itfs = p;
        uunlock(&com_lk);
    }
    pm_addref(m);
    *out = p;
    return S_OK;
}
static const void *const pmgr_vtbl[] = { pm_qi, pm_addref, pm_release };
static HRESULT WINAPI ip_qi(iproxy *p, const IID *iid, void **out) { return pm_qi(p->mgr, iid, out); }
static u32 WINAPI ip_addref(iproxy *p) { return pm_addref(p->mgr); }
static u32 WINAPI ip_release(iproxy *p) { return pm_release(p->mgr); }

/* PortalsProxyCall: a proxy method sends its packed arguments and gets the packed results */
static HRESULT WINAPI PortalsProxyCall(void *this_, u32 method, PORTALS_BUF *in, PORTALS_BUF *out)
{
    iproxy *p = this_;
    if (in && in->err) return in->err;
    u32 n = in ? in->len : 0;
    u8 *req = proc_alloc(sizeof(req_hdr) + n), *reply;
    u32 rl;
    if (!req) return E_OUTOFMEMORY;
    req_hdr *h = (req_hdr *)req;
    h->kind = RQ_CALL; h->method = method; h->oid = p->mgr->oid; h->iid = p->iid;
    if (n) memcpy(req + sizeof *h, in->data, n);
    HRESULT hr = transact(p->mgr->pid, p->mgr->apt, req, (u32)sizeof *h + n, &reply, &rl);
    proc_free(req);
    if (out) {
        PortalsBufFree(out);
        if (reply && rl > 8) PortalsBufWrite(out, reply + 8, rl - 8);
    }
    if (reply) proc_free(reply);
    return hr;
}
static HRESULT WINAPI PortalsRegisterProxyStub(const IID *iid, const PORTALS_PS *ps)
{
    if (!iid || !ps || ps->cbSize < sizeof *ps || ps->methods < 3 || ps->methods > 1024 || !ps->proxy_vtbl || !ps->stub) return E_INVALIDARG;
    const void **vt = proc_alloc(ps->methods * sizeof(void *));
    if (!vt) return E_OUTOFMEMORY;
    memcpy(vt, ps->proxy_vtbl, ps->methods * sizeof(void *));
    vt[0] = ip_qi; vt[1] = ip_addref; vt[2] = ip_release;    /* IUnknown is ours */
    ulock(&com_lk);
    int k = ps_find(iid);
    if (k < 0 && n_ps < MAXPS) k = n_ps++;
    if (k >= 0) { ps_tab[k].iid = *iid; ps_tab[k].methods = ps->methods; ps_tab[k].vtbl = vt; ps_tab[k].stub = ps->stub; }
    uunlock(&com_lk);
    return k < 0 ? E_OUTOFMEMORY : S_OK;
}

/* ==== marshaling an interface pointer ========================================================== */
static void ps_builtin(void);
static HRESULT marshal_ref(const IID *iid, IUnknown *unk, OBJREF_ *ref)
{
    ps_builtin();
    memset(ref, 0, sizeof *ref);
    ref->magic = OBJREF_MAGIC; ref->iid = *iid;
    pmgr *m = NULL;
    if (unk->lpVtbl->QueryInterface(unk, &IID_PortalsProxy_, (void **)&m) == S_OK && m) {    /* a proxy: hand on the original */
        IUnknown *chk = NULL;
        HRESULT hr = pm_qi(m, iid, (void **)&chk);
        if (FAILED(hr)) return hr;
        pm_release(m);
        hr = simple_req(m->pid, m->apt, RQ_ADDTRANSIT, m->oid, NULL);
        if (FAILED(hr)) return hr;
        ref->pid = m->pid; ref->apt = m->apt; ref->oid = m->oid;
        return S_OK;
    }
    IUnknown *itf = NULL, *id = NULL;
    HRESULT hr = unk->lpVtbl->QueryInterface(unk, iid, (void **)&itf);
    if (FAILED(hr)) return hr;
    itf->lpVtbl->Release(itf);
    if (FAILED(unk->lpVtbl->QueryInterface(unk, &IID_IUnknown_, (void **)&id))) return E_NOINTERFACE;
    apt *a = apt_get();
    if (!a) { id->lpVtbl->Release(id); return E_OUTOFMEMORY; }
    ulock(&com_lk);
    stub_t *s = NULL;
    for (int i = 0; i < MAXSTUB; i++) if (a->stubs[i].unk == id) s = &a->stubs[i];
    if (!s) for (int i = 0; i < MAXSTUB && !s; i++) if (!a->stubs[i].unk) {
        s = &a->stubs[i];
        memset(s, 0, sizeof *s);
        s->unk = id; s->oid = new_oid();
        id->lpVtbl->AddRef(id);                              /* the stub's reference, while anyone outside has one */
    }
    if (s) { s->transit++; ref->oid = s->oid; }
    uunlock(&com_lk);
    id->lpVtbl->Release(id);
    if (!s) return E_OUTOFMEMORY;
    ref->pid = my_pid(); ref->apt = a->id;
    return S_OK;
}
static HRESULT unmarshal_ref(const OBJREF_ *ref, const IID *iid, void **out)
{
    ps_builtin();
    *out = NULL;
    if (ref->magic != OBJREF_MAGIC) return E_INVALIDARG;
    if (!iid) iid = &ref->iid;
    if (ref->pid == my_pid() && ref->apt == cur_apt_id()) {           /* our own apartment: the object itself */
        ulock(&com_lk);
        apt *a = apt_find(ref->apt);
        stub_t *s = a ? stub_find(a, ref->oid) : NULL;
        IUnknown *u = s ? s->unk : NULL, *drop = NULL;
        if (u) { u->lpVtbl->AddRef(u); drop = stub_adjust(s, 0, -1, 0); }
        uunlock(&com_lk);
        if (!u) return CO_E_OBJNOTCONNECTED;
        HRESULT hr = u->lpVtbl->QueryInterface(u, iid, out);
        u->lpVtbl->Release(u);
        if (drop) drop->lpVtbl->Release(drop);
        return hr;
    }
    ulock(&com_lk);
    pmgr *m = mgrs;
    while (m && !(m->pid == ref->pid && m->apt == ref->apt && m->oid == ref->oid)) m = m->next;
    int existed = m != NULL;
    if (m) m->refs++;
    else if ((m = proc_alloc(sizeof *m))) {
        memset(m, 0, sizeof *m);
        m->vtbl = pmgr_vtbl; m->refs = 1; m->pid = ref->pid; m->apt = ref->apt; m->oid = ref->oid;
        m->next = mgrs; mgrs = m;
    }
    uunlock(&com_lk);
    if (!m) return E_OUTOFMEMORY;
    /* the reference that travelled becomes this client's one reference (or is given back) */
    HRESULT hr = simple_req(ref->pid, ref->apt, existed ? RQ_DROPTRANSIT : RQ_CLAIM, ref->oid, NULL);
    if (FAILED(hr) && !existed) {
        ulock(&com_lk);
        for (pmgr **pp = &mgrs; *pp; pp = &(*pp)->next) if (*pp == m) { *pp = m->next; break; }
        uunlock(&com_lk);
        proc_free(m);
        return hr;
    }
    hr = pm_qi(m, iid, out);
    pm_release(m);
    return hr;
}
static void WINAPI PortalsBufWriteInterface(PORTALS_BUF *b, const IID *iid, IUnknown *unk)
{
    OBJREF_ ref;
    if (!unk) { put32(b, 0); return; }
    HRESULT hr = marshal_ref(iid, unk, &ref);
    if (FAILED(hr)) { b->err = hr; return; }
    put32(b, 1);
    PortalsBufWrite(b, &ref, sizeof ref);
}
static HRESULT WINAPI PortalsBufReadInterface(PORTALS_BUF *b, const IID *iid, void **out)
{
    OBJREF_ ref;
    *out = NULL;
    if (!get32(b)) return b->err ? b->err : S_OK;
    PortalsBufRead(b, &ref, sizeof ref);
    if (b->err) return b->err;
    HRESULT hr = unmarshal_ref(&ref, iid, out);
    if (FAILED(hr)) b->err = hr;
    return hr;
}

/* ---- VARIANTs --------------------------------------------------------------------------------- */
typedef struct { u16 vt, r1, r2, r3; union { s64 i8; u64 u8_; double r8; float r4; s32 i4; s16 i2; wchar *bstr; IUnknown *unk; void *p; } v; PAD64(e1) PAD64(e2) } VARIANT_;
static void WINAPI PortalsBufWriteVariant(PORTALS_BUF *b, const VARIANT_ *v)
{
    u16 vt = v ? v->vt : 0;
    PortalsBufWrite(b, &vt, 2);
    switch (vt) {
    case 0: case 1: break;                                    /* VT_EMPTY, VT_NULL */
    case 8: PortalsBufWriteBSTR(b, v->v.bstr); break;
    case 9: PortalsBufWriteInterface(b, &IID_IDispatch_, v->v.unk); break;
    case 13: PortalsBufWriteInterface(b, &IID_IUnknown_, v->v.unk); break;
    case 2: case 3: case 4: case 5: case 6: case 7: case 10: case 11: case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23:
        PortalsBufWrite(b, &v->v, 8);
        break;
    default: b->err = DISP_E_BADVARTYPE; break;               /* arrays, by-reference values, records: not yet */
    }
}
static void WINAPI PortalsBufReadVariant(PORTALS_BUF *b, VARIANT_ *v)
{
    memset(v, 0, sizeof *v);
    u16 vt = 0;
    PortalsBufRead(b, &vt, 2);
    switch (vt) {
    case 0: case 1: break;
    case 8: v->v.bstr = PortalsBufReadBSTR(b); break;
    case 9: PortalsBufReadInterface(b, &IID_IDispatch_, (void **)&v->v.unk); break;
    case 13: PortalsBufReadInterface(b, &IID_IUnknown_, (void **)&v->v.unk); break;
    default: PortalsBufRead(b, &v->v, 8); break;
    }
    if (!b->err) v->vt = vt;
}
static void variant_clear(VARIANT_ *v)
{
    if (v->vt == 8) bstr_free(v->v.bstr);
    else if ((v->vt == 9 || v->vt == 13) && v->v.unk) v->v.unk->lpVtbl->Release(v->v.unk);
    memset(v, 0, sizeof *v);
}

/* ==== built-in proxies and stubs: IClassFactory, IDispatch ================================= */
static HRESULT WINAPI cfp_create(void *this_, IUnknown *outer, const IID *iid, void **out)
{
    PORTALS_BUF in, o;
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    PortalsBufInit(&in); PortalsBufInit(&o);
    PortalsBufWrite(&in, iid, sizeof *iid);
    HRESULT hr = PortalsProxyCall(this_, 3, &in, &o);
    if (SUCCEEDED(hr)) { HRESULT h2 = PortalsBufReadInterface(&o, iid, out); if (FAILED(h2)) hr = h2; }
    PortalsBufFree(&in); PortalsBufFree(&o);
    return hr;
}
static HRESULT WINAPI cfp_lock(void *this_, int lock)
{
    PORTALS_BUF in;
    PortalsBufInit(&in);
    put32(&in, (u32)lock);
    HRESULT hr = PortalsProxyCall(this_, 4, &in, NULL);
    PortalsBufFree(&in);
    return hr;
}
static HRESULT WINAPI cf_stub(IUnknown *itf, u32 method, PORTALS_BUF *in, PORTALS_BUF *out)
{
    IClassFactory *cf = (IClassFactory *)itf;
    if (method == 3) {
        IID iid;
        IUnknown *obj = NULL;
        PortalsBufRead(in, &iid, sizeof iid);
        if (in->err) return in->err;
        HRESULT hr = cf->lpVtbl->CreateInstance(cf, NULL, &iid, (void **)&obj);
        if (SUCCEEDED(hr)) { PortalsBufWriteInterface(out, &iid, obj); if (obj) obj->lpVtbl->Release(obj); if (out->err) hr = out->err; }
        return hr;
    }
    if (method == 4) return cf->lpVtbl->LockServer(cf, (int)get32(in));
    return E_NOTIMPL;
}

typedef struct { VARIANT_ *args; s32 *named; u32 cargs, cnamed; } DISPPARAMS_;
typedef struct { u16 code, res; PAD64(pad) wchar *source, *desc, *help; u32 helpctx; PAD64(pad2) void *r, *deferred; HRESULT scode; PAD64(pad3) } EXCEPINFO_;
typedef struct IDispatch_ IDispatch_;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(IDispatch_ *, const IID *, void **);
    u32 (WINAPI *AddRef)(IDispatch_ *);
    u32 (WINAPI *Release)(IDispatch_ *);
    HRESULT (WINAPI *GetTypeInfoCount)(IDispatch_ *, u32 *);
    HRESULT (WINAPI *GetTypeInfo)(IDispatch_ *, u32, u32, void **);
    HRESULT (WINAPI *GetIDsOfNames)(IDispatch_ *, const IID *, wchar **, u32, u32, s32 *);
    HRESULT (WINAPI *Invoke)(IDispatch_ *, s32, const IID *, u32, u16, DISPPARAMS_ *, VARIANT_ *, EXCEPINFO_ *, u32 *);
} IDispatchVtbl_;
struct IDispatch_ { const IDispatchVtbl_ *lpVtbl; };

static HRESULT WINAPI dp_count(void *this_, u32 *n)
{
    PORTALS_BUF o;
    PortalsBufInit(&o);
    HRESULT hr = PortalsProxyCall(this_, 3, NULL, &o);
    if (n) *n = SUCCEEDED(hr) ? get32(&o) : 0;
    PortalsBufFree(&o);
    return hr;
}
static HRESULT WINAPI dp_typeinfo(void *this_, u32 i, u32 lcid, void **out) { (void)this_; (void)i; (void)lcid; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI dp_ids(void *this_, const IID *riid, wchar **names, u32 n, u32 lcid, s32 *ids)
{
    (void)riid;
    PORTALS_BUF in, o;
    if (!names || !ids || !n) return E_INVALIDARG;
    PortalsBufInit(&in); PortalsBufInit(&o);
    put32(&in, n); put32(&in, lcid);
    for (u32 i = 0; i < n; i++) put_wstr(&in, names[i]);
    HRESULT hr = PortalsProxyCall(this_, 5, &in, &o);
    for (u32 i = 0; i < n; i++) ids[i] = o.len >= 4 * (i + 1) ? (s32)get32(&o) : -1;
    PortalsBufFree(&in); PortalsBufFree(&o);
    return hr;
}
static HRESULT WINAPI dp_invoke(void *this_, s32 id, const IID *riid, u32 lcid, u16 flags, DISPPARAMS_ *dp, VARIANT_ *res, EXCEPINFO_ *ei, u32 *argerr)
{
    (void)riid;
    PORTALS_BUF in, o;
    PortalsBufInit(&in); PortalsBufInit(&o);
    u32 ca = dp ? dp->cargs : 0, cn = dp ? dp->cnamed : 0;
    put32(&in, (u32)id); put32(&in, lcid); put32(&in, flags); put32(&in, ca); put32(&in, cn); put32(&in, res != NULL);
    for (u32 i = 0; i < ca; i++) PortalsBufWriteVariant(&in, &dp->args[i]);
    for (u32 i = 0; i < cn; i++) put32(&in, (u32)dp->named[i]);
    if (in.err) { HRESULT e = in.err; PortalsBufFree(&in); return e; }
    HRESULT hr = PortalsProxyCall(this_, 6, &in, &o);
    if (res) memset(res, 0, sizeof *res);
    if (ei) memset(ei, 0, sizeof *ei);
    if (o.len) {
        VARIANT_ v;
        PortalsBufReadVariant(&o, &v);
        if (res) *res = v; else variant_clear(&v);
        u32 ae = get32(&o);
        if (argerr) *argerr = ae;
        if (get32(&o)) {                                      /* exception information */
            u16 code; HRESULT sc;
            PortalsBufRead(&o, &code, 2);
            PortalsBufRead(&o, &sc, 4);
            wchar *src = PortalsBufReadBSTR(&o), *desc = PortalsBufReadBSTR(&o);
            if (ei) { ei->code = code; ei->scode = sc; ei->source = src; ei->desc = desc; } else { bstr_free(src); bstr_free(desc); }
        }
        if (o.err && SUCCEEDED(hr)) hr = o.err;
    }
    PortalsBufFree(&in); PortalsBufFree(&o);
    return hr;
}
static HRESULT WINAPI disp_stub(IUnknown *itf, u32 method, PORTALS_BUF *in, PORTALS_BUF *out)
{
    IDispatch_ *d = (IDispatch_ *)itf;
    if (method == 3) { u32 n = 0; HRESULT hr = d->lpVtbl->GetTypeInfoCount(d, &n); put32(out, n); return hr; }
    if (method == 5) {
        u32 n = get32(in), lcid = get32(in);
        if (n > 64) return E_INVALIDARG;
        wchar *names[64];
        s32 ids[64];
        for (u32 i = 0; i < n; i++) { names[i] = get_wstr(in); ids[i] = -1; }
        static const GUID nul;
        HRESULT hr = in->err ? in->err : d->lpVtbl->GetIDsOfNames(d, &nul, names, n, lcid, ids);
        for (u32 i = 0; i < n; i++) { put32(out, (u32)ids[i]); if (names[i]) proc_free(names[i]); }
        return hr;
    }
    if (method == 6) {
        s32 id = (s32)get32(in);
        u32 lcid = get32(in), flags = get32(in), ca = get32(in), cn = get32(in), want = get32(in);
        if (ca > 64 || cn > ca) return E_INVALIDARG;
        VARIANT_ args[64], res;
        s32 named[64];
        DISPPARAMS_ dp = { args, named, ca, cn };
        EXCEPINFO_ ei;
        u32 argerr = 0;
        static const GUID nul;
        memset(args, 0, sizeof args); memset(&res, 0, sizeof res); memset(&ei, 0, sizeof ei);
        for (u32 i = 0; i < ca; i++) PortalsBufReadVariant(in, &args[i]);
        for (u32 i = 0; i < cn; i++) named[i] = (s32)get32(in);
        HRESULT hr = in->err ? in->err : d->lpVtbl->Invoke(d, id, &nul, lcid, (u16)flags, &dp, want ? &res : NULL, &ei, &argerr);
        PortalsBufWriteVariant(out, &res);
        if (out->err) { hr = out->err; out->err = 0; out->len = 0; VARIANT_ e; memset(&e, 0, sizeof e); PortalsBufWriteVariant(out, &e); }
        put32(out, argerr);
        put32(out, hr == DISP_E_EXCEPTION);
        if (hr == DISP_E_EXCEPTION) {
            PortalsBufWrite(out, &ei.code, 2); PortalsBufWrite(out, &ei.scode, 4);
            PortalsBufWriteBSTR(out, ei.source); PortalsBufWriteBSTR(out, ei.desc);
        }
        bstr_free(ei.source); bstr_free(ei.desc); bstr_free(ei.help);
        for (u32 i = 0; i < ca; i++) variant_clear(&args[i]);
        variant_clear(&res);
        return hr;
    }
    return E_NOTIMPL;
}
static void ps_builtin(void)
{
    static int done;
    if (done) return;
    done = 1;
    static const void *const cf_vt[] = { NULL, NULL, NULL, cfp_create, cfp_lock };
    static const void *const disp_vt[] = { NULL, NULL, NULL, dp_count, dp_typeinfo, dp_ids, dp_invoke };
    PORTALS_PS a = { sizeof a, 5, cf_vt, cf_stub }, b = { sizeof b, 7, disp_vt, disp_stub };
    PortalsRegisterProxyStub(&IID_IClassFactory_, &a);
    PortalsRegisterProxyStub(&IID_IDispatch_, &b);
}

/* ==== the server side: requests for an apartment =============================================== */
static void reply_hr(apt *a, u64 id, HRESULT hr, const PORTALS_BUF *out)
{
    u32 n = out && !out->err ? out->len : 0;
    u8 *r = proc_alloc(8 + n);
    if (!r) return;
    *(HRESULT *)r = hr; *(u32 *)(r + 4) = 0;
    if (n) memcpy(r + 8, out->data, n);
    KCALL(com_lpc_reply, U(a->port), U(id), U(r), U(8 + n));
    proc_free(r);
}
static void run_item(item *it)
{
    apt *a = it->apt;
    IUnknown *drop = NULL;
    if (it->m.type == LPC_CLOSED) {                           /* a client went away: its references go */
        IUnknown *gone[64];
        int n = 0;
        ulock(&com_lk);
        for (int i = 0; i < MAXSTUB && n < 64; i++) {
            stub_t *s = &a->stubs[i];
            if (!s->unk) continue;
            for (int k = 0; k < MAXCONNREF; k++) if (s->refs[k].n && s->refs[k].conn == it->m.conn) s->refs[k].n = 0;
            if (!stub_total(s)) { gone[n++] = s->unk; s->unk = NULL; }
        }
        uunlock(&com_lk);
        if (n) rlog("[com] a client of process %u went away: %d object(s) released\n", my_pid(), n);
        for (int i = 0; i < n; i++) gone[i]->lpVtbl->Release(gone[i]);
    } else if (it->m.type == LPC_REQUEST && it->m.pid != my_pid() && KCALL(com_lpc_check, U(a->port), U(it->m.conn))) {
        /* the caller's token against the access permission, again at every call */
        rlog("[com] call from process %u refused: access denied\n", it->m.pid);
        reply_hr(a, it->m.id, E_ACCESSDENIED, NULL);
    } else if (it->m.len >= sizeof(req_hdr)) {
        req_hdr *h = (req_hdr *)it->data;
        int slot = -1;
        ulock(&com_lk);
        for (int i = 0; i < MAXCALLS && slot < 0; i++) if (!calls[i].tid) { slot = i; calls[i].tid = current_tid_u(); calls[i].port = a->port; calls[i].conn = it->m.conn; calls[i].imp = 0; }
        uunlock(&com_lk);
        ulock(&com_lk);
        stub_t *s = stub_find(a, h->oid);
        IUnknown *obj = s ? s->unk : NULL;
        if (obj) obj->lpVtbl->AddRef(obj);
        if (s && h->kind == RQ_ADDTRANSIT) stub_adjust(s, 0, 1, 0);
        if (s && h->kind == RQ_DROPTRANSIT) drop = stub_adjust(s, 0, -1, 0);
        if (s && h->kind == RQ_CLAIM) drop = stub_adjust(s, it->m.conn, -1, 1);
        if (s && h->kind == RQ_RELEASE) drop = stub_adjust(s, it->m.conn, 0, -1);
        uunlock(&com_lk);
        HRESULT hr = S_OK;
        PORTALS_BUF in, out;
        PortalsBufInit(&out);
        if (!obj) hr = RPC_E_DISCONNECTED;
        else if (h->kind == RQ_QI) {
            IUnknown *t = NULL;
            hr = ps_find(&h->iid) < 0 ? E_NOINTERFACE : obj->lpVtbl->QueryInterface(obj, &h->iid, (void **)&t);
            if (SUCCEEDED(hr) && t) t->lpVtbl->Release(t);
        } else if (h->kind == RQ_CALL) {
            int k = ps_find(&h->iid);
            IUnknown *itf = NULL;
            if (k < 0 || h->method < 3 || h->method >= ps_tab[k].methods) hr = E_NOINTERFACE;
            else hr = obj->lpVtbl->QueryInterface(obj, &h->iid, (void **)&itf);
            if (SUCCEEDED(hr) && itf) {
                in.data = it->data + sizeof *h; in.len = it->m.len - (u32)sizeof *h; in.cap = 0; in.pos = 0; in.err = 0;
                hr = ps_tab[k].stub(itf, h->method, &in, &out);
                itf->lpVtbl->Release(itf);
            }
        }
        if (slot >= 0) { if (calls[slot].imp) KCALL(com_thread_token, 0, 0); calls[slot].tid = 0; }   /* the call is over: never keep the client's token */
        reply_hr(a, it->m.id, hr, &out);
        PortalsBufFree(&out);
        if (obj) obj->lpVtbl->Release(obj);
        if (drop) drop->lpVtbl->Release(drop);
    } else if (it->m.type == LPC_REQUEST) reply_hr(a, it->m.id, E_INVALIDARG, NULL);
    if (it->data) proc_free(it->data);
    proc_free(it);
}
static void apt_run_pending(apt *a)
{
    for (;;) {
        ulock(&com_lk);
        item *it = a->head;
        if (it) { a->head = it->next; if (!a->head) a->tail = NULL; }
        uunlock(&com_lk);
        if (!it) return;
        run_item(it);
    }
}
static u32 WINAPI worker(void *arg) { run_item(arg); return 0; }
static u32 WINAPI listener(void *arg)
{
    apt *a = arg;
    HANDLE port = a->port;
    typedef int (WINAPI *post_fn)(void *, u32, u64, u64);
    for (;;) {
        item *it = proc_alloc(sizeof *it);
        u8 *buf = proc_alloc(LPC_MAX_MSG);
        if (!it || !buf) return 1;
        memset(it, 0, sizeof *it);
        u64 e = KCALL(com_lpc_receive, U(port), U(&it->m), U(buf), U(LPC_MAX_MSG), U(0xFFFFFFFF));
        if (e) { proc_free(it); proc_free(buf); return 0; }
        if (it->m.type == LPC_REQUEST && it->m.pid == my_pid() && it->m.len >= sizeof(req_hdr) && ((req_hdr *)buf)->kind == RQ_QUIT) {
            u64 z[2] = { 0, 0 };                              /* the apartment is gone (CoUninitialize) */
            KCALL(com_lpc_reply, U(port), U(it->m.id), U(z), U(8));
            proc_free(it); proc_free(buf);
            ulock(&com_lk);
            HANDLE ev = a->ev;
            a->ev = NULL; a->port = NULL;
            for (int i = 0; i < MAXSTUB; i++) a->stubs[i].unk = NULL;       /* (objects of a dead apartment are not released) */
            uunlock(&com_lk);
            sys_close(U(port));
            if (ev) sys_close(U(ev));
            return 0;
        }
        it->apt = a;
        it->data = it->m.len ? proc_realloc(buf, it->m.len) : NULL;
        if (!it->m.len) proc_free(buf);
        if (a->model == 2) {                                  /* MTA: any thread will do */
            HANDLE t = new_thread((void *)worker, it);
            if (t) sys_close(U(t)); else run_item(it);
        } else {                                              /* STA: its own thread, through its queue */
            ulock(&com_lk);
            if (a->tail) a->tail->next = it; else a->head = it;
            a->tail = it;
            uunlock(&com_lk);
            sys_event_op(U(a->ev), 0);
            if (a->hwnd) { DLLFN(pm, "user32.dll", "PostMessageW", post_fn); if (pm) pm(a->hwnd, 0x0400, 0, 0); }
        }
    }
}

/* ==== the API ==================================================================================== */
typedef struct { const struct { void *qi, *addref, *release; HRESULT (WINAPI *Read)(void *, void *, u32, u32 *);
                 HRESULT (WINAPI *Write)(void *, const void *, u32, u32 *); HRESULT (WINAPI *Seek)(void *, s64, u32, u64 *); } *v; } IStream_;
HRESULT WINAPI com_CoMarshalInterface(void *stm, const IID *iid, IUnknown *unk, u32 ctx, void *pv, u32 flags)
{
    (void)ctx; (void)pv; (void)flags;
    IStream_ *s = stm;
    OBJREF_ ref;
    if (!s || !iid || !unk) return E_INVALIDARG;
    HRESULT hr = marshal_ref(iid, unk, &ref);
    if (FAILED(hr)) return hr;
    return s->v->Write(s, &ref, sizeof ref, NULL);
}
HRESULT WINAPI com_CoUnmarshalInterface(void *stm, const IID *iid, void **out)
{
    IStream_ *s = stm;
    OBJREF_ ref;
    u32 got = 0;
    if (!s || !out) return E_INVALIDARG;
    *out = NULL;
    HRESULT hr = s->v->Read(s, &ref, sizeof ref, &got);
    if (FAILED(hr) || got != sizeof ref) return FAILED(hr) ? hr : (HRESULT)0x8003001E;      /* STG_E_READFAULT */
    return unmarshal_ref(&ref, iid, out);
}
HRESULT WINAPI com_CoReleaseMarshalData(void *stm)
{
    IStream_ *s = stm;
    OBJREF_ ref;
    u32 got = 0;
    if (!s) return E_INVALIDARG;
    if (FAILED(s->v->Read(s, &ref, sizeof ref, &got)) || got != sizeof ref || ref.magic != OBJREF_MAGIC) return E_INVALIDARG;
    if (ref.pid == my_pid() && ref.apt == cur_apt_id()) {
        ulock(&com_lk);
        apt *a = apt_find(ref.apt);
        stub_t *st = a ? stub_find(a, ref.oid) : NULL;
        IUnknown *drop = st ? stub_adjust(st, 0, -1, 0) : NULL;
        uunlock(&com_lk);
        if (drop) drop->lpVtbl->Release(drop);
        return S_OK;
    }
    return simple_req(ref.pid, ref.apt, RQ_DROPTRANSIT, ref.oid, NULL);
}
typedef HRESULT (WINAPI *mkstream_fn)(void *, BOOL, void **);
HRESULT WINAPI com_CoMarshalInterThread(const IID *iid, IUnknown *unk, void **out)
{
    DLLFN(mk, "ole32.dll", "CreateStreamOnHGlobal", mkstream_fn);
    IStream_ *s = NULL;
    if (!unk || !out || !iid) return E_INVALIDARG;
    *out = NULL;
    HRESULT hr = mk ? mk(NULL, TRUE, (void **)&s) : E_FAIL;
    if (FAILED(hr)) return hr;
    hr = com_CoMarshalInterface(s, iid, unk, 3, NULL, 0);
    if (SUCCEEDED(hr)) hr = s->v->Seek(s, 0, 0, NULL);
    if (FAILED(hr)) { ((IUnknown *)s)->lpVtbl->Release((IUnknown *)s); return hr; }
    *out = s;
    return S_OK;
}
HRESULT WINAPI com_CoGetInterfaceAndReleaseStream(void *stm, const IID *iid, void **out)
{
    if (!stm || !out) return E_INVALIDARG;
    HRESULT hr = com_CoUnmarshalInterface(stm, iid, out);
    ((IUnknown *)stm)->lpVtbl->Release((IUnknown *)stm);
    return hr;
}
/* waits like WaitForMultipleObjects while the calls for this STA keep running */
HRESULT WINAPI com_CoWaitForMultipleHandles(u32 flags, u32 ms, u32 n, void *const *h, u32 *index)
{
    if (!index || !h || !n || n > 62) return E_INVALIDARG;
    apt *mine = cur_apt_id() ? apt_find(cur_apt_id()) : NULL;
    u64 hs[64], start = tick_ms();
    for (u32 i = 0; i < n; i++) hs[i] = KA(h[i]);
    for (;;) {
        u32 left = ms;
        if (ms != 0xFFFFFFFF) { u64 el = tick_ms() - start; left = el >= ms ? 0 : (u32)(ms - el); }
        u64 w;
        if (mine && !(flags & 1)) { hs[n] = KA(mine->ev); w = sys_wait(n + 1, hs, 0, left); }
        else if (mine) {                                      /* COWAIT_WAITALL: poll, the queue in between */
            w = sys_wait(n, hs, 1, left < 50 ? left : 50);
            if (w == 0x102 && left > 50) { apt_run_pending(mine); continue; }
        } else w = sys_wait(n, hs, (flags & 1) != 0, left);
        if (mine && !(flags & 1) && w == n) { apt_run_pending(mine); continue; }
        if (w == 0x102) return RPC_S_CALLPENDING;
        if (w == 0xFFFFFFFF) return E_INVALIDARG;
        *index = (u32)w;
        return S_OK;
    }
}

/* ---- classes of local servers ----------------------------------------------------------------- */
#define MAXLOCAL 16
static struct lreg { int used; u32 cookie, flags, apt; CLSID clsid; IUnknown *obj; HANDLE port; int live; } lregs[MAXLOCAL];
static void class_port_name(const CLSID *c, char *out)
{
    wchar g[40]; char a[40];
    StringFromGUID2(c, g, 40); w2a_(g, a, 40);
    fmt_snprintf(out, 80, "\\COM\\CLS-%s", a);
}
static u32 WINAPI class_listener(void *arg)
{
    struct lreg *r = arg;
    HANDLE port = r->port;
    u8 *buf = proc_alloc(4096);
    for (;;) {
        lpc_msg m;
        if (!buf || KCALL(com_lpc_receive, U(port), U(&m), U(buf), U(4096), U(0xFFFFFFFF))) break;
        if (m.type != LPC_REQUEST) continue;
        req_hdr *h = (req_hdr *)buf;
        if (m.pid == my_pid() && m.len >= sizeof *h && h->kind == RQ_QUIT) {      /* CoRevokeClassObject */
            u64 z = 0;
            KCALL(com_lpc_reply, U(port), U(m.id), U(&z), U(8));
            r->port = NULL;
            break;
        }
        u8 rep[8 + sizeof(OBJREF_)];
        HRESULT hr = E_INVALIDARG;
        memset(rep, 0, sizeof rep);
        if (m.len >= sizeof *h && h->kind == RQ_GETCLASS && r->used) {
            /* the reference names the apartment that registered the class: calls run there */
            ps_builtin();
            IUnknown *id = NULL;
            hr = ps_find(&h->iid) < 0 && !guid_eq(&h->iid, &IID_IUnknown_) ? E_NOINTERFACE : r->obj->lpVtbl->QueryInterface(r->obj, &IID_IUnknown_, (void **)&id);
            if (SUCCEEDED(hr)) {
                OBJREF_ *ref = (OBJREF_ *)(rep + 8);
                ulock(&com_lk);
                apt *a = apt_find(r->apt);
                stub_t *s = NULL;
                for (int i = 0; a && i < MAXSTUB; i++) if (a->stubs[i].unk == id) s = &a->stubs[i];
                if (a && !s) for (int i = 0; i < MAXSTUB && !s; i++) if (!a->stubs[i].unk) {
                    s = &a->stubs[i];
                    memset(s, 0, sizeof *s);
                    s->unk = id; s->oid = new_oid();
                    id->lpVtbl->AddRef(id);
                }
                if (s) { s->transit++; ref->magic = OBJREF_MAGIC; ref->pid = my_pid(); ref->apt = r->apt; ref->oid = s->oid; ref->iid = h->iid; }
                uunlock(&com_lk);
                id->lpVtbl->Release(id);
                if (!s) hr = RPC_E_DISCONNECTED;
            }
        }
        *(HRESULT *)rep = hr;
        KCALL(com_lpc_reply, U(port), U(m.id), U(rep), U(sizeof rep));
        if (SUCCEEDED(hr) && (r->flags & 3) == 0) {           /* REGCLS_SINGLEUSE: one client, then the class is gone */
            r->live = 0; r->port = NULL;
            break;
        }
    }
    sys_close(U(port));
    if (buf) proc_free(buf);
    return 0;
}
static HRESULT publish(struct lreg *r)
{
    char name[80];
    HANDLE port = NULL;
    class_port_name(&r->clsid, name);
    if (port_create(name, &port)) return (HRESULT)0x80004015;      /* CO_E_WRONG_SERVER_IDENTITY-ish: someone else serves it */
    r->port = port; r->live = 1;
    HANDLE t = new_thread((void *)class_listener, r);
    if (t) sys_close(U(t));
    rlog("[com] class %s: local server registered by process %u (%s)\n", name + 9, my_pid(), (r->flags & 3) ? "multiple use" : "single use");
    return S_OK;
}
/* ole32.c CoRegisterClassObject with CLSCTX_LOCAL_SERVER (the cookie is ole32's) */
HRESULT com_register_local(const CLSID *clsid, IUnknown *obj, u32 flags, u32 cookie)
{
    if (!acc_sdlen && !acc_sddl[0] && appid_value(clsid, "AccessPermission", acc_sddl, sizeof acc_sddl))   /* before the ports are made */
        rlog("[com] access permission of the class's AppID: %s\n", acc_sddl);
    apt *a = apt_get();
    if (!a) return E_OUTOFMEMORY;
    struct lreg *r = NULL;
    ulock(&com_lk);
    for (int i = 0; i < MAXLOCAL && !r; i++) if (!lregs[i].used && !lregs[i].port) r = &lregs[i];
    if (r) { memset(r, 0, sizeof *r); r->used = 1; r->cookie = cookie; r->flags = flags; r->apt = a->id; r->clsid = *clsid; r->obj = obj; }
    uunlock(&com_lk);
    if (!r) return E_OUTOFMEMORY;
    obj->lpVtbl->AddRef(obj);
    if (flags & 4) return S_OK;                               /* REGCLS_SUSPENDED: until CoResumeClassObjects */
    return publish(r);
}
void com_revoke_local(u32 cookie)
{
    for (int i = 0; i < MAXLOCAL; i++) {
        struct lreg *r = &lregs[i];
        if (!r->used || r->cookie != cookie) continue;
        IUnknown *o = r->obj;
        int live = r->live;
        r->used = 0; r->live = 0;
        if (live) { char name[80]; class_port_name(&r->clsid, name); poke_quit(name); }      /* its listener closes the port */
        if (o) o->lpVtbl->Release(o);
    }
}
HRESULT com_resume_classes(void)
{
    HRESULT hr = S_OK;
    for (int i = 0; i < MAXLOCAL; i++) if (lregs[i].used && !lregs[i].live && (lregs[i].flags & 4)) { lregs[i].flags &= ~4u; HRESULT h = publish(&lregs[i]); if (FAILED(h)) hr = h; }
    return hr;
}

typedef struct { HANDLE hProcess, hThread; u32 pid, tid; } PROCINFO_;
typedef BOOL (WINAPI *createproc_fn)(const wchar *, wchar *, void *, void *, BOOL, u32, void *, const wchar *, void *, PROCINFO_ *);
/* ole32.c CoGetClassObject with CLSCTX_LOCAL_SERVER */
HRESULT com_local_class(const CLSID *clsid, const IID *iid, void **out)
{
    char name[80], a[300];
    wchar key[80], g[40], cmd[600];
    HANDLE c = NULL, proc = NULL;
    class_port_name(clsid, name);
    u64 ce = OUT_HANDLE(&c, KCALL(com_lpc_connect, U(name), U(&wide_), U(0)));
    if (ce == 5) { rlog("[com] %s: access denied by the server's access permission\n", name + 9); return E_ACCESSDENIED; }
    if (ce) {
        char lp[400];
        if (appid_value(clsid, "LaunchPermission", lp, sizeof lp) && KCALL(com_se_info, 3, U(lp), 1)) {
            rlog("[com] %s: the caller has no launch permission\n", name + 9);
            return E_ACCESSDENIED;
        }
        static const wchar pre[] = { 'C', 'L', 'S', 'I', 'D', '\\', 0 }, post[] = { '\\', 'L', 'o', 'c', 'a', 'l', 'S', 'e', 'r', 'v', 'e', 'r', '3', '2', 0 };
        StringFromGUID2(clsid, g, 40);
        wcpy_(key, pre, 80);
        int n = wlen_(key);
        wcpy_(key + n, g, 80 - n); n = wlen_(key);
        wcpy_(key + n, post, 80 - n);
        if (!com_reg_string(key, NULL, cmd, 560) || !cmd[0]) return REGDB_E_CLASSNOTREG;
        static const wchar emb[] = { ' ', '-', 'E', 'm', 'b', 'e', 'd', 'd', 'i', 'n', 'g', 0 };
        n = wlen_(cmd);
        wcpy_(cmd + n, emb, 600 - n);
        w2a_(cmd, a, sizeof a);
        DLLFN(cp, "kernel32.dll", "CreateProcessW", createproc_fn);
        u8 si[104];
        PROCINFO_ pi;
        memset(si, 0, sizeof si); *(u32 *)si = sizeof si;
        rlog("[com] %s: starting the local server %s\n", name + 9, a);
        if (!cp || !cp(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, si, &pi)) { rlog("[com] %s: the server program could not be started\n", name + 9); return CO_E_SERVER_EXEC_FAILURE; }
        sys_close(U(pi.hThread));
        proc = pi.hProcess;
        for (int i = 0; i < 600; i++) {                       /* until it has registered its class (30 s) */
            if (OUT_HANDLE(&c, KCALL(com_lpc_connect, U(name), U(&wide_), U(0))) == 0) break;
            c = NULL;
            u64 ph = KA(proc);
            if (sys_wait(1, &ph, 0, 50) == 0) break;          /* it ended without registering */
        }
        sys_close(U(proc));
        if (!c) { rlog("[com] %s: the server did not register its class\n", name + 9); return CO_E_SERVER_EXEC_FAILURE; }
    }
    req_hdr h;
    u8 rep[8 + sizeof(OBJREF_)];
    u32 rl = 0;
    memset(&h, 0, sizeof h);
    h.kind = RQ_GETCLASS; h.iid = *iid;
    u64 e = KCALL(com_lpc_call, U(c), U(&h), U(sizeof h), U(rep), U(sizeof rep), U(&rl));
    sys_close(U(c));
    if (e || rl < sizeof rep) return RPC_E_SERVER_DIED;
    if (FAILED(*(HRESULT *)rep)) return *(HRESULT *)rep;
    return unmarshal_ref((OBJREF_ *)(rep + 8), iid, out);
}

#define E(n) { #n, (void *)n }
static const export_t remote_exports[] = {
    E(PortalsRegisterProxyStub), E(PortalsProxyCall), E(PortalsBufInit), E(PortalsBufFree), E(PortalsBufWrite), E(PortalsBufRead),
    E(PortalsBufWriteBSTR), E(PortalsBufReadBSTR), E(PortalsBufWriteInterface), E(PortalsBufReadInterface), E(PortalsBufWriteVariant),
    E(PortalsBufReadVariant),
    { "CoReleaseMarshalData", (void *)com_CoReleaseMarshalData },
    { NULL, NULL }
};
USER_DLL(ole32remote, "ole32.dll", remote_exports);
USER_DLL(combaseremote, "combase.dll", remote_exports);
