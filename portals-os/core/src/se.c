/*
 * se.c - the security reference monitor: who a program runs as and what it
 * may open.
 *
 *   Tokens     every process has a primary access token (user SID, groups,
 *              privileges, integrity level, elevation); a thread may carry an
 *              impersonation token. A child gets a copy of its creator's.
 *   Accounts   the local account database lives in the registry hive
 *              HKLM\SAM (file C:\PORTALS\CONFIG\SAM, readable by SYSTEM only):
 *              SAM\Users\<name> = RID, Flags, Hash (PBKDF2-HMAC-SHA256, 16
 *              bytes of salt, 20000 rounds). The first start makes the
 *              administrator "User" (RID 1001, no password).
 *   UAC        an administrator's logon has two tokens: the full one (High
 *              integrity, Administrators enabled, all privileges) and the
 *              filtered one (Medium, Administrators deny-only). The text shell
 *              is an elevated console; programs started from the desktop get
 *              the filtered token. SE_SYS_ELEVATE asks on the secure desktop
 *              (win32/gui/kernel/wm.c wm_consent_prompt: Yes/No, or an
 *              administrator's name and password for standard users).
 *   Checks     se_check() runs secutil's access check with the caller's token:
 *              processes and threads (OpenProcess/OpenThread), named events,
 *              mutexes and semaphores, registry keys (cm.c), files (fs/win32
 *              calls se_file_access / se_file_op). Kernel threads are trusted.
 *   Files      NTFS volumes: the file's descriptor from $Secure. FAT, exFAT
 *              and the RAM disk have none: "Everyone: full control" unless a
 *              descriptor was set for the path or a folder above it
 *              (SetFileSecurity; kept in HKLM\SYSTEM\CurrentControlSet\Control\
 *              Portals\FileSecurity, inherited like on NTFS). The registry
 *              hive folder is always administrators-only.
 *   Event log  SE_SYS_EVENTLOG appends a line to C:\PORTALS\LOGS\events.log.
 *
 * Shell: whoami, runas, users, eventlog.
 */
#include "core.h"
#include "secutil.h"
#include "se_abi.h"
#include "cm_abi.h"

/* ---- the rest of the kernel -------------------------------------------------------------- */
int  cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int  cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
int  cm_kdel(const char *path, const char *value);
int  cm_kenum(const char *path, u32 i, int values, char *name, u32 max);
void cm_user_key(const char *sid);
u32  cm_key_security(u64 uh, int set, u32 info, u8 *sd, u32 *len, u32 max);
typedef struct vfs_file vfs_file;
typedef struct { char name[768]; char short_name[14]; u32 attr; u64 size; u64 ctime, atime, mtime; } vfs_info_;
int  vfs_stat(const char *path, void *info) __attribute__((weak));
int  vfs_open(const char *path, int access, int disposition, u32 attr, vfs_file **out) __attribute__((weak));
int  vfs_read(vfs_file *f, void *buf, u32 len, u32 *done) __attribute__((weak));
int  vfs_write(vfs_file *f, const void *buf, u32 len, u32 *done) __attribute__((weak));
int  vfs_seek(vfs_file *f, long long off, int whence, u64 *newpos) __attribute__((weak));
int  vfs_truncate(vfs_file *f, u64 size) __attribute__((weak));
int  vfs_close(vfs_file *f) __attribute__((weak));
int  vfs_mkdir(const char *path) __attribute__((weak));
int  vfs_full_path(const char *cwd, const char *path, char *out, u32 size) __attribute__((weak));
int  vfs_get_security(const char *path, u8 *buf, u32 max, u32 *len) __attribute__((weak));   /* NTFS: the $Secure descriptor */
int  wm_consent_prompt(const char *program, const char *path, int need_cred, char *user, int ulen, char *pw, int plen) __attribute__((weak));
int  lpc_port_exists(const char *name) __attribute__((weak));
void shell_run_token(const char *cmdline, int background, struct token *tok);     /* main.c */
int  uvm_write(process_t *p, u64 va, const void *src, u64 n);

#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_ALREADY_EXISTS 183
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_ELEVATION_REQUIRED 740
#define ERROR_NOACCESS 998
#define ERROR_NO_TOKEN 1008
#define ERROR_CANCELLED 1223
#define ERROR_NOT_ALL_ASSIGNED 1300
#define ERROR_PRIVILEGE_NOT_HELD 1314
#define ERROR_INVALID_ACCOUNT_NAME 1315
#define ERROR_USER_EXISTS 1316
#define ERROR_NO_SUCH_USER 1317
#define ERROR_LOGON_FAILURE 1326
#define ERROR_ACCOUNT_DISABLED 1331
#define ERROR_NONE_MAPPED 1332
#define ERROR_INVALID_SECURITY_DESCR 1338

#define DOMAIN_SID "S-1-5-21-3623811015-3361044348-30300820"
#define SAM "MACHINE\\SAM\\SAM\\Users"
#define FSEC_KEY "MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Portals\\FileSecurity"
#define POLICY_KEY "MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System"

/* ---- tokens ---------------------------------------------------------------------------------- */
#define MAXGROUPS 12
typedef struct token {
    kobj_ext x;
    u8   user[SE_MAX_SID];
    int  ngroups;
    u8   gsid[MAXGROUPS][SE_MAX_SID];
    u32  gattr[MAXGROUPS];
    u64  present, enabled;                   /* privileges, bit = LUID */
    u32  il;                                 /* integrity RID */
    int  elev_type;                          /* 1 default, 2 full, 3 limited */
    int  type, imp_level;                    /* 1 primary / 2 impersonation */
    u32  id, logon_id;
    struct token *linked;                    /* limited -> the full token of the same logon (a reference) */
    char name[64];
    int  admin;                              /* the account is an administrator */
} token_t;

static u32 next_token_id = 0x1000, next_logon_id = 0x3E8;
static token_t *tok_system, *tok_shell, *tok_desktop;
static int se_ready;

static void tok_destroy(kobj_ext *o)
{
    token_t *t = (token_t *)o;
    if (t->linked) kobj_unref(&t->linked->x.h);
    kfree(t);
}
void se_token_drop(token_t *t) { if (t) kobj_unref(&t->x.h); }

static token_t *tok_new(void)
{
    token_t *t = kzalloc(sizeof *t);
    if (!t) return NULL;
    obj_init(&t->x.h, OBJ_EXT);
    t->x.h.signaled = 1;
    t->x.destroy = tok_destroy;
    t->id = __atomic_fetch_add(&next_token_id, 1, __ATOMIC_SEQ_CST);
    t->type = 1;
    t->imp_level = 2;
    t->elev_type = 1;
    return t;
}
static token_t *tok_dup(token_t *s)
{
    token_t *t = tok_new();
    if (!t) return NULL;
    u32 id = t->id;
    kobj_ext x = t->x;
    *t = *s;
    t->x = x; t->id = id;
    if (t->linked) kobj_ref(&t->linked->x.h);
    return t;
}
static void tok_group(token_t *t, const void *sid, u32 attr)
{
    if (t->ngroups >= MAXGROUPS) return;
    memcpy(t->gsid[t->ngroups], sid, se_sid_len(sid));
    t->gattr[t->ngroups++] = attr;
}
static int tok_elevated(const token_t *t) { return t->il >= SE_IL_HIGH; }

typedef struct { se_token_view v; se_group g[MAXGROUPS]; } tview;
static void tok_view(const token_t *t, tview *tv)
{
    for (int i = 0; i < t->ngroups; i++) { tv->g[i].sid = t->gsid[i]; tv->g[i].attr = t->gattr[i]; }
    tv->v.user = t->user; tv->v.groups = tv->g; tv->v.ngroups = t->ngroups;
    tv->v.privs = t->enabled; tv->v.integrity = t->il;
}

#define P(n) (1ull << (n))
#define PRIV_USER  (P(23) | P(19) | P(25) | P(33) | P(34))
#define PRIV_ADMIN (PRIV_USER | P(5) | P(8) | P(9) | P(10) | P(11) | P(12) | P(13) | P(14) | P(15) | P(17) | P(18) | P(20) | \
                    P(22) | P(24) | P(28) | P(29) | P(30) | P(35))
#define PRIV_SYSTEM (PRIV_ADMIN | P(2) | P(3) | P(4) | P(7) | P(16) | P(21))

static token_t *tok_make_system(const u8 *user, const char *name)
{
    token_t *t = tok_new();
    if (!t) return NULL;
    memcpy(t->user, user, se_sid_len(user));
    strcpy(t->name, name);
    int local = se_sid_eq(user, se_sid_system);
    if (local) tok_group(t, se_sid_admins, 0xE);                         /* enabled, owner */
    tok_group(t, se_sid_everyone, 7);
    tok_group(t, se_sid_auth_users, 7);
    if (!local) { tok_group(t, se_sid_users, 7); tok_group(t, se_sid_service, 7); }
    t->present = local ? PRIV_SYSTEM : (PRIV_USER | P(29) | P(30) | P(21));
    t->enabled = local ? PRIV_SYSTEM & ~(P(9) | P(10) | P(17) | P(18) | P(19) | P(8)) : P(23) | P(29) | P(30);
    t->il = SE_IL_SYSTEM;
    t->elev_type = 1;
    t->logon_id = local ? 0x3E7 : 0x3E5;
    t->admin = local;
    return t;
}

static void user_sid(u32 rid, u8 *out)
{
    se_sid s;
    se_sid_parse(DOMAIN_SID, &s, NULL, 0);
    s.sub[s.count++] = rid;
    memcpy(out, &s, se_sid_len(&s));
}

/* The token(s) of an account: full = 1 the elevated one, 0 the filtered one
 * (linked to a full one) for administrators, the plain one for others. */
static token_t *tok_make_user(const char *name, u32 rid, int admin, int full, u32 logon)
{
    token_t *t = tok_new();
    if (!t) return NULL;
    user_sid(rid, t->user);
    strncpy(t->name, name, sizeof t->name - 1);
    t->admin = admin;
    t->logon_id = logon;
    if (admin) tok_group(t, se_sid_admins, full ? 0xF : SE_GROUP_DENY_ONLY);
    tok_group(t, se_sid_everyone, 7);
    tok_group(t, se_sid_users, 7);
    tok_group(t, se_sid_interactive, 7);
    tok_group(t, se_sid_auth_users, 7);
    if (admin && full) { t->present = PRIV_ADMIN; t->enabled = P(23) | P(29) | P(30); t->il = SE_IL_HIGH; t->elev_type = 2; }
    else { t->present = PRIV_USER; t->enabled = P(23); t->il = SE_IL_MEDIUM; t->elev_type = admin ? 3 : 1; }
    return t;
}

/* the token the calling thread acts with (a borrowed pointer; NULL for kernel threads) */
static token_t *cur_token(void)
{
    thread_t *t = current_thread();
    if (!t || !t->proc) return NULL;
    return t->imp_token ? t->imp_token : t->proc->token;
}

u32 se_check(const void *sd, u32 len, u32 desired, const se_mapping *m, u32 *granted)
{
    token_t *t = cur_token();
    if (!t) { if (granted) *granted = desired & SE_MAXIMUM_ALLOWED ? m->all : se_map_generic(desired, m); return 0; }
    tview tv;
    tok_view(t, &tv);
    return se_access_check(sd, len, &tv.v, desired, m, granted);
}

int se_current_user(char *name, u32 nmax, char *sid, u32 smax)
{
    token_t *t = cur_token();
    if (!t) return -1;
    strncpy(name, t->name, nmax - 1); name[nmax - 1] = 0;
    se_sid_format(t->user, sid, smax);
    return 0;
}

/* the calling thread acts as the token of process pid until it reverts (lpc.c: impersonate a client) */
u32 se_impersonate_process(process_t *client)
{
    thread_t *t = current_thread();
    if (!client || !client->token || !t->proc) return ERROR_INVALID_HANDLE;
    token_t *n = tok_dup(client->token);
    if (!n) return 8;
    n->type = 2;
    token_t *old = t->imp_token;
    t->imp_token = n;
    se_token_drop(old);
    return 0;
}

/* ---- security descriptors of processes -------------------------------------------------- */
static u32 default_sd(const token_t *t, int labelled, u8 *out, u32 max)
{
    char sddl[512], us[96];
    se_sid_format(t->user, us, sizeof us);
    int n;
    if (t->admin && tok_elevated(t))                                      /* an elevated administrator's objects belong to Administrators */
        n = fmt_snprintf(sddl, sizeof sddl, "O:BAG:%sD:(A;;GA;;;BA)(A;;GA;;;SY)", us);
    else n = fmt_snprintf(sddl, sizeof sddl, "O:%sG:%sD:(A;;GA;;;%s)(A;;GA;;;SY)", us, us, us);
    if (labelled) fmt_snprintf(sddl + n, sizeof sddl - n, "S:(ML;;NWNR;;;S-1-16-%u)", t->il);
    u32 len = 0;
    if (se_sddl_to_sd(sddl, t->user, out, max, &len) || len > max) return 0;
    return len;
}

static const u8 *find_bytes(const u8 *h, u64 hn, const char *n)
{
    u64 nn = strlen(n);
    if (hn < nn) return NULL;
    for (u64 i = 0; i + nn <= hn; i++) if (h[i] == (u8)n[0] && !memcmp(h + i, n, nn)) return h + i;
    return NULL;
}
/* the manifest's requestedExecutionLevel: 1 = requireAdministrator */
static int manifest_admin(const u8 *exe, u64 size)
{
    const u8 *p = exe;
    u64 left = size;
    for (;;) {
        const u8 *m = find_bytes(p, left, "requestedExecutionLevel");
        if (!m) return 0;
        u64 rest = size - (u64)(m - exe);
        if (find_bytes(m, rest < 160 ? rest : 160, "requireAdministrator")) return 1;
        p = m + 1; left = size - (u64)(p - exe);
    }
}

u32 se_process_setup(process_t *p, token_t *tok, const u8 *exe, u64 size)
{
    if (!se_ready) { se_token_drop(tok); return 0; }
    if (!tok) {
        token_t *c = cur_token();
        tok = tok_dup(c ? (current_process()->token) : tok_shell);
        if (tok) tok->type = 1;
    }
    if (!tok) return 8;
    if (!tok_elevated(tok) && exe && manifest_admin(exe, size)) { se_token_drop(tok); return ERROR_ELEVATION_REQUIRED; }
    p->token = tok;
    u8 sd[512];
    u32 len = default_sd(tok, 1, sd, sizeof sd);
    p->sd = len ? kmalloc(len) : NULL;
    if (p->sd) { memcpy(p->sd, sd, len); p->sdlen = len; }
    return 0;
}
void se_process_free(process_t *p)
{
    se_token_drop(p->token);
    p->token = NULL;
    kfree(p->sd);
    p->sd = NULL;
}

/* ---- accounts (the SAM hive) ---------------------------------------------------------------- */
static u32 rng_state[8];
static void rng(u8 *out, u32 n)
{
    se_sha256 s;
    u64 v[3] = { rdtsc_(), filetime_now(), tick_ms() };
    u8 h[32];
    se_sha256_init(&s);
    se_sha256_update(&s, rng_state, sizeof rng_state);
    se_sha256_update(&s, v, sizeof v);
    for (int i = 0; i < 4; i++) {
        u64 r = 0; u8 ok = 0; u32 a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        if ((c >> 30) & 1) __asm__ volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok));
        r ^= rdtsc_();
        se_sha256_update(&s, &r, 8);
    }
    se_sha256_final(&s, h);
    memcpy(rng_state, h, 32);
    se_sha256_init(&s); se_sha256_update(&s, h, 32); se_sha256_update(&s, "out", 3); se_sha256_final(&s, h);
    memcpy(out, h, n < 32 ? n : 32);
}
#define PW_ITER 20000
static int name_ok(const char *n)
{
    size_t l = strlen(n);
    if (!l || l > 20) return 0;
    for (const char *p = n; *p; p++) if ((u8)*p <= ' ' || strchr("\"/\\[]:;|=,+*?<>", *p)) return 0;
    return 1;
}
static void sam_path(const char *name, char *out, u32 max) { fmt_snprintf(out, max, SAM "\\%s", name); }
static int sam_get(const char *name, u32 *rid, u32 *flags, char *real)
{
    char path[160];
    u32 sz = 4;
    if (!name_ok(name)) return -1;
    sam_path(name, path, sizeof path);
    if (cm_kget(path, "RID", NULL, rid, &sz)) return -1;
    sz = 4; *flags = 0;
    cm_kget(path, "Flags", NULL, flags, &sz);
    if (real) {                                                   /* the name as it was created */
        wchar w[64]; u32 ws = sizeof w - 2;
        memset(w, 0, sizeof w);
        if (!cm_kget(path, "Name", NULL, w, &ws)) real[utf16_to_utf8(w, wcslen(w), real, 63)] = 0;
        else { strncpy(real, name, 63); real[63] = 0; }
    }
    return 0;
}
static void sam_set_pw(const char *name, const char *pw)
{
    char path[160];
    sam_path(name, path, sizeof path);
    if (!pw || !*pw) { cm_kdel(path, "Hash"); return; }
    u8 rec[52];
    u32 iter = PW_ITER;
    rng(rec, 16);
    memcpy(rec + 16, &iter, 4);
    se_pbkdf2_sha256((const u8 *)pw, (u32)strlen(pw), rec, 16, iter, rec + 20, 32);
    cm_kset(path, "Hash", 3, rec, sizeof rec);
}
static int sam_check_pw(const char *name, const char *pw)
{
    char path[160];
    u8 rec[52], dk[32];
    u32 sz = sizeof rec, iter;
    sam_path(name, path, sizeof path);
    if (cm_kget(path, "Hash", NULL, rec, &sz) || sz != sizeof rec) return !pw || !*pw;   /* no password set */
    memcpy(&iter, rec + 16, 4);
    if (iter > 1000000) return 0;
    se_pbkdf2_sha256((const u8 *)(pw ? pw : ""), (u32)strlen(pw ? pw : ""), rec, 16, iter, dk, 32);
    u8 diff = 0;
    for (int i = 0; i < 32; i++) diff |= dk[i] ^ rec[20 + i];
    return diff == 0;
}
static u32 sam_add(const char *name, const char *pw, u32 flags, u32 rid)
{
    char path[160];
    u32 r, f;
    if (!name_ok(name)) return ERROR_INVALID_ACCOUNT_NAME;
    if (!sam_get(name, &r, &f, NULL)) return ERROR_USER_EXISTS;
    if (!rid) {
        u32 sz = 4;
        rid = 1002;
        cm_kget("MACHINE\\SAM\\SAM", "NextRid", NULL, &rid, &sz);
        u32 next = rid + 1;
        cm_kset("MACHINE\\SAM\\SAM", "NextRid", 4, &next, 4);
    }
    sam_path(name, path, sizeof path);
    wchar w[64];
    size_t n = utf8_to_utf16(name, strlen(name), w, 63);
    w[n] = 0;
    cm_kset(path, "Name", 1, w, (u32)(n * 2 + 2));
    cm_kset(path, "RID", 4, &rid, 4);
    cm_kset(path, "Flags", 4, &flags, 4);
    sam_set_pw(name, pw);
    return 0;
}
static int sam_by_rid(u32 rid, char *name, u32 *flags)
{
    char n[64];
    for (u32 i = 0; !cm_kenum(SAM, i, 0, n, sizeof n); i++) {
        u32 r, f;
        if (!sam_get(n, &r, &f, name) && r == rid) { if (flags) *flags = f; return 0; }
    }
    return -1;
}
static int policy(const char *name, u32 def)
{
    u32 v = def, sz = 4;
    cm_kget(POLICY_KEY, name, NULL, &v, &sz);
    return (int)v;
}

/* Log an account on: the token a program of that user starts with (administrators: the
 * filtered one, linked to the full one). */
static u32 logon(const char *name, const char *pw, int check_pw, token_t **out)
{
    u32 rid, flags;
    char real[64];
    *out = NULL;
    if (!stricmp_(name, "SYSTEM") || !stricmp_(name, "LocalSystem")) return ERROR_LOGON_FAILURE;
    const char *bs = strrchr(name, '\\');
    if (bs) name = bs + 1;
    if (sam_get(name, &rid, &flags, real)) return ERROR_LOGON_FAILURE;
    if (check_pw && !sam_check_pw(name, pw)) return ERROR_LOGON_FAILURE;
    if (flags & SEUF_DISABLED) return ERROR_ACCOUNT_DISABLED;
    int admin = (flags & SEUF_ADMIN) != 0;
    u32 lid = __atomic_fetch_add(&next_logon_id, 1, __ATOMIC_SEQ_CST) + 0x10000;
    token_t *t = tok_make_user(real, rid, admin, 0, lid);
    if (!t) return 8;
    if (admin) {
        t->linked = tok_make_user(real, rid, 1, 1, lid);
        if (!policy("EnableLUA", 1)) { token_t *f = t->linked; kobj_ref(&f->x.h); se_token_drop(t); t = f; }
    }
    char sid[96];
    se_sid_format(t->user, sid, sizeof sid);
    if (strcmp(sid, CM_USER_SID)) cm_user_key(sid);
    *out = t;
    return 0;
}

/* ---- handles to tokens ------------------------------------------------------------------- */
static token_t *tok_get(u64 h)
{
    kobj *o = handle_get(current_process(), h, OBJ_EXT);
    if (!o) return NULL;
    if (((kobj_ext *)o)->destroy != tok_destroy) { kobj_unref(o); return NULL; }
    return (token_t *)o;
}
static u32 give_handle(kobj *o, u32 access, u64 uout)
{
    u64 h = handle_add_access(current_process(), o, access);
    if (!h) return 4;
    if (copy_to_user((void *)uout, &h, 8)) { handle_close(current_process(), h); return ERROR_NOACCESS; }
    return 0;
}
static int may_use_token(token_t *target)
{
    token_t *c = cur_token();
    if (!c || c == target) return 1;
    if (se_sid_eq(c->user, se_sid_system) || (c->enabled & P(SE_PRIV_DEBUG))) return 1;
    if (se_sid_eq(c->user, target->user) && c->il >= target->il) return 1;
    tview tv;
    tok_view(c, &tv);
    return se_token_has(&tv.v, se_sid_admins, 0) && c->il >= target->il;
}

/* A token handle is only handed out to someone entitled to it (the process's own token, a logon with
 * the right password, OpenProcessToken after the check above), except that an administrator's filtered
 * token gives a handle to the full one (TokenLinkedToken): so a caller may start a process with, or
 * act as, a token of its own integrity level or below - never above. SYSTEM and holders of
 * SeAssignPrimaryToken / SeImpersonate may use any. */
static int may_assign_token(token_t *target)
{
    token_t *c = cur_token();
    if (!c) return 1;
    if (se_sid_eq(c->user, se_sid_system) || (c->enabled & (P(3) | P(SE_PRIV_IMPERSONATE)))) return 1;
    return target->il <= c->il;
}

static u64 sys_open_token(u64 h, u64 is_thread, u64 access, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    kobj *o = handle_get(current_process(), h, is_thread ? OBJ_THREAD : OBJ_PROCESS);
    if (!o) return ERROR_INVALID_HANDLE;
    token_t *t = is_thread ? ((thread_t *)o)->imp_token : ((process_t *)o)->token;
    u32 e = 0;
    if (!t) e = is_thread ? ERROR_NO_TOKEN : ERROR_INVALID_HANDLE;
    else if (!may_use_token(t)) e = ERROR_ACCESS_DENIED;
    else {
        u32 g = se_map_generic((u32)access, &se_map_token);
        if (!g || (g & SE_MAXIMUM_ALLOWED)) g = se_map_token.all;
        e = give_handle(&t->x.h, g, uout);
    }
    kobj_unref(o);
    return e;
}

static u32 put_sid_attr(u8 *tmp, u32 at, u32 *off, u64 base, const void *sid, u32 attr)
{
    *(u64 *)(tmp + at) = base + *off;
    *(u32 *)(tmp + at + 8) = attr;
    memcpy(tmp + *off, sid, se_sid_len(sid));
    *off += (se_sid_len(sid) + 7) & ~7u;
    return 0;
}
static u64 sys_token_query(u64 h, u64 cls, u64 ubuf, u64 len, u64 uret, u64 a6)
{
    (void)a6;
    token_t *t = tok_get(h);
    if (!t) return ERROR_INVALID_HANDLE;
    u8 *tmp = kzalloc(2048);
    u32 need = 0, e = 0;
    u64 base = ubuf;
    if (!tmp) { kobj_unref(&t->x.h); return 8; }
    switch (cls) {
    case 1: need = 16; put_sid_attr(tmp, 0, &need, base, t->user, 0); break;             /* TokenUser */
    case 4: case 5: {                                                                     /* TokenOwner / TokenPrimaryGroup */
        const void *s = cls == 4 && t->admin && tok_elevated(t) ? (const void *)se_sid_admins : (const void *)t->user;
        *(u64 *)tmp = base + 8;
        memcpy(tmp + 8, s, se_sid_len(s));
        need = 8 + se_sid_len(s);
        break;
    }
    case 2: {                                                                             /* TokenGroups (+ the integrity label) */
        u32 n = (u32)t->ngroups + 1, off = 8 + 16 * n;
        se_sid il;
        se_sid_build(&il, 16, 1, t->il);
        *(u32 *)tmp = n;
        for (int i = 0; i < t->ngroups; i++) put_sid_attr(tmp, 8 + 16 * (u32)i, &off, base, t->gsid[i], t->gattr[i]);
        put_sid_attr(tmp, 8 + 16 * (u32)t->ngroups, &off, base, &il, SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED);
        need = off;
        break;
    }
    case 3: {                                                                             /* TokenPrivileges */
        u32 n = 0;
        for (u32 i = 2; i <= SE_PRIV_MAX; i++) if (t->present & P(i)) {
            u8 *e2 = tmp + 4 + 12 * n++;
            *(u32 *)e2 = i; *(u32 *)(e2 + 4) = 0;
            *(u32 *)(e2 + 8) = t->enabled & P(i) ? ((i == 23 || i == 29 || i == 30) ? 3 : 2) : 0;
        }
        *(u32 *)tmp = n;
        need = 4 + 12 * n;
        break;
    }
    case 6: {                                                                             /* TokenDefaultDacl */
        u8 sd[512];
        u32 sl = default_sd(t, 0, sd, sizeof sd);
        se_sd_view v;
        need = 8;
        if (sl && !se_sd_parse(sd, sl, &v) && v.dacl) {
            *(u64 *)tmp = base + 8;
            memcpy(tmp + 8, v.dacl, se_acl_size(v.dacl));
            need = 8 + se_acl_size(v.dacl);
        }
        break;
    }
    case 7: memcpy(tmp, "User32  ", 8); need = 16; break;                                 /* TokenSource */
    case 8: *(u32 *)tmp = (u32)t->type; need = 4; break;                                  /* TokenType */
    case 9: if (t->type != 2) e = ERROR_INVALID_PARAMETER; *(u32 *)tmp = (u32)t->imp_level; need = 4; break;
    case 10:                                                                              /* TokenStatistics */
        *(u32 *)tmp = t->id; *(u32 *)(tmp + 8) = t->logon_id; *(s64 *)(tmp + 16) = 0x7FFFFFFFFFFFFFFFll;
        *(u32 *)(tmp + 24) = (u32)t->type; *(u32 *)(tmp + 28) = (u32)t->imp_level;
        *(u32 *)(tmp + 40) = (u32)t->ngroups + 1; { u32 pc = 0; for (u32 i = 0; i < 64; i++) pc += (u32)(t->present >> i & 1); *(u32 *)(tmp + 44) = pc; }
        need = 56;
        break;
    case 12: *(u32 *)tmp = 1; need = 4; break;                                            /* TokenSessionId */
    case 17: *(u32 *)tmp = t->logon_id; need = 8; break;                                  /* TokenOrigin */
    case 18: *(u32 *)tmp = (u32)t->elev_type; need = 4; break;                            /* TokenElevationType */
    case 19: {                                                                            /* TokenLinkedToken: a handle */
        token_t *l = t->linked;
        token_t *made = NULL;
        if (!l && t->elev_type == 2) {                                                    /* the full one: its limited twin */
            u32 rid = *(u32 *)(t->user + 8 + 4 * (t->user[1] - 1));
            made = l = tok_make_user(t->name, rid, 1, 0, t->logon_id);
        }
        if (!l) { e = 1312; break; }                                                      /* ERROR_NO_SUCH_LOGON_SESSION */
        need = 8;
        if (len >= 8) {
            token_t *d = tok_dup(l);
            if (d) { d->type = 2; u64 hv = handle_add_access(current_process(), &d->x.h, se_map_token.all); *(u64 *)tmp = hv; kobj_unref(&d->x.h); e = hv ? 0 : 4; }
            else e = 8;
        }
        se_token_drop(made);
        break;
    }
    case 20: *(u32 *)tmp = tok_elevated(t); need = 4; break;                              /* TokenElevation */
    case 21: case 23: case 24: case 26: case 29: need = 4; break;
    case 25: {                                                                            /* TokenIntegrityLevel */
        se_sid il;
        se_sid_build(&il, 16, 1, t->il);
        need = 16;
        put_sid_attr(tmp, 0, &need, base, &il, SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED);
        need = 16 + se_sid_len(&il);
        break;
    }
    case 27: *(u32 *)tmp = 1; need = 4; break;                                            /* TokenMandatoryPolicy: NO_WRITE_UP */
    default: e = ERROR_INVALID_PARAMETER; break;
    }
    kobj_unref(&t->x.h);
    if (!e) {
        if (uret && copy_to_user((void *)uret, &need, 4)) e = ERROR_NOACCESS;
        else if (!ubuf || len < need) e = ERROR_INSUFFICIENT_BUFFER;
        else if (copy_to_user((void *)ubuf, tmp, need)) e = ERROR_NOACCESS;
    }
    kfree(tmp);
    return e;
}

static u64 sys_token_adjust(u64 h, u64 disable_all, u64 unew, u64 uprev, u64 prevlen, u64 uret)
{
    token_t *t = tok_get(h);
    if (!t) return ERROR_INVALID_HANDLE;
    u32 e = 0, n = 0, np = 0;
    u8 prev[4 + 12 * 40];
    if (!(handle_access(current_process(), h) & 0x20)) e = ERROR_ACCESS_DENIED;        /* TOKEN_ADJUST_PRIVILEGES */
    else if (disable_all) t->enabled = 0;
    else if (!unew || copy_from_user(&n, (void *)unew, 4) || n > 64) e = ERROR_NOACCESS;
    else for (u32 i = 0; i < n; i++) {
        u32 la[3];
        if (copy_from_user(la, (u8 *)unew + 4 + 12 * i, 12)) { e = ERROR_NOACCESS; break; }
        if (la[1] || la[0] > SE_PRIV_MAX || !(t->present & P(la[0]))) { e = ERROR_NOT_ALL_ASSIGNED; continue; }
        u64 bit = P(la[0]);
        u32 was = t->enabled & bit ? 2 : 0;
        if (la[2] & 4) { t->present &= ~bit; t->enabled &= ~bit; }                      /* SE_PRIVILEGE_REMOVED */
        else if (la[2] & 2) t->enabled |= bit;
        else t->enabled &= ~bit;
        if (was != (la[2] & 2) && np < 40) { u32 *q = (u32 *)(prev + 4 + 12 * np++); q[0] = la[0]; q[1] = 0; q[2] = was; }
    }
    kobj_unref(&t->x.h);
    if (e && e != ERROR_NOT_ALL_ASSIGNED) return e;
    *(u32 *)prev = np;
    u32 need = 4 + 12 * np;
    if (uret) copy_to_user((void *)uret, &need, 4);
    if (uprev) { if (prevlen < need) return ERROR_INSUFFICIENT_BUFFER; copy_to_user((void *)uprev, prev, need); }
    return e;
}

static u64 sys_token_dup(u64 h, u64 type, u64 level, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    token_t *t = tok_get(h);
    if (!t) return ERROR_INVALID_HANDLE;
    token_t *d = tok_dup(t);
    kobj_unref(&t->x.h);
    if (!d) return 8;
    d->type = type == 2 ? 2 : 1;
    d->imp_level = (int)level;
    u32 e = give_handle(&d->x.h, se_map_token.all, uout);
    kobj_unref(&d->x.h);
    return e;
}

static u64 sys_thread_token(u64 th, u64 tokh, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = th ? (thread_t *)handle_get(current_process(), th, OBJ_THREAD) : current_thread();
    if (!t) return ERROR_INVALID_HANDLE;
    u32 e = 0;
    token_t *n = NULL;
    if (tokh) {
        token_t *src = tok_get(tokh);
        if (!src) e = ERROR_INVALID_HANDLE;
        else {
            /* acting as someone more powerful needs SeImpersonatePrivilege (or the same user) */
            if (!may_assign_token(src)) e = ERROR_PRIVILEGE_NOT_HELD;
            else { n = tok_dup(src); if (n) n->type = 2; else e = 8; }
            kobj_unref(&src->x.h);
        }
    }
    if (!e) { token_t *old = t->imp_token; t->imp_token = n; se_token_drop(old); }
    if (th) kobj_unref(&t->h);
    return e;
}

static u64 sys_logon(u64 uuser, u64 upw, u64 type, u64 uout, u64 a5, u64 a6)
{
    (void)type; (void)a5; (void)a6;
    char user[128], pw[128];
    if (strncpy_from_user(user, (const char *)uuser, sizeof user) < 0) return ERROR_NOACCESS;
    pw[0] = 0;
    if (upw && strncpy_from_user(pw, (const char *)upw, sizeof pw) < 0) return ERROR_NOACCESS;
    token_t *t;
    u32 e;
    token_t *c = cur_token();
    if (!stricmp_(user, "LocalService") || !stricmp_(user, "LOCAL SERVICE")) {      /* service accounts: for SYSTEM (the SCM) only */
        if (!c || !se_sid_eq(c->user, se_sid_system)) return ERROR_PRIVILEGE_NOT_HELD;
        t = tok_make_system(se_sid_local_service, "LOCAL SERVICE");
        e = t ? 0 : 8;
    } else e = logon(user, pw, 1, &t);
    memset(pw, 0, sizeof pw);
    if (e) { sleep_ms(200); return e; }                                      /* slow down guessing */
    e = give_handle(&t->x.h, se_map_token.all, uout);
    kobj_unref(&t->x.h);
    return e;
}

/* start a process with a token (taken over); out4 like SYS_CREATE_PROCESS */
static u32 create_with(const char *cmd, u64 uenv, u64 flags, u64 uout, token_t *tok)
{
    wchar *env = NULL;
    if (uenv) {
        env = kmalloc(32768);
        if (!env) { se_token_drop(tok); return 8; }
        size_t i = 0;
        for (; i < 16382; i++) {
            if (copy_from_user(&env[i], (wchar *)uenv + i, 2) < 0) { kfree(env); se_token_drop(tok); return ERROR_NOACCESS; }
            if (i && !env[i] && !env[i - 1]) break;
        }
        env[i] = 0; env[i + 1] = 0;
    }
    thread_t *t;
    u32 err;
    process_t *np = process_create_ex(cmd, env, (flags & 4) != 0, &t, &err, tok);
    kfree(env);
    if (!np) return err ? err : 2;
    np->parent = current_process();
    u64 out[4] = { handle_add(current_process(), &np->h), handle_add(current_process(), &t->h), np->pid, t->tid };
    kobj_unref(&np->h);
    kobj_unref(&t->h);
    copy_to_user((void *)uout, out, sizeof out);
    return 0;
}

static u64 sys_create_as(u64 tokh, u64 ucmd, u64 uenv, u64 flags, u64 uout, u64 a6)
{
    (void)a6;
    char *cmd = kmalloc(1024);
    if (!cmd) return 8;
    if (strncpy_from_user(cmd, (const char *)ucmd, 1024) < 0) { kfree(cmd); return ERROR_NOACCESS; }
    token_t *src = tok_get(tokh);
    u32 e = 0;
    if (!src) e = ERROR_INVALID_HANDLE;
    else if (!may_assign_token(src)) e = ERROR_PRIVILEGE_NOT_HELD;
    else {
        token_t *d = tok_dup(src);
        if (!d) e = 8;
        else { d->type = 1; e = create_with(cmd, uenv, flags, uout, d); }
    }
    if (src) kobj_unref(&src->x.h);
    kfree(cmd);
    return e;
}

/* ---- elevation ("runas", requireAdministrator) --------------------------------------------- */
static int console_consent(const char *prog, int need_cred, char *user, int ulen, char *pw, int plen)
{
    char line[128];
    kprintf("\n[User Account Control] Do you want to allow %s to make changes to this device?\n", prog);
    if (need_cred) {
        kprintf("Administrator user name (empty = no): ");
        if (con_readline(line, sizeof line) <= 0) return 0;
        strncpy(user, line, (size_t)ulen - 1); user[ulen - 1] = 0;
        kprintf("Password: ");
        if (con_readline(line, sizeof line) < 0) return 0;
        strncpy(pw, line, (size_t)plen - 1); pw[plen - 1] = 0;
        return 1;
    }
    kprintf("Yes or No? ");
    if (con_readline(line, sizeof line) <= 0) return 0;
    return (line[0] | 0x20) == 'y';
}

void evlog_write(const char *source, u32 type, u32 id, const char *text);

static u64 sys_elevate(u64 ucmd, u64 uenv, u64 flags, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    char *cmd = kmalloc(1024);
    if (!cmd) return 8;
    if (strncpy_from_user(cmd, (const char *)ucmd, 1024) < 0) { kfree(cmd); return ERROR_NOACCESS; }
    token_t *c = current_process()->token, *use = NULL;
    u32 e = 0;
    char prog[128], msg[256];
    {   /* the program's name for the prompt */
        const char *s = cmd, *st;
        int n = 0;
        while (*s == ' ') s++;
        if (*s == '"') { st = ++s; while (*s && *s != '"') s++; } else { st = s; while (*s && *s != ' ') s++; }
        for (const char *q = st; q < s; q++) if (*q == '\\' || *q == '/') st = q + 1;
        for (const char *q = st; q < s && n < 127; q++) prog[n++] = *q;
        prog[n] = 0;
    }
    if (tok_elevated(c)) use = tok_dup(c);                                     /* already elevated: nothing to ask */
    else {
        int filtered_admin = c->elev_type == 3 && c->linked;
        char user[64] = "", pw[128] = "";
        int behaviour = policy("ConsentPromptBehaviorAdmin", 5);
        int r;
        if (filtered_admin && behaviour == 0) r = 1;                           /* policy: elevate without asking */
        else {
            r = wm_consent_prompt ? wm_consent_prompt(prog, cmd, !filtered_admin, user, sizeof user, pw, sizeof pw) : -1;
            if (r < 0) r = console_consent(prog, !filtered_admin, user, sizeof user, pw, sizeof pw);
        }
        if (r <= 0) e = ERROR_CANCELLED;
        else if (filtered_admin) use = tok_dup(c->linked);
        else {
            token_t *lt = NULL;
            u32 rid, fl;
            if (!user[0]) e = ERROR_CANCELLED;
            else if (sam_get(user, &rid, &fl, NULL) || !(fl & SEUF_ADMIN)) e = ERROR_LOGON_FAILURE;
            else e = logon(user, pw, 1, &lt);
            if (!e) { use = lt->linked ? tok_dup(lt->linked) : tok_dup(lt); se_token_drop(lt); }
            memset(pw, 0, sizeof pw);
        }
        fmt_snprintf(msg, sizeof msg, "%s for %s requested by %s (process %u): %s", filtered_admin ? "consent" : "credentials", prog,
                     c->name, current_pid(), e == ERROR_CANCELLED ? "refused" : e ? "logon failed" : "allowed");
        evlog_write("UAC", e ? 2 : 4, e ? 4625 : 4624, msg);
        kprintf("[security] elevation: %s\n", msg);
    }
    if (!e && !use) e = 8;
    if (!e) { use->type = 1; e = create_with(cmd, uenv, flags, uout, use); }
    kfree(cmd);
    return e;
}

/* ---- processes and threads by id ----------------------------------------------------------- */
static u64 sys_open_process(u64 id, u64 access, u64 is_thread, u64 uout, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    process_t *p = NULL;
    thread_t *th = NULL;
    if (is_thread) {
        u64 f = spin_lock_irqsave(&sched_lock);
        for (thread_t *t = all_threads; t; t = t->next_all) if (t->tid == (u32)id && t->proc && t->state != T_DEAD) { th = t; kobj_ref(&t->h); break; }
        spin_unlock_irqrestore(&sched_lock, f);
        if (th) { p = th->proc; if (p) kobj_ref(&p->h); }
    } else p = process_by_pid((u32)id);
    if (!p) { if (th) kobj_unref(&th->h); return ERROR_INVALID_PARAMETER; }
    const se_mapping *m = is_thread ? &se_map_thread : &se_map_process;
    u32 granted = 0, e = 0;
    token_t *c = cur_token();
    if (p == current_process() || (c && (c->enabled & P(SE_PRIV_DEBUG)))) {       /* SeDebugPrivilege opens any process */
        granted = se_map_generic((u32)access, m);
        if (granted & SE_MAXIMUM_ALLOWED) granted = m->all;
    } else e = se_check(p->sd, p->sdlen, (u32)access, m, &granted);
    if (!is_thread && (granted & 0x400)) granted |= 0x1000;                       /* QUERY_INFORMATION implies QUERY_LIMITED */
    if (!e) e = give_handle(is_thread ? &th->h : &p->h, granted, uout);
    kobj_unref(&p->h);
    if (th) kobj_unref(&th->h);
    return e;
}

/* ---- named events, mutexes, semaphores ------------------------------------------------------ */
#define MAXNAMED 128
static struct named { wchar name[96]; int type; kobj *o; u8 *sd; u32 sdlen; } named[MAXNAMED];
static spinlock_t named_lk = SPINLOCK_INIT;
static wchar wup(wchar c) { return c >= 'a' && c <= 'z' ? (wchar)(c - 32) : c; }
static int wname_eq(const wchar *a, const wchar *b)
{
    for (;; a++, b++) { if (wup(*a) != wup(*b)) return 0; if (!*a) return 1; }
}
static const se_mapping *named_map(int type) { return type == SEN_EVENT ? &se_map_event : type == SEN_MUTEX ? &se_map_mutex : &se_map_sem; }

static u64 sys_named(u64 optype, u64 uname, u64 a, u64 b, u64 usd, u64 uout)
{
    int op = (int)(optype & 0xFF), type = (int)(optype >> 8);
    wchar name[96];
    u32 i = 0;
    if (type < SEN_EVENT || type > SEN_SEM) return ERROR_INVALID_PARAMETER;
    for (;; i++) {
        if (i >= 95) return 206;                                               /* ERROR_FILENAME_EXCED_RANGE */
        if (copy_from_user(&name[i], (wchar *)uname + i, 2)) return ERROR_NOACCESS;
        if (!name[i]) break;
    }
    const wchar *nm = name;                                                    /* one namespace: Global\ and Local\ are the same */
    if (i > 7 && wup(nm[0]) == 'G' && wup(nm[5]) == 'L' && nm[6] == '\\') nm += 7;
    else if (i > 6 && wup(nm[0]) == 'L' && wup(nm[4]) == 'L' && nm[5] == '\\') nm += 6;
    if (!*nm) return ERROR_INVALID_PARAMETER;
    /* the object to insert if the name is new */
    kobj *fresh = NULL;
    u8 *sd = NULL;
    u32 sdlen = 0;
    if (op == SEN_CREATE) {
        if (type == SEN_EVENT) { kevent_t *e = kmalloc(sizeof *e); if (e) { kevent_init(e, (int)a, b != 0); fresh = (kobj *)e; } }
        else if (type == SEN_MUTEX) { kmutex *m = kzalloc(sizeof *m); if (m) { obj_init(&m->h, OBJ_MUTEX); if (a) { m->owner = current_thread(); m->count = 1; } fresh = &m->h; } }
        else if ((s32)b > 0 && (s32)a >= 0 && (s32)a <= (s32)b) { ksem *s = kzalloc(sizeof *s); if (s) { obj_init(&s->h, OBJ_SEMAPHORE); s->count = (s32)a; s->max = (s32)b; fresh = &s->h; } }
        else return ERROR_INVALID_PARAMETER;
        if (!fresh) return 8;
        u8 *tmp = kmalloc(2048), *m2 = tmp ? tmp + 1024 : NULL;      /* (kept off the kernel stack) */
        u32 ul = 0;
        if (!tmp) { kobj_unref(fresh); return 8; }
        if (usd) {                                                             /* { u32 len; bytes }: a self-relative descriptor */
            if (copy_from_user(&ul, (void *)usd, 4) || ul > 1024 || copy_from_user(tmp, (u8 *)usd + 4, ul) || !se_sd_len(tmp, ul)) { kobj_unref(fresh); kfree(tmp); return ERROR_INVALID_SECURITY_DESCR; }
            u8 own[256];
            u32 ol = default_sd(cur_token() ? cur_token() : tok_system, 0, own, sizeof own);
            sdlen = se_sd_merge(own, ol, tmp, ul, SE_INFO_DACL, m2, 1024);     /* the creator stays the owner */
            if (sdlen && sdlen <= 1024) { sd = kmalloc(sdlen); if (sd) memcpy(sd, m2, sdlen); }
        } else {
            /* without a descriptor from the program: the creator, SYSTEM and administrators */
            char sddl[400], us[96];
            token_t *c = cur_token() ? cur_token() : tok_system;
            se_sid_format(c->user, us, sizeof us);
            fmt_snprintf(sddl, sizeof sddl, "O:%sD:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;BA)", us, us);
            if (!se_sddl_to_sd(sddl, NULL, tmp, 1024, &sdlen) && sdlen <= 1024) { sd = kmalloc(sdlen); if (sd) memcpy(sd, tmp, sdlen); }
        }
        kfree(tmp);
        if (!sd) { kobj_unref(fresh); return 8; }
    }
    kobj *found = NULL, *dead[8];
    u8 *deadsd[8], *fsd = NULL;
    u32 fsdlen = 0;
    int nd = 0, ftype = 0, inserted = 0;
    u64 f = spin_lock_irqsave(&named_lk);
    int slot = -1;
    for (int k = 0; k < MAXNAMED; k++) {
        struct named *e = &named[k];
        if (!e->o) { if (slot < 0) slot = k; continue; }
        if (e->o->refs == 1 && nd < 8) {                                       /* only the table holds it: nobody has it open */
            dead[nd] = e->o; deadsd[nd++] = e->sd; e->o = NULL; e->sd = NULL;
            if (slot < 0) slot = k;
            continue;
        }
        if (wname_eq(e->name, nm)) { found = e->o; kobj_ref(found); ftype = e->type; fsd = e->sd; fsdlen = e->sdlen; }
    }
    if (!found && fresh && slot >= 0) {
        struct named *e = &named[slot];
        u32 k = 0;
        for (; nm[k]; k++) e->name[k] = nm[k];
        e->name[k] = 0;
        e->type = type; e->o = fresh; e->sd = sd; e->sdlen = sdlen;
        kobj_ref(fresh);                                                       /* the table's reference */
        inserted = 1;
    }
    u8 sdcopy[1024];
    if (found && fsd && fsdlen <= sizeof sdcopy) memcpy(sdcopy, fsd, fsdlen); else fsdlen = 0;
    spin_unlock_irqrestore(&named_lk, f);
    for (int k = 0; k < nd; k++) { kobj_unref(dead[k]); kfree(deadsd[k]); }
    u32 e = 0;
    if (found) {
        if (fresh) { if (type == SEN_MUTEX) ((kmutex *)fresh)->owner = NULL; kobj_unref(fresh); kfree(sd); }
        u32 granted = 0;
        if (ftype != type) e = ERROR_INVALID_HANDLE;
        else e = se_check(fsdlen ? sdcopy : NULL, fsdlen, op == SEN_CREATE ? SE_MAXIMUM_ALLOWED : (u32)usd, named_map(type), &granted);
        if (!e) e = give_handle(found, granted, uout);
        kobj_unref(found);
        return e ? e : op == SEN_CREATE ? ERROR_ALREADY_EXISTS : 0;
    }
    if (op == SEN_OPEN) return 2;
    if (!inserted) { kobj_unref(fresh); kfree(sd); return 8; }
    e = give_handle(fresh, named_map(type)->all, uout);
    kobj_unref(fresh);
    return e;
}
static struct named *named_of(kobj *o)
{
    for (int k = 0; k < MAXNAMED; k++) if (named[k].o == o) return &named[k];
    return NULL;
}

/* ---- file security ----------------------------------------------------------------------------- */
#define MAXFSEC 64
static struct fsec { char path[260]; u8 *sd; u32 len; } fsec[MAXFSEC];
static spinlock_t fsec_lk = SPINLOCK_INIT;
/* What the system volume gets on a file system without ACLs, unless SetFileSecurity said otherwise:
 * the system's own folders (the kernel, programs, DLLs, fonts) are read-only for users - a service
 * program that runs as SYSTEM must not be replaceable by a standard user -, the registry hives are
 * for administrators, the first user's profile is theirs. */
static const struct { const char *path, *sddl; } fsec_builtin[] = {
    { "C:\\PORTALS", "O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)(A;OICI;0x1200a9;;;AU)" },
    { "C:\\EFI", "O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)(A;OICI;0x1200a9;;;AU)" },
    { "C:\\PORTALS\\CONFIG", "O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)" },
    { "C:\\PORTALS\\LOGS", "O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FR;;;BU)" },
    { "C:\\Users\\" CM_USER_NAME, "O:" CM_USER_SID "G:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" CM_USER_SID ")" },
};
#define FSD_MAX 2048

static int path_eq(const char *a, const char *b)
{
    for (;; a++, b++) { if (tolower_((u8)*a) != tolower_((u8)*b)) return 0; if (!*a) return 1; }
}
/* the explicit descriptor set for exactly this path (copied into buf), or 0 */
static u32 fsec_explicit(const char *path, u8 *buf, u32 max)
{
    u32 len = 0;
    u64 f = spin_lock_irqsave(&fsec_lk);
    for (int i = 0; i < MAXFSEC; i++)
        if (fsec[i].sd && path_eq(fsec[i].path, path)) { if (fsec[i].len <= max) { memcpy(buf, fsec[i].sd, fsec[i].len); len = fsec[i].len; } break; }
    spin_unlock_irqrestore(&fsec_lk, f);
    if (len) return len;
    for (unsigned i = 0; i < sizeof fsec_builtin / sizeof fsec_builtin[0]; i++)
        if (path_eq(fsec_builtin[i].path, path)) { if (se_sddl_to_sd(fsec_builtin[i].sddl, NULL, buf, max, &len) || len > max) len = 0; return len; }
    return 0;
}
static u32 fsec_set(const char *path, const u8 *sd, u32 len, int persist)
{
    u8 *n = kmalloc(len);
    if (!n || strlen(path) >= sizeof fsec[0].path) { kfree(n); return 8; }
    memcpy(n, sd, len);
    u8 *old = NULL;
    int slot = -1;
    u64 f = spin_lock_irqsave(&fsec_lk);
    for (int i = 0; i < MAXFSEC; i++) {
        if (fsec[i].sd && path_eq(fsec[i].path, path)) { slot = i; break; }
        if (!fsec[i].sd && slot < 0) slot = i;
    }
    if (slot >= 0) { old = fsec[slot].sd; strcpy(fsec[slot].path, path); fsec[slot].sd = n; fsec[slot].len = len; }
    spin_unlock_irqrestore(&fsec_lk, f);
    if (slot < 0) { kfree(n); return 8; }
    kfree(old);
    if (persist) cm_kset(FSEC_KEY, path, 3, sd, len);
    return 0;
}
/* The descriptor that applies to a file or folder (kmalloc'd). */
static u8 *file_sd(const char *full, int is_dir, u32 *len)
{
    u8 *cur = kmalloc(FSD_MAX), *nxt = kmalloc(FSD_MAX), *ex = kmalloc(FSD_MAX);
    u32 cl = 0;
    *len = 0;
    if (!cur || !nxt || !ex) { kfree(cur); kfree(nxt); kfree(ex); return NULL; }
    u32 el = fsec_explicit(full, ex, FSD_MAX);
    if (!el && vfs_get_security && !vfs_get_security(full, cur, FSD_MAX, &cl) && cl && se_sd_len(cur, cl)) {
        kfree(nxt); kfree(ex);                                    /* NTFS: the file's own descriptor from $Secure */
        *len = cl;
        return cur;
    }
    /* fold from the volume's root: "Everyone: full control" unless something was set on the way */
    char prefix[264];
    size_t n = strlen(full);
    se_sddl_to_sd("O:BAG:SYD:(A;OICI;FA;;;WD)", NULL, cur, FSD_MAX, &cl);
    if (n >= 3 && n < sizeof prefix) {
        memcpy(prefix, full, 3); prefix[3] = 0;
        el = fsec_explicit(prefix, ex, FSD_MAX);
        if (el) { u32 nl = se_inherit(NULL, 0, ex, el, 1, nxt, FSD_MAX); if (nl <= FSD_MAX) { u8 *t = cur; cur = nxt; nxt = t; cl = nl; } }
        for (size_t i = 3; i < n; ) {
            size_t j = i;
            while (j < n && full[j] != '\\') j++;
            if (j > i) {
                memcpy(prefix, full, j); prefix[j] = 0;
                el = fsec_explicit(prefix, ex, FSD_MAX);
                u32 nl = se_inherit(cur, cl, el ? ex : NULL, el, j < n || is_dir, nxt, FSD_MAX);
                if (nl > FSD_MAX) break;
                u8 *t = cur; cur = nxt; nxt = t; cl = nl;
            }
            i = j + 1;
        }
    }
    kfree(nxt); kfree(ex);
    *len = cl;
    return cur;
}
static void parent_of(const char *full, char *out, u32 max)
{
    strncpy(out, full, max - 1); out[max - 1] = 0;
    char *s = strrchr(out, '\\');
    if (s && s > out + 2) *s = 0; else if (s) s[1] = 0;
}
static u32 file_check(const char *full, int is_dir, u32 desired)
{
    u32 len, g;
    u8 *sd = file_sd(full, is_dir, &len);
    if (!sd) return 8;
    u32 e = se_check(sd, len, desired, &se_map_file, &g);
    kfree(sd);
    return e;
}
static int file_stat(const char *full, int *is_dir)
{
    vfs_info_ *vi = kmalloc(sizeof *vi + 64);
    int ok = vi && vfs_stat && vfs_stat(full, vi) == 0;
    if (ok) *is_dir = (vi->attr & 0x10) != 0;
    kfree(vi);
    return ok;
}
/* fs/win32/files_sys.c, CreateFile from a program: wf access bits (1 read, 2 write, 4 append, 8 delete) */
u32 se_file_access(const char *full, u32 wf_access, u32 disp, u32 flags)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    int is_dir = 0, exists = file_stat(full, &is_dir);
    if (flags & 0x02000000) {                                    /* FILE_FLAG_BACKUP_SEMANTICS + the privileges */
        if ((t->enabled & P(SE_PRIV_RESTORE)) && (t->enabled & P(SE_PRIV_BACKUP))) return 0;
        if ((t->enabled & P(SE_PRIV_BACKUP)) && !(wf_access & ~1u) && exists && disp == 3) return 0;
    }
    if (!exists) {
        if (disp == 3 || disp == 5) return 0;                    /* the file system says "not found" */
        char par[264];
        parent_of(full, par, sizeof par);
        return file_check(par, 1, 0x2);                          /* FILE_ADD_FILE */
    }
    u32 want = 0;
    if (wf_access & 1) want |= is_dir ? 0x1 : 0x120089;
    if (wf_access & 2) want |= 0x120116;
    if (wf_access & 4) want |= 0x100004;
    if (wf_access & 8) want |= SE_DELETE;
    if (disp == 2 || disp == 5) want |= 0x2;                     /* CREATE_ALWAYS / TRUNCATE_EXISTING rewrite it */
    if (!want) return 0;
    u32 e = file_check(full, is_dir, want);
    if (e && (want & SE_DELETE) && !(want & ~SE_DELETE)) {       /* or FILE_DELETE_CHILD on the folder */
        char par[264];
        parent_of(full, par, sizeof par);
        e = file_check(par, 1, 0x40);
    }
    return e;
}
/* op: 0 mkdir, 1 rmdir, 2 delete, 3 rename (the source), 4 set attributes */
u32 se_file_op(const char *full, int op)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    char par[264];
    parent_of(full, par, sizeof par);
    if (op == 0) return file_check(par, 1, 0x4);                 /* FILE_ADD_SUBDIRECTORY */
    int is_dir = 0;
    if (!file_stat(full, &is_dir)) return 0;
    if (op == 4) return file_check(full, is_dir, 0x100);         /* FILE_WRITE_ATTRIBUTES */
    if (!file_check(full, is_dir, SE_DELETE)) return 0;
    return file_check(par, 1, 0x40);                             /* or FILE_DELETE_CHILD on the folder */
}

/* ---- Get/SetSecurityInfo ------------------------------------------------------------------------- */
static u32 need_for(u32 info, int set)
{
    if (!set) return SE_READ_CONTROL | (info & SE_INFO_SACL ? SE_ACCESS_SYSTEM_SECURITY : 0);
    return (info & (SE_INFO_OWNER | SE_INFO_GROUP | SE_INFO_LABEL) ? SE_WRITE_OWNER : 0) | (info & SE_INFO_DACL ? SE_WRITE_DAC : 0) |
           (info & SE_INFO_SACL ? SE_ACCESS_SYSTEM_SECURITY : 0);
}
static u32 user_path(u64 upath, char *full)
{
    char raw[520];
    if (strncpy_from_user(raw, (const char *)upath, sizeof raw) < 0) return ERROR_NOACCESS;
    raw[sizeof raw - 1] = 0;
    if (!vfs_full_path) return 3;
    process_t *p = current_process();
    int e = vfs_full_path(p && p->cwd[0] ? p->cwd : "C:\\", raw, full, 260);
    return e ? (u32)e : 0;
}
static u64 sys_security(u64 kind, u64 target, u64 info, u64 ubuf, u64 len, u64 uneed, int set)
{
    u8 *sd = kmalloc(FSD_MAX), *in = NULL;
    u32 sl = 0, e = 0;
    if (!sd) return 8;
    if (set) {
        in = kmalloc(FSD_MAX);
        if (!in || len > FSD_MAX || len < 20 || copy_from_user(in, (void *)ubuf, len) || !se_sd_len(in, (u32)len)) { kfree(sd); kfree(in); return ERROR_INVALID_SECURITY_DESCR; }
    }
    /* a new owner must be the caller (or one of its groups) unless it holds SeRestorePrivilege */
    if (set && (info & SE_INFO_OWNER)) {
        se_sd_view v;
        token_t *c = cur_token();
        tview tv;
        se_sd_parse(in, (u32)len, &v);
        if (c) { tok_view(c, &tv); if (!v.owner || (!se_token_has(&tv.v, v.owner, 0) && !(c->enabled & P(SE_PRIV_RESTORE)))) { kfree(sd); kfree(in); return 1307; } }
    }
    if (kind == SEK_FILE) {
        char full[264];
        int is_dir = 0;
        e = user_path(target, full);
        if (!e && !file_stat(full, &is_dir)) e = 2;
        u8 *eff = e ? NULL : file_sd(full, is_dir, &sl);
        if (!e && !eff) e = 8;
        if (!e) e = se_check(eff, sl, need_for((u32)info, set), &se_map_file, &(u32){ 0 });
        if (!e && !set) memcpy(sd, eff, sl);
        if (!e && set) {
            u32 ml = se_sd_merge(eff, sl, in, (u32)len, (u32)info, sd, FSD_MAX);
            if (!ml || ml > FSD_MAX) e = ERROR_INVALID_SECURITY_DESCR;
            else {
                size_t n = strlen(full);
                if (n > 3 && full[n - 1] == '\\') full[n - 1] = 0;
                e = fsec_set(full, sd, ml, 1);
            }
        }
        kfree(eff);
    } else if (kind == SEK_HANDLE) {
        process_t *p = current_process();
        kobj *o = handle_get(p, target, 0);
        u32 need = need_for((u32)info, set), acc = handle_access(p, target);
        if (!o) e = ERROR_INVALID_HANDLE;
        else if (o->type == OBJ_PROCESS || o->type == OBJ_THREAD) {
            process_t *tp = o->type == OBJ_PROCESS ? (process_t *)o : ((thread_t *)o)->proc;
            if (!tp || !tp->sd) e = ERROR_INVALID_HANDLE;
            else if ((acc & need) != need && se_check(tp->sd, tp->sdlen, need, &se_map_process, &(u32){ 0 })) e = ERROR_ACCESS_DENIED;
            else if (!set) { sl = tp->sdlen; memcpy(sd, tp->sd, sl); }
            else {
                u32 ml = se_sd_merge(tp->sd, tp->sdlen, in, (u32)len, (u32)info & ~SE_INFO_LABEL, sd, FSD_MAX);
                u8 *n = ml && ml <= FSD_MAX ? kmalloc(ml) : NULL;
                if (!n) e = ERROR_INVALID_SECURITY_DESCR;
                else { memcpy(n, sd, ml); u8 *old = tp->sd; tp->sd = n; tp->sdlen = ml; kfree(old); }
            }
        } else if (o->type == OBJ_EVENT || o->type == OBJ_MUTEX || o->type == OBJ_SEMAPHORE) {
            u8 *n = NULL, *old = NULL;
            u32 ml = 0;
            for (int pass = 0; pass < 2 && !e; pass++) {
                u64 f = spin_lock_irqsave(&named_lk);
                struct named *ne = named_of(o);
                if (!ne) e = ERROR_INVALID_HANDLE;                           /* unnamed objects have no descriptor */
                else if (pass == 0) { sl = ne->sdlen; memcpy(sd, ne->sd, sl); }
                else if (set && n) { old = ne->sd; ne->sd = n; ne->sdlen = ml; n = NULL; }
                spin_unlock_irqrestore(&named_lk, f);
                if (e || pass) break;
                if ((acc & need) != need && se_check(sd, sl, need, named_map(SEN_EVENT), &(u32){ 0 })) e = ERROR_ACCESS_DENIED;
                if (!e && set) {
                    u8 *m = kmalloc(FSD_MAX);
                    ml = m ? se_sd_merge(sd, sl, in, (u32)len, (u32)info, m, FSD_MAX) : 0;
                    if (!ml || ml > FSD_MAX) e = ERROR_INVALID_SECURITY_DESCR; else n = m;
                    if (e) kfree(m);
                }
                if (!set) break;
            }
            kfree(old); kfree(n);
        } else if (o->type == OBJ_EXT && ((kobj_ext *)o)->destroy == tok_destroy) {
            if (set) e = ERROR_ACCESS_DENIED;
            else sl = default_sd((token_t *)o, 0, sd, FSD_MAX);
        } else {                                                              /* a registry key? */
            sl = set ? (u32)len : 0;
            if (set) memcpy(sd, in, len);
            e = cm_key_security(target, set, (u32)info, sd, &sl, FSD_MAX);
        }
        if (o) kobj_unref(o);
    } else e = ERROR_INVALID_PARAMETER;
    if (!e && !set) {
        /* only the parts that were asked for */
        u8 *out = kmalloc(FSD_MAX);
        se_sd_view v;
        if (!out || se_sd_parse(sd, sl, &v)) e = 8;
        else {
            u32 ol = se_sd_build(out, FSD_MAX, v.control & (SE_DACL_PROTECTED | SE_DACL_AUTO_INHERITED), info & SE_INFO_OWNER ? v.owner : NULL,
                                 info & SE_INFO_GROUP ? v.group : NULL, info & (SE_INFO_SACL | SE_INFO_LABEL) ? v.sacl : NULL,
                                 info & SE_INFO_DACL ? v.dacl : NULL);
            if ((info & SE_INFO_DACL) && (v.control & SE_DACL_PRESENT) && !v.dacl) out[2] |= SE_DACL_PRESENT;
            if (uneed && copy_to_user((void *)uneed, &ol, 4)) e = ERROR_NOACCESS;
            else if (len < ol) e = ERROR_INSUFFICIENT_BUFFER;
            else if (copy_to_user((void *)ubuf, out, ol)) e = ERROR_NOACCESS;
        }
        kfree(out);
    }
    kfree(sd); kfree(in);
    return e;
}
static u64 sys_get_security(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6) { return sys_security(a1, a2, a3, a4, a5, a6, 0); }
static u64 sys_set_security(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6) { (void)a6; return sys_security(a1, a2, a3, a4, a5, 0, 1); }

/* ---- the account database for programs --------------------------------------------------- */
static int caller_is_admin(void)
{
    token_t *c = cur_token();
    if (!c) return 1;
    tview tv;
    tok_view(c, &tv);
    return se_token_has(&tv.v, se_sid_admins, 0);
}
static void fill_info(se_user_info *ui, const char *name, u32 rid, u32 flags)
{
    memset(ui, 0, sizeof *ui);
    strncpy(ui->name, name, sizeof ui->name - 1);
    ui->rid = rid; ui->flags = flags;
    user_sid(rid, ui->sid);
}
static u64 sys_user(u64 op, u64 a, u64 b, u64 c, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    char name[64], pw[128], real[64];
    se_user_info ui;
    u32 rid, flags;
    switch (op) {
    case SEU_ENUM:
        if (cm_kenum(SAM, (u32)a, 0, name, sizeof name)) return ERROR_NO_MORE_ITEMS;
        if (sam_get(name, &rid, &flags, real)) return ERROR_NO_MORE_ITEMS;
        fill_info(&ui, real, rid, flags);
        return copy_to_user((void *)b, &ui, sizeof ui) ? ERROR_NOACCESS : 0;
    case SEU_ADD: case SEU_SETPW: case SEU_DEL:
        if (strncpy_from_user(name, (const char *)a, sizeof name) < 0) return ERROR_NOACCESS;
        pw[0] = 0;
        if (op != SEU_DEL && b && strncpy_from_user(pw, (const char *)b, sizeof pw) < 0) return ERROR_NOACCESS;
        if (!caller_is_admin()) {
            /* a user may change their own password */
            token_t *t = cur_token();
            if (!(op == SEU_SETPW && t && !stricmp_(t->name, name))) return ERROR_ACCESS_DENIED;
        }
        if (op == SEU_ADD) {
            u32 e = sam_add(name, pw, (u32)c & (SEUF_ADMIN | SEUF_DISABLED), 0);
            if (!e) { char m[128]; fmt_snprintf(m, sizeof m, "account %s created%s", name, (c & SEUF_ADMIN) ? " (administrator)" : ""); evlog_write("SAM", 4, 4720, m); }
            return e;
        }
        if (sam_get(name, &rid, &flags, NULL)) return ERROR_NO_SUCH_USER;
        if (op == SEU_SETPW) { sam_set_pw(name, pw); return 0; }
        if (rid == 1001) return ERROR_ACCESS_DENIED;                           /* the first administrator stays */
        { char path[160]; sam_path(name, path, sizeof path); cm_kdel(path, NULL); }
        return 0;
    case SEU_BYNAME:
        if (strncpy_from_user(name, (const char *)a, sizeof name) < 0) return ERROR_NOACCESS;
        if (sam_get(name, &rid, &flags, real)) return ERROR_NONE_MAPPED;
        fill_info(&ui, real, rid, flags);
        return copy_to_user((void *)b, &ui, sizeof ui) ? ERROR_NOACCESS : 0;
    case SEU_BYSID: {
        u8 sid[SE_MAX_SID], dom[SE_MAX_SID];
        if (copy_from_user(sid, (void *)a, 8) || sid[1] > 15 || copy_from_user(sid, (void *)a, 8 + 4u * sid[1])) return ERROR_NOACCESS;
        user_sid(0, dom);
        if (sid[1] != dom[1] || memcmp(sid, dom, se_sid_len(dom) - 4)) return ERROR_NONE_MAPPED;
        rid = *(u32 *)(sid + se_sid_len(sid) - 4);
        if (sam_by_rid(rid, real, &flags)) return ERROR_NONE_MAPPED;
        fill_info(&ui, real, rid, flags);
        return copy_to_user((void *)b, &ui, sizeof ui) ? ERROR_NOACCESS : 0;
    }
    }
    return ERROR_INVALID_PARAMETER;
}

static u64 sys_info(u64 op, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    token_t *c = cur_token();
    if (!c) return 0;
    return op == 0 ? (u64)tok_elevated(c) : op == 1 ? c->il : (u64)caller_is_admin();
}

/* ---- the event log ---------------------------------------------------------------------------- */
#define LOG_DIR "C:\\PORTALS\\LOGS"
#define LOG_FILE LOG_DIR "\\events.log"
static volatile u32 evlog_lk;
static void civil(u64 ft, int *Y, int *M, int *D, int *h, int *m, int *s)
{
    u64 secs = ft / 10000000ull;
    s64 days = (s64)(secs / 86400) - 134774;                 /* days since 1970-01-01 */
    u32 rem = (u32)(secs % 86400);
    *h = (int)(rem / 3600); *m = (int)(rem % 3600 / 60); *s = (int)(rem % 60);
    s64 z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = (u32)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *D = (int)(doy - (153 * mp + 2) / 5 + 1);
    *M = (int)(mp < 10 ? mp + 3 : mp - 9);
    *Y = (int)((s64)yoe + era * 400 + (*M <= 2));
}
void evlog_write(const char *source, u32 type, u32 id, const char *text)
{
    if (!vfs_open || !vfs_write || !vfs_seek) return;
    char *line = kmalloc(1200);
    if (!line) return;
    int Y, M, D, h, m, s;
    civil(filetime_now(), &Y, &M, &D, &h, &m, &s);
    const char *tn = type == 1 ? "ERROR" : type == 2 ? "WARNING" : type == 4 ? "INFO" : type == 8 ? "AUDIT+" : type == 16 ? "AUDIT-" : "INFO";
    int n = fmt_snprintf(line, 1190, "%04d-%02d-%02d %02d:%02d:%02d  %-7s  %-16s  %5u  %s", Y, M, D, h, m, s, tn, source, id & 0xFFFF, text);
    if (n > 1190) n = 1190;
    for (int i = 0; i < n; i++) if (line[i] == '\n' || line[i] == '\r') line[i] = ' ';
    line[n++] = '\r'; line[n++] = '\n';
    while (__atomic_exchange_n(&evlog_lk, 1, __ATOMIC_ACQUIRE)) sleep_ms(1);
    vfs_file *f;
    int e = vfs_open(LOG_FILE, 3, 4, 0, &f);                 /* read + write, OPEN_ALWAYS */
    if (e && e != 183 && vfs_mkdir) { vfs_mkdir(LOG_DIR); e = vfs_open(LOG_FILE, 3, 4, 0, &f); }
    if (!e || e == 183) {
        u32 done;
        vfs_seek(f, 0, 2, NULL);
        vfs_write(f, line, (u32)n, &done);
        vfs_close(f);
    }
    __atomic_store_n(&evlog_lk, 0, __ATOMIC_RELEASE);
    kfree(line);
}
static u64 sys_eventlog(u64 usrc, u64 type, u64 id, u64 utext, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    char src[64];
    char *text = kmalloc(1024);
    if (!text) return 8;
    if (strncpy_from_user(src, (const char *)usrc, sizeof src) < 0 || strncpy_from_user(text, (const char *)utext, 1024) < 0) { kfree(text); return ERROR_NOACCESS; }
    src[sizeof src - 1] = 0; text[1023] = 0;
    evlog_write(src, (u32)type, (u32)id, text);
    kfree(text);
    return 0;
}
static void eventlog_cmd(const char *args)
{
    while (*args == ' ') args++;
    if (!vfs_open) { kprintf("no file system\n"); return; }
    vfs_file *f;
    if (!strncmp(args, "clear", 5)) {
        f = NULL;
        int ce = vfs_open(LOG_FILE, 3, 2, 0, &f);
        if ((!ce || ce == 183) && f) vfs_close(f);
        kprintf("The event log was cleared.\n");
        return;
    }
    if (!strncmp(args, "write ", 6)) { evlog_write("shell", 4, 1, args + 6); return; }
    u32 want = (u32)strtoull(args, NULL, 10);
    if (!want) want = 20;
    if (vfs_open(LOG_FILE, 1, 3, 0, &f)) { kprintf("The event log is empty (%s).\n", LOG_FILE); return; }
    u64 size = 0;
    vfs_seek(f, 0, 2, &size);
    u64 start = size > 16384 ? size - 16384 : 0;
    char *buf = kmalloc(16385);
    u32 got = 0;
    vfs_seek(f, (long long)start, 0, NULL);
    if (buf) { u32 n = 0; while (got < 16384 && !vfs_read(f, buf + got, 16384 - got, &n) && n) got += n; }
    vfs_close(f);
    if (!buf) return;
    buf[got] = 0;
    u32 lines = 0;
    char *p = buf + got;
    while (p > buf) { if (p[-1] == '\n' && p != buf + got && ++lines >= want) break; p--; }
    kprintf("Event log %s (last %u):\n%s", LOG_FILE, want, p);
    kfree(buf);
}

/* ---- the shell --------------------------------------------------------------------------------- */
static const char *priv_name(u32 i)
{
    static const char *const n[] = { 0, 0, "SeCreateTokenPrivilege", "SeAssignPrimaryTokenPrivilege", "SeLockMemoryPrivilege",
        "SeIncreaseQuotaPrivilege", "SeMachineAccountPrivilege", "SeTcbPrivilege", "SeSecurityPrivilege", "SeTakeOwnershipPrivilege",
        "SeLoadDriverPrivilege", "SeSystemProfilePrivilege", "SeSystemtimePrivilege", "SeProfileSingleProcessPrivilege",
        "SeIncreaseBasePriorityPrivilege", "SeCreatePagefilePrivilege", "SeCreatePermanentPrivilege", "SeBackupPrivilege",
        "SeRestorePrivilege", "SeShutdownPrivilege", "SeDebugPrivilege", "SeAuditPrivilege", "SeSystemEnvironmentPrivilege",
        "SeChangeNotifyPrivilege", "SeRemoteShutdownPrivilege", "SeUndockPrivilege", "SeSyncAgentPrivilege",
        "SeEnableDelegationPrivilege", "SeManageVolumePrivilege", "SeImpersonatePrivilege", "SeCreateGlobalPrivilege",
        "SeTrustedCredManAccessPrivilege", "SeRelabelPrivilege", "SeIncreaseWorkingSetPrivilege", "SeTimeZonePrivilege",
        "SeCreateSymbolicLinkPrivilege", "SeDelegateSessionUserImpersonatePrivilege" };
    return i <= SE_PRIV_MAX ? n[i] : NULL;
}
static void print_token(const token_t *t)
{
    char sid[96];
    se_sid_format(t->user, sid, sizeof sid);
    kprintf("user: PORTALS\\%s  %s\n", t->name, sid);
    kprintf("integrity: %s (S-1-16-%u), %s\n", t->il >= SE_IL_SYSTEM ? "System" : t->il >= SE_IL_HIGH ? "High" : t->il >= SE_IL_MEDIUM ? "Medium" : "Low",
            t->il, t->elev_type == 2 ? "elevated (full token)" : t->elev_type == 3 ? "not elevated (filtered administrator token)" : tok_elevated(t) ? "elevated" : "not elevated");
    for (int i = 0; i < t->ngroups; i++) {
        se_sid_format(t->gsid[i], sid, sizeof sid);
        kprintf("group: %-16s %s\n", sid, t->gattr[i] & SE_GROUP_DENY_ONLY ? "deny only" : t->gattr[i] & SE_GROUP_OWNER ? "enabled, owner" : "enabled");
    }
    for (u32 i = 2; i <= SE_PRIV_MAX; i++) if (t->present & P(i)) kprintf("privilege: %-32s %s\n", priv_name(i), t->enabled & P(i) ? "enabled" : "disabled");
}
static void whoami_cmd(const char *args)
{
    (void)args;
    if (!tok_shell) { kprintf("no logon session\n"); return; }
    kprintf("The shell is an elevated console of:\n");
    print_token(tok_shell);
}
static const char *word(const char *s, char *out, size_t max)
{
    while (*s == ' ') s++;
    size_t n = 0;
    while (*s && *s != ' ') { if (n + 1 < max) out[n++] = *s; s++; }
    out[n] = 0;
    while (*s == ' ') s++;
    return s;
}
/* runas [/user:NAME] [/limited | /elevated | /system | /service] [/bg] program args */
static void runas_cmd(const char *args)
{
    char w[80], user[64] = "";
    int mode = 0, bg = 0;
    const char *p = args;
    for (;;) {
        const char *n = word(p, w, sizeof w);
        if (w[0] != '/') break;
        if (!strncmp(w, "/user:", 6)) strcpy(user, w + 6);
        else if (!strcmp(w, "/limited")) mode = 1;
        else if (!strcmp(w, "/elevated")) mode = 2;
        else if (!strcmp(w, "/system")) mode = 3;
        else if (!strcmp(w, "/service")) mode = 4;
        else if (!strcmp(w, "/bg")) bg = 1;
        else { kprintf("runas: unknown option %s\n", w); return; }
        p = n;
    }
    if (!*p) {
        kprintf("usage: runas [/user:NAME] [/limited|/elevated|/system|/service] [/bg] <program> [args]\n"
                "  /limited: the filtered (UAC) token; /system: LocalSystem; /service: LocalService\n");
        return;
    }
    token_t *t = NULL;
    if (mode == 3) t = tok_dup(tok_system);
    else if (mode == 4) t = tok_make_system(se_sid_local_service, "LOCAL SERVICE");
    else {
        token_t *l = NULL;
        u32 e = logon(user[0] ? user : CM_USER_NAME, "", 0, &l);            /* the console is trusted: no password */
        if (e) { kprintf("runas: no such user %s (error %u)\n", user, e); return; }
        if (mode == 0) mode = user[0] ? 1 : 2;
        t = mode == 2 && l->linked ? tok_dup(l->linked) : tok_dup(l);
        if (mode == 2 && !tok_elevated(t)) kprintf("runas: %s is not an administrator; running with the standard token\n", l->name);
        se_token_drop(l);
    }
    if (!t) return;
    shell_run_token(p, bg, t);
}
static void users_cmd(const char *args)
{
    char w[64], name[64], pw[128];
    const char *p = word(args, w, sizeof w);
    if (!strcmp(w, "add") || !strcmp(w, "addadmin")) {
        p = word(p, name, sizeof name);
        word(p, pw, sizeof pw);
        u32 e = sam_add(name, pw, !strcmp(w, "addadmin") ? SEUF_ADMIN : 0, 0);
        kprintf(e ? "users: error %u\n" : "The account was created.\n", e);
        return;
    }
    if (!strcmp(w, "del")) {
        char path[160];
        u32 rid, fl;
        word(p, name, sizeof name);
        if (sam_get(name, &rid, &fl, NULL) || rid == 1001) { kprintf("users: cannot delete %s\n", name); return; }
        sam_path(name, path, sizeof path);
        cm_kdel(path, NULL);
        kprintf("The account was deleted.\n");
        return;
    }
    if (!strcmp(w, "passwd")) {
        u32 rid, fl;
        p = word(p, name, sizeof name);
        word(p, pw, sizeof pw);
        if (sam_get(name, &rid, &fl, NULL)) { kprintf("users: no such user\n"); return; }
        sam_set_pw(name, pw);
        kprintf("The password was changed.\n");
        return;
    }
    kprintf("  RID   TYPE           PASSWORD  NAME\n");
    for (u32 i = 0; !cm_kenum(SAM, i, 0, name, sizeof name); i++) {
        u32 rid, fl, sz = 0;
        char real[64], path[160];
        if (sam_get(name, &rid, &fl, real)) continue;
        sam_path(name, path, sizeof path);
        int has = cm_kget(path, "Hash", NULL, NULL, &sz) == 0 && sz;
        kprintf("  %-5u %-14s %-9s %s%s\n", rid, fl & SEUF_ADMIN ? "administrator" : "standard user", has ? "set" : "none", real, fl & SEUF_DISABLED ? " (disabled)" : "");
    }
    kprintf("(users add|addadmin <name> [password], users del <name>, users passwd <name> [password])\n");
}

/* ---- start-up ------------------------------------------------------------------------------------- */
u32 kapi_process_start_token(const char *cmdline, token_t *tok)
{
    u32 err = 0;
    process_t *p = process_create_ex(cmdline, NULL, 0, NULL, &err, tok);
    if (!p) return 0;
    u32 pid = p->pid;
    kobj_unref(&p->h);
    return pid;
}
/* process.c kapi_process_start (the desktop's Start menu): the filtered token when UAC is on */
token_t *se_desktop_token(void) { return tok_desktop ? tok_dup(tok_desktop) : NULL; }

void se_boot(void)
{
    if (se_ready) return;
    tok_system = tok_make_system(se_sid_system, "SYSTEM");
    u32 rid, flags;
    if (sam_get(CM_USER_NAME, &rid, &flags, NULL)) {              /* first start: the administrator of this machine */
        sam_add(CM_USER_NAME, "", SEUF_ADMIN, 1001);
        cm_kset(POLICY_KEY, NULL, 0, NULL, 0);
    }
    u32 one = 1, five = 5, sz = 4, v;
    if (cm_kget(POLICY_KEY, "EnableLUA", NULL, &v, &sz)) cm_kset(POLICY_KEY, "EnableLUA", 4, &one, 4);
    sz = 4;
    if (cm_kget(POLICY_KEY, "ConsentPromptBehaviorAdmin", NULL, &v, &sz)) cm_kset(POLICY_KEY, "ConsentPromptBehaviorAdmin", 4, &five, 4);
    /* file descriptors set earlier (SetFileSecurity on volumes without ACLs) */
    char path[264];
    for (u32 i = 0; !cm_kenum(FSEC_KEY, i, 1, path, sizeof path); i++) {
        u8 sd[FSD_MAX];
        u32 len = sizeof sd;
        if (!cm_kget(FSEC_KEY, path, NULL, sd, &len) && se_sd_len(sd, len)) fsec_set(path, sd, len, 0);
    }
    token_t *l = NULL;
    logon(CM_USER_NAME, "", 0, &l);
    if (l) {
        tok_shell = l->linked ? tok_dup(l->linked) : tok_dup(l);
        tok_desktop = l;                                          /* filtered when EnableLUA = 1 */
    } else tok_shell = tok_dup(tok_system);
    se_ready = 1;
    kprintf("[security] logon: PORTALS\\%s (administrator); the shell is elevated, desktop programs get the %s token\n", CM_USER_NAME,
            tok_desktop && !tok_elevated(tok_desktop) ? "filtered" : "full");
    /* the service control manager (services.exe) runs as SYSTEM; wait until it listens */
    if (fs_find("\\PORTALS\\APPS\\services.exe") || (vfs_stat && file_stat("C:\\PORTALS\\APPS\\services.exe", &(int){ 0 }))) {
        u32 pid = kapi_process_start_token("services.exe", tok_dup(tok_system));
        for (int i = 0; pid && lpc_port_exists && i < 500 && !lpc_port_exists("\\PORTALS\\scm"); i++) sleep_ms(10);
        if (pid && lpc_port_exists) sleep_ms(30);
    }
}

static int se_init(void)
{
    static const struct { u32 nr; ksyscall_fn fn; } tab[] = {
        { SE_SYS_OPEN_TOKEN, sys_open_token }, { SE_SYS_TOKEN_QUERY, sys_token_query }, { SE_SYS_TOKEN_ADJUST, sys_token_adjust },
        { SE_SYS_TOKEN_DUP, sys_token_dup }, { SE_SYS_THREAD_TOKEN, sys_thread_token }, { SE_SYS_LOGON, sys_logon },
        { SE_SYS_CREATE_AS, sys_create_as }, { SE_SYS_ELEVATE, sys_elevate }, { SE_SYS_GET_SECURITY, sys_get_security },
        { SE_SYS_SET_SECURITY, sys_set_security }, { SE_SYS_OPEN_PROCESS, sys_open_process }, { SE_SYS_NAMED, sys_named },
        { SE_SYS_USER, sys_user }, { SE_SYS_EVENTLOG, sys_eventlog }, { SE_SYS_INFO, sys_info },
    };
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) ksyscall_register(tab[i].nr, tab[i].fn);
    kapi_shell_command("whoami", "the user, groups and privileges of the shell's token", whoami_cmd);
    kapi_shell_command("runas", "runas [/user:NAME] [/limited|/elevated|/system|/service] <program>: run as someone else", runas_cmd);
    kapi_shell_command("users", "the local accounts: users [add|addadmin|del|passwd <name> [password]]", users_cmd);
    kapi_shell_command("eventlog", "eventlog [N | clear | write text]: the last N lines of C:\\PORTALS\\LOGS\\events.log", eventlog_cmd);
    return 0;
}
static driver_t se_driver = { "security", se_init, NULL };
KAPI_DRIVER(se_driver);
