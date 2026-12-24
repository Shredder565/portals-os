/*
 * lpc.c - message ports: requests with replies between processes (what LPC /
 * ALPC is on Windows, in a small form of our own). The service control
 * manager (services.exe) and out-of-process COM (win32/ole32/user/remote.c)
 * are built on them. System calls in se_abi.h (0x1B40..).
 *
 *   server:  LPC_SYS_CREATE("\PORTALS\scm") -> a port handle (waitable:
 *            signalled while messages are queued), LPC_SYS_RECEIVE,
 *            LPC_SYS_REPLY(request id) from any of its threads at any time.
 *   client:  LPC_SYS_CONNECT(name) -> a connection handle; LPC_SYS_CALL
 *            (blocks until the reply) or LPC_SYS_SEND + an event +
 *            LPC_SYS_RESULT (so a thread can pump messages while it waits).
 * The kernel copies the data (at most 64 KB per message), tells the server
 * which process and thread sent each request, and queues an LPC_CLOSED
 * message when a client's connection goes away (its process ended): servers
 * drop what they held for that client. When the server's port handle closes,
 * every waiting call fails with ERROR_BROKEN_PIPE. LPC_SYS_IMPERSONATE lets
 * a server thread act with a client's token for access checks.
 *
 * Names and identity. A name listed in ...\Control\Portals\PortOwners belongs to
 * one account (reserved_for below: services, by the service control manager).
 * A port belongs to the user who made it. The well-known
 * names (\PORTALS\..., \RPC Control\..., \BaseNamedObjects\...) can only be made
 * by SYSTEM or an elevated administrator: nobody else can sit on the service
 * control manager's name before it starts. A port made by SYSTEM or an
 * elevated administrator is machine-wide; any other port is visible only to
 * clients of the same user (the name is per user), so one user cannot answer
 * for a server another user expects. A connect looks for the machine-wide
 * port first and only when there is none for the caller's own; it is checked against the port's
 * security descriptor (LPC_PORT_CONNECT; default: the owner, SYSTEM and
 * administrators - everyone for the well-known names, whose servers check
 * their callers themselves), and the client may name the SID the server must
 * run as. LPC_SYS_PEER tells each side who the other is.
 */
#include "core.h"
#include "secutil.h"
#include "se_abi.h"

u32 se_impersonate_process(process_t *client);
u32 se_check(const void *sd, u32 len, u32 desired, const se_mapping *m, u32 *granted);
u8 *se_new_object_sd(u32 *len, int everyone);
u8 *se_sddl_object_sd(const char *sddl, u32 *len);
int se_caller_ident(u8 *sid, u32 *il, u32 *flags, char *name, u32 nmax);
int se_process_ident(process_t *p, u8 *sid, u32 *il, u32 *flags, char *name, u32 nmax);
u32 se_check_process(process_t *p, const void *sd, u32 len, u32 desired, const se_mapping *m);
void evlog_write(const char *source, u32 type, u32 id, const char *text);
static const se_mapping map_port = { 0x20001, 0x20001, 0x20001, 0x1F0001 };
#define PORT_SD_MAX 2048

typedef struct lpc_req {
    struct lpc_req *next;                    /* in the port's queue or pending list */
    struct lpc_req *cnext;                   /* asynchronous requests of a connection */
    u64 id, conn_id;
    u32 type, pid, tid;
    u8 *data; u32 len;
    u8 *reply; u32 rlen;
    int state;                               /* 0 queued, 1 with the server, 2 answered, 3 failed */
    int orphan;                              /* nobody waits for the answer any more */
    int async;
    kevent_t done;
    kobj *user_ev;
} lpc_req;

typedef struct lpc_core {                    /* shared by the port handle and its connections */
    int refs, dead;
    char name[96];
    int global;                              /* made by SYSTEM / an elevated administrator: one for the machine */
    u8 owner[SE_MAX_SID];                    /* the user the server runs as */
    u32 owner_il, owner_flags, server_pid;
    char owner_name[64];
    u8 *sd; u32 sdlen;                       /* who may connect */
    lpc_req *head, *tail, *pending;
    struct lpc_port *port;
    struct lpc_conn *conns;
    struct lpc_core *next;
} lpc_core;
typedef struct lpc_port { kobj_ext x; lpc_core *core; } lpc_port;
typedef struct lpc_conn { kobj_ext x; lpc_core *core; u64 id; process_t *client; lpc_req *reqs; struct lpc_conn *next; } lpc_conn;

static spinlock_t lk = SPINLOCK_INIT;
static lpc_core *cores;
static u64 next_id = 1;

static int name_eq(const char *a, const char *b) { return !stricmp_(a, b); }
static void core_unref(lpc_core *c)          /* lk held */
{
    if (--c->refs == 0) { kfree(c->sd); kfree(c); }
}
static void req_free(lpc_req *r)
{
    if (r->user_ev) kobj_unref(r->user_ev);
    kfree(r->data); kfree(r->reply); kfree(r);
}
/* finish a request (lk held): wake whoever waits; returns it if it must be freed by the caller */
static lpc_req *req_finish(lpc_req *r, int state)
{
    r->state = state;
    if (r->orphan) return r;
    if (r->async) { if (r->user_ev) kevent_set((kevent_t *)r->user_ev); return NULL; }
    kevent_set(&r->done);
    return NULL;
}
static void port_signal(lpc_core *c)         /* lk held */
{
    if (!c->port) return;
    u64 f = spin_lock_irqsave(&sched_lock);
    c->port->x.h.signaled = c->head != NULL;
    if (c->head) kobj_signal(&c->port->x.h);
    spin_unlock_irqrestore(&sched_lock, f);
}
static void enqueue(lpc_core *c, lpc_req *r) /* lk held */
{
    r->next = NULL;
    if (c->tail) c->tail->next = r; else c->head = r;
    c->tail = r;
    port_signal(c);
}

static void port_destroy(kobj_ext *o)
{
    lpc_port *p = (lpc_port *)o;
    lpc_core *c = p->core;
    lpc_req *freelist = NULL;
    u64 f = spin_lock_irqsave(&lk);
    c->dead = 1;
    c->port = NULL;
    for (lpc_core **pp = &cores; *pp; pp = &(*pp)->next) if (*pp == c) { *pp = c->next; break; }
    for (int pass = 0; pass < 2; pass++) {
        lpc_req *r = pass ? c->pending : c->head;
        while (r) {
            lpc_req *n = r->next;
            lpc_req *fr = r->type == LPC_REQUEST ? req_finish(r, 3) : r;
            if (fr) { fr->next = freelist; freelist = fr; }
            r = n;
        }
    }
    c->head = c->tail = c->pending = NULL;
    core_unref(c);
    spin_unlock_irqrestore(&lk, f);
    while (freelist) { lpc_req *n = freelist->next; req_free(freelist); freelist = n; }
    kfree(p);
}
static void conn_destroy(kobj_ext *o)
{
    lpc_conn *cn = (lpc_conn *)o;
    lpc_core *c = cn->core;
    lpc_req *note = kzalloc(sizeof *note), *freelist = NULL;
    u64 f = spin_lock_irqsave(&lk);
    for (lpc_conn **pp = &c->conns; *pp; pp = &(*pp)->next) if (*pp == cn) { *pp = cn->next; break; }
    /* its asynchronous requests: answered ones go now, the others when they are answered */
    for (lpc_req *r = cn->reqs; r; ) {
        lpc_req *n = r->cnext;
        if (r->state >= 2) { r->next = freelist; freelist = r; } else r->orphan = 1;
        r = n;
    }
    if (!c->dead && note) { note->type = LPC_CLOSED; note->conn_id = cn->id; note->pid = cn->client ? cn->client->pid : 0; enqueue(c, note); note = NULL; }
    core_unref(c);
    spin_unlock_irqrestore(&lk, f);
    while (freelist) { lpc_req *n = freelist->next; req_free(freelist); freelist = n; }
    kfree(note);
    if (cn->client) kobj_unref(&cn->client->h);
    kfree(cn);
}

static lpc_core *core_find(const char *name)   /* lk held: any port of that name (the kernel's own questions) */
{
    for (lpc_core *c = cores; c; c = c->next) if (name_eq(c->name, name)) return c;
    return NULL;
}
/* lk held: the machine-wide port of that name (sid NULL), or the one that belongs to user sid */
static lpc_core *core_scoped(const char *name, const u8 *sid)
{
    for (lpc_core *c = cores; c; c = c->next)
        if (name_eq(c->name, name) && (sid ? (!c->global && se_sid_eq(c->owner, sid)) : c->global)) return c;
    return NULL;
}
static int prefix_eq(const char *name, const char *pre)
{
    for (; *pre; name++, pre++) if (tolower_((u8)*name) != tolower_((u8)*pre)) return 0;
    return 1;
}
static int well_known(const char *name)
{
    return prefix_eq(name, "\\PORTALS\\") || prefix_eq(name, "\\RPC Control\\") || prefix_eq(name, "\\BaseNamedObjects\\");
}
/* A reserved name: a value of HKLM\SYSTEM\CurrentControlSet\Control\Portals\PortOwners (only administrators
 * write there) named like the port, its data the SID string of the account that serves it. The service
 * control manager reserves "\RPC Control\<service>" for the account of every service it registers; an
 * installer does the same for a COM server's port. Only that account (or SYSTEM) can create the name -
 * not even an elevated administrator's program -, and the port is machine-wide whatever the creator's
 * integrity level (a LocalService service, a per-user COM server everyone is meant to reach). */
#define PORT_OWNERS "MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Portals\\PortOwners"
int cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
static int reserved_for(const char *name, u8 *sid, char *text, u32 tmax)
{
    wchar w[96];
    u32 sz = sizeof w - 2, type = 0;
    memset(w, 0, sizeof w);
    if (cm_kget(PORT_OWNERS, name, &type, w, &sz) || type != 1) return 0;
    u32 i = 0;
    for (; w[i] && i + 1 < tmax; i++) text[i] = (char)w[i];
    text[i] = 0;
    memset(sid, 0, SE_MAX_SID);
    return se_sid_parse(text, (se_sid *)sid, NULL, 1) == 0;
}
int lpc_port_exists(const char *name)
{
    u64 f = spin_lock_irqsave(&lk);
    int r = core_find(name) != NULL;
    spin_unlock_irqrestore(&lk, f);
    return r;
}

static u64 sys_create(u64 uname, u64 uout, u64 usddl, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    char name[96], sddl[512];
    if (strncpy_from_user(name, (const char *)uname, sizeof name) < 0 || !name[0]) return 87;
    if (usddl && strncpy_from_user(sddl, (const char *)usddl, sizeof sddl) < 0) return 87;
    lpc_port *p = kzalloc(sizeof *p);
    lpc_core *c = kzalloc(sizeof *c);
    if (!p || !c) { kfree(p); kfree(c); return 8; }
    int wk = well_known(name);
    c->global = se_caller_ident(c->owner, &c->owner_il, &c->owner_flags, c->owner_name, sizeof c->owner_name);
    u8 rsid[SE_MAX_SID];
    char rtext[96];
    if (reserved_for(name, rsid, rtext, sizeof rtext)) {       /* the name belongs to one account */
        if (!se_sid_eq(c->owner, rsid) && !(c->owner_flags & 2)) {
            char m[260];
            fmt_snprintf(m, sizeof m, "%s (process %u) may not create the port name %s: it is reserved for %s", c->owner_name, current_pid(), name, rtext);
            evlog_write("Security", 16, 4656, m);
            kprintf("[security] %s\n", m);
            kfree(p); kfree(c);
            return 5;
        }
        c->global = 1;
    } else if (wk && !c->global) {                             /* a well-known name is not for everyone to take */
        char m[220];
        fmt_snprintf(m, sizeof m, "%s (process %u) may not create the well-known port name %s", c->owner_name, current_pid(), name);
        evlog_write("Security", 16, 4656, m);
        kprintf("[security] %s\n", m);
        kfree(p); kfree(c);
        return 5;
    }
    c->sd = usddl ? se_sddl_object_sd(sddl, &c->sdlen) : se_new_object_sd(&c->sdlen, wk);
    if (!c->sd) { kfree(p); kfree(c); return usddl ? 1338 : 8; }
    c->server_pid = current_pid();
    obj_init(&p->x.h, OBJ_EXT);
    p->x.destroy = port_destroy;
    p->core = c;
    c->refs = 1; c->port = p;
    strcpy(c->name, name);
    u64 f = spin_lock_irqsave(&lk);
    int dup = core_scoped(name, c->global ? NULL : c->owner) != NULL;
    if (!dup) { c->next = cores; cores = c; }
    spin_unlock_irqrestore(&lk, f);
    if (dup) { kfree(p); kfree(c->sd); kfree(c); return 183; }
    u64 h = handle_add(current_process(), &p->x.h);
    kobj_unref(&p->x.h);
    if (!h) return 4;
    if (copy_to_user((void *)uout, &h, 8)) { handle_close(current_process(), h); return 998; }
    return 0;
}

/* Connect the caller to the port `name` it may use: the machine-wide one first, then its own user's.
 * want: the SID the server must run as (or NULL). 0, 2 (nobody listens) or 5. */
static u32 conn_new(const char *name, process_t *client, const u8 *want, lpc_conn **out)
{
    lpc_conn *cn = kzalloc(sizeof *cn);
    u8 *sd = kmalloc(PORT_SD_MAX), me[SE_MAX_SID], owner[SE_MAX_SID];
    u32 il, fl, denied = 0;
    *out = NULL;
    if (!cn || !sd) { kfree(cn); kfree(sd); return 8; }
    se_caller_ident(me, &il, &fl, NULL, 0);
    obj_init(&cn->x.h, OBJ_EXT);
    cn->x.h.signaled = 1;
    cn->x.destroy = conn_destroy;
    for (int pass = 0; pass < 2 && !cn->core; pass++) {
        u32 sl = 0;
        u64 f = spin_lock_irqsave(&lk);
        lpc_core *c = core_scoped(name, pass ? me : NULL);
        if (c) { c->refs++; if (c->sd && c->sdlen <= PORT_SD_MAX) { memcpy(sd, c->sd, c->sdlen); sl = c->sdlen; } memcpy(owner, c->owner, sizeof owner); }
        spin_unlock_irqrestore(&lk, f);
        if (!c) continue;
        int ok = (!sl || !se_check(sd, sl, LPC_PORT_CONNECT, &map_port, &(u32){ 0 })) && (!want || se_sid_eq(owner, want));
        f = spin_lock_irqsave(&lk);
        if (ok && !c->dead) { cn->core = c; cn->id = next_id++; cn->next = c->conns; c->conns = cn; }
        else { if (!ok) denied = 1; core_unref(c); }
        spin_unlock_irqrestore(&lk, f);
        if (denied) break;                                     /* the machine's port said no: the caller's own does not stand in for it */
    }
    kfree(sd);
    if (!cn->core) { kfree(cn); return denied ? 5 : 2; }
    if (client) { kobj_ref(&client->h); cn->client = client; }
    *out = cn;
    return 0;
}
static u64 sys_connect(u64 uname, u64 uout, u64 uwant, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    char name[96];
    u8 want[SE_MAX_SID];
    if (strncpy_from_user(name, (const char *)uname, sizeof name) < 0) return 87;
    if (uwant && (copy_from_user(want, (void *)uwant, 8) || want[1] > 15 || copy_from_user(want, (void *)uwant, 8 + 4u * want[1]))) return 998;
    lpc_conn *cn;
    u32 ce = conn_new(name, current_process(), uwant ? want : NULL, &cn);
    if (ce) return ce;
    u64 h = handle_add(current_process(), &cn->x.h);
    kobj_unref(&cn->x.h);
    if (!h) return 4;
    if (copy_to_user((void *)uout, &h, 8)) { handle_close(current_process(), h); return 998; }
    return 0;
}

static lpc_conn *conn_get(u64 h)
{
    kobj *o = handle_get(current_process(), h, OBJ_EXT);
    if (o && ((kobj_ext *)o)->destroy != conn_destroy) { kobj_unref(o); o = NULL; }
    return (lpc_conn *)o;
}
static lpc_port *port_get(u64 h)
{
    kobj *o = handle_get(current_process(), h, OBJ_EXT);
    if (o && ((kobj_ext *)o)->destroy != port_destroy) { kobj_unref(o); o = NULL; }
    return (lpc_port *)o;
}

/* queue a request on cn (data is taken over) */
static u32 submit(lpc_conn *cn, u8 *data, u32 len, int async, kobj *ev, lpc_req **out)
{
    lpc_req *r = kzalloc(sizeof *r);
    if (!r) { kfree(data); if (ev) kobj_unref(ev); return 8; }
    r->type = LPC_REQUEST;
    r->data = data; r->len = len;
    r->conn_id = cn->id;
    r->pid = cn->client ? cn->client->pid : 0;
    r->tid = cn->client ? current_tid() : 0;
    r->async = async;
    r->user_ev = ev;
    kevent_init(&r->done, 1, 0);
    u64 f = spin_lock_irqsave(&lk);
    int dead = cn->core->dead;
    if (!dead) {
        r->id = next_id++;
        if (async) { r->cnext = cn->reqs; cn->reqs = r; }
        enqueue(cn->core, r);
    }
    spin_unlock_irqrestore(&lk, f);
    if (dead) { req_free(r); return 109; }
    *out = r;
    return 0;
}
/* wait for the answer of a synchronous request; the reply buffer is handed to the caller */
static u32 await(lpc_req *r, u8 **reply, u32 *rlen)
{
    int w = kevent_wait(&r->done, KWAIT_INFINITE);
    u64 f = spin_lock_irqsave(&lk);
    if (w < 0 && r->state < 2) { r->orphan = 1; spin_unlock_irqrestore(&lk, f); return 995; }
    int st = r->state;
    *reply = r->reply; *rlen = r->rlen;
    r->reply = NULL;
    spin_unlock_irqrestore(&lk, f);
    req_free(r);
    if (st != 2) { kfree(*reply); *reply = NULL; return 109; }
    return 0;
}

static u32 copy_in(u64 udata, u64 len, u8 **out)
{
    *out = NULL;
    if (len > LPC_MAX_MSG) return 87;
    u8 *d = kmalloc(len ? len : 1);
    if (!d) return 8;
    if (len && copy_from_user(d, (void *)udata, len)) { kfree(d); return 998; }
    *out = d;
    return 0;
}

static u64 sys_call(u64 h, u64 ureq, u64 len, u64 ureply, u64 max, u64 urlen)
{
    lpc_conn *cn = conn_get(h);
    if (!cn) return 6;
    u8 *d, *reply = NULL;
    u32 rl = 0;
    lpc_req *r;
    u32 e = copy_in(ureq, len, &d);
    if (!e) e = submit(cn, d, (u32)len, 0, NULL, &r);
    if (!e) e = await(r, &reply, &rl);
    kobj_unref(&cn->x.h);
    if (e) return e;
    if (urlen && copy_to_user((void *)urlen, &rl, 4)) e = 998;
    else if (rl > max) e = 122;
    else if (rl && copy_to_user((void *)ureply, reply, rl)) e = 998;
    kfree(reply);
    return e;
}

static u64 sys_send(u64 h, u64 ureq, u64 len, u64 uev, u64 uid, u64 a6)
{
    (void)a6;
    lpc_conn *cn = conn_get(h);
    if (!cn) return 6;
    kobj *ev = NULL;
    if (uev && !(ev = handle_get(current_process(), uev, OBJ_EVENT))) { kobj_unref(&cn->x.h); return 6; }
    u8 *d;
    lpc_req *r;
    u32 e = copy_in(ureq, len, &d);
    if (e && ev) kobj_unref(ev);
    if (!e) e = submit(cn, d, (u32)len, 1, ev, &r);
    if (!e) { u64 id = r->id; if (copy_to_user((void *)uid, &id, 8)) e = 998; }
    kobj_unref(&cn->x.h);
    return e;
}

static u64 sys_result(u64 h, u64 id, u64 ureply, u64 max, u64 urlen, u64 a6)
{
    (void)a6;
    lpc_conn *cn = conn_get(h);
    if (!cn) return 6;
    lpc_req *r = NULL;
    u32 e = 0;
    u64 f = spin_lock_irqsave(&lk);
    for (lpc_req **pp = &cn->reqs; *pp; pp = &(*pp)->cnext) if ((*pp)->id == id) {
        r = *pp;
        if (r->state < 2) { e = 997; r = NULL; } else *pp = r->cnext;
        break;
    }
    if (!r && !e) e = 87;
    spin_unlock_irqrestore(&lk, f);
    kobj_unref(&cn->x.h);
    if (!r) return e;
    if (r->state != 2) e = 109;
    else if (urlen && copy_to_user((void *)urlen, &r->rlen, 4)) e = 998;
    else if (r->rlen > max) e = 122;
    else if (r->rlen && copy_to_user((void *)ureply, r->reply, r->rlen)) e = 998;
    req_free(r);
    return e;
}

static u64 sys_receive(u64 h, u64 uhdr, u64 ubuf, u64 max, u64 timeout, u64 a6)
{
    (void)a6;
    lpc_port *p = port_get(h);
    if (!p) return 6;
    lpc_core *c = p->core;
    u32 e = 0;
    for (;;) {
        lpc_req *r = NULL;
        u64 f = spin_lock_irqsave(&lk);
        /* requests whose caller gave up are dropped here */
        while (c->head) {
            r = c->head;
            if (r->type == LPC_REQUEST && r->len > max) { r = NULL; e = 122; break; }
            c->head = r->next;
            if (!c->head) c->tail = NULL;
            if (r->type == LPC_REQUEST && r->orphan) { spin_unlock_irqrestore(&lk, f); req_free(r); f = spin_lock_irqsave(&lk); r = NULL; continue; }
            if (r->type == LPC_REQUEST) { r->state = 1; r->next = c->pending; c->pending = r; }
            break;
        }
        port_signal(c);
        lpc_msg m;
        u8 *data = NULL;
        if (r) {
            m.type = r->type; m.len = r->len; m.id = r->id; m.conn = r->conn_id; m.pid = r->pid; m.tid = r->tid;
            data = r->data;
            if (r->type == LPC_REQUEST) r->data = NULL;
        }
        spin_unlock_irqrestore(&lk, f);
        if (e) break;
        if (r) {
            if (copy_to_user((void *)uhdr, &m, sizeof m) || (m.len && copy_to_user((void *)ubuf, data, m.len))) e = 998;
            if (r->type == LPC_REQUEST) kfree(data); else req_free(r);
            break;
        }
        kobj *o = &p->x.h;
        u32 w = kwait_multiple(&o, 1, 0, (u32)timeout == 0xFFFFFFFF ? KWAIT_INFINITE : (u32)timeout);
        if (w == WAIT_TIMEOUT) { e = 258; break; }
        if (w != WAIT_OBJECT_0) { e = 995; break; }
    }
    kobj_unref(&p->x.h);
    return e;
}

static u64 sys_reply(u64 h, u64 id, u64 udata, u64 len, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    lpc_port *p = port_get(h);
    if (!p) return 6;
    u8 *d;
    u32 e = copy_in(udata, len, &d);
    if (e) { kobj_unref(&p->x.h); return e; }
    lpc_req *fr = NULL;
    u64 f = spin_lock_irqsave(&lk);
    lpc_req *r = NULL;
    for (lpc_req **pp = &p->core->pending; *pp; pp = &(*pp)->next) if ((*pp)->id == id) { r = *pp; *pp = r->next; break; }
    if (r) { r->reply = d; r->rlen = (u32)len; d = NULL; fr = req_finish(r, 2); }
    spin_unlock_irqrestore(&lk, f);
    kfree(d);
    if (fr) req_free(fr);
    kobj_unref(&p->x.h);
    return r ? 0 : 87;
}

static u64 sys_impersonate(u64 h, u64 conn_id, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    lpc_port *p = port_get(h);
    if (!p) return 6;
    process_t *client = NULL;
    u64 f = spin_lock_irqsave(&lk);
    for (lpc_conn *cn = p->core->conns; cn; cn = cn->next) if (cn->id == conn_id && cn->client) { client = cn->client; kobj_ref(&client->h); break; }
    spin_unlock_irqrestore(&lk, f);
    kobj_unref(&p->x.h);
    if (!client) return 1168;                                  /* ERROR_NOT_FOUND (the kernel itself has no token: trusted) */
    u32 e = se_impersonate_process(client);
    kobj_unref(&client->h);
    return e;
}

/* Who is on the other side? (conn, 0, out): the server of a connection. (port, connection id, out): that client. */
static u64 sys_peer(u64 h, u64 conn_id, u64 uout, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    lpc_peer pr;
    memset(&pr, 0, sizeof pr);
    lpc_conn *cn = conn_get(h);
    if (cn) {
        u64 f = spin_lock_irqsave(&lk);
        lpc_core *c = cn->core;
        pr.pid = c->dead ? 0 : c->server_pid; pr.integrity = c->owner_il;
        pr.flags = (c->global ? LPCF_GLOBAL : 0) | c->owner_flags;
        memcpy(pr.sid, c->owner, sizeof pr.sid); memcpy(pr.name, c->owner_name, sizeof pr.name);
        spin_unlock_irqrestore(&lk, f);
        kobj_unref(&cn->x.h);
    } else {
        lpc_port *p = port_get(h);
        if (!p) return 6;
        process_t *client = NULL;
        u64 f = spin_lock_irqsave(&lk);
        for (lpc_conn *q = p->core->conns; q; q = q->next) if (q->id == conn_id && q->client) { client = q->client; kobj_ref(&client->h); break; }
        spin_unlock_irqrestore(&lk, f);
        kobj_unref(&p->x.h);
        if (!client) return 1168;
        pr.pid = client->pid;
        se_process_ident(client, pr.sid, &pr.integrity, &pr.flags, pr.name, sizeof pr.name);
        kobj_unref(&client->h);
    }
    return copy_to_user((void *)uout, &pr, sizeof pr) ? 998 : 0;
}

/* (port, connection id): may that client (its token now) still connect? COM asks at every incoming call. */
static u64 sys_check(u64 h, u64 conn_id, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    lpc_port *p = port_get(h);
    if (!p) return 6;
    process_t *client = NULL;
    u8 *sd = kmalloc(PORT_SD_MAX);
    u32 sl = 0;
    u64 f = spin_lock_irqsave(&lk);
    for (lpc_conn *q = p->core->conns; q; q = q->next) if (q->id == conn_id && q->client) { client = q->client; kobj_ref(&client->h); break; }
    if (sd && p->core->sd && p->core->sdlen <= PORT_SD_MAX) { memcpy(sd, p->core->sd, p->core->sdlen); sl = p->core->sdlen; }
    spin_unlock_irqrestore(&lk, f);
    kobj_unref(&p->x.h);
    u32 e = !client ? 1168 : !sl ? 0 : se_check_process(client, sd, sl, LPC_PORT_CONNECT, &map_port) ? 5 : 0;
    if (client) kobj_unref(&client->h);
    kfree(sd);
    return e;
}

static int lpc_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { LPC_SYS_CREATE, sys_create }, { LPC_SYS_CONNECT, sys_connect }, { LPC_SYS_CALL, sys_call }, { LPC_SYS_SEND, sys_send },
        { LPC_SYS_RESULT, sys_result }, { LPC_SYS_RECEIVE, sys_receive }, { LPC_SYS_REPLY, sys_reply }, { LPC_SYS_IMPERSONATE, sys_impersonate },
        { LPC_SYS_PEER, sys_peer }, { LPC_SYS_CHECK, sys_check },
    };
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) ksyscall_register(tab[i].nr, tab[i].fn);
    return 0;
}
static driver_t lpc_driver = { "lpc", lpc_init, NULL };
KAPI_DRIVER(lpc_driver);
