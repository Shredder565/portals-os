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
 *   Session    one interactive session: se_session_logon (the logon screen,
 *              win32/logon) loads the user's profile - the registry hive
 *              C:\Users\<name>\NTUSER.DAT (cm.c cm_user_profile), the folders
 *              with an ACL for that user - and makes the user's token the one
 *              desktop programs start with; se_session_logoff ends them.
 *   Privileges SE_SYS_PRIV: shutdown, the system time, loading drivers ask for
 *              their privilege; SE_SYS_CREATE_SD carries lpSecurityAttributes
 *              to the next object a thread creates.
 *
 * Shell: whoami, runas, users, eventlog.
 */
#include "core.h"
u32 se_set_time(u64 ft);
void time_was_set(void) __attribute__((weak));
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
extern int con_noecho;                       /* console.c: con_readline shows nothing (a password) */
int  wm_consent_prompt(const char *program, const char *path, int need_cred, char *user, int ulen, char *pw, int plen) __attribute__((weak));
int  lpc_port_exists(const char *name) __attribute__((weak));
u32  section_security(kobj *o, int set, u32 info, u8 *sd, u32 *len, u32 max, u32 hacc) __attribute__((weak));
int  cm_user_profile(const char *sid, const char *name, int create);          /* cm.c: 0 = hive-backed, 1 = in memory only */
void cm_shutdown(void);
u32  process_pids(u32 *out, u32 max);                                          /* process.c */
void logon_request(int what) __attribute__((weak));                          /* win32/logon: 1 lock, 2 sign out */
void sys_reset(int shutdown);                                                  /* main.c */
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
#define WINLOGON_KEY "MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon"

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
u32 kapi_process_start_token(const char *cmdline, struct token *tok);
struct token *se_desktop_token(void);
void evlog_write(const char *source, u32 type, u32 id, const char *text);
static int caller_is_admin(void);
static void profile_create(const struct token *t);
/* the interactive session (one at a time): who is signed in on the desktop */
static struct { char name[64], sid[96], profile[128]; u32 logon_id; int active, locked; } sess;
static spinlock_t sess_lk = SPINLOCK_INIT;
void (*volatile se_session_hook)(const char *sid);               /* win32/nls/kernel/kbd.c: someone signed in, NULL signed out */
static u32 boot_logon_id;                    /* the text shell's logon (its programs keep the system-wide TEMP) */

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

/* manifest: the program's RT_MANIFEST resource (image.c), NULL if it has none; old_setup: it looks like a setup program
 * that does not know about elevation (process.c) - then an account that could be elevated is asked, as in Windows */
u32 se_process_setup(process_t *p, token_t *tok, const u8 *manifest, u64 size, int old_setup)
{
    if (!se_ready) { se_token_drop(tok); return 0; }
    if (!tok) {
        token_t *c = cur_token();
        tok = tok_dup(c ? (current_process()->token) : tok_shell);
        if (tok) tok->type = 1;
    }
    if (!tok) return 8;
    if (old_setup && manifest && find_bytes(manifest, size, "requestedExecutionLevel")) old_setup = 0;
    if (!tok_elevated(tok) && (old_setup || (manifest && manifest_admin(manifest, size)))) { se_token_drop(tok); return ERROR_ELEVATION_REQUIRED; }
    p->token = tok;
    u8 sd[512];
    u32 len = default_sd(tok, 1, sd, sizeof sd);
    thread_t *th = current_thread();
    if (len && th && th->proc && th->create_sd) {                 /* CreateProcess's lpProcessAttributes: the creator's DACL */
        u8 *m = kmalloc(4096);
        u32 ml = m ? se_sd_merge(sd, len, th->create_sd, th->create_sdlen, SE_INFO_DACL, m, 4096) : 0;
        kfree(th->create_sd); th->create_sd = NULL; th->create_sdlen = 0;
        if (ml && ml <= 4096) { p->sd = m; p->sdlen = ml; return 0; }
        kfree(m);
    }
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
/* Guessing a password gets slower with every miss: after the 1st wrong one for an account the next
 * attempt waits 1 s, then 2, 4, 8, 16 and 30 s; the right password clears it. The table is per account
 * name (lower case; names that do not exist share one entry), so it holds for the logon screen, the
 * console, LogonUser, runas and the credential prompt of User Account Control alike. */
static struct { char name[24]; u32 fails; u64 until; } thr[16];
static spinlock_t thr_lk = SPINLOCK_INIT;
static int thr_slot(const char *name, int make)          /* thr_lk held */
{
    char k[24];
    int i, free_ = -1;
    for (i = 0; i < 23 && name[i]; i++) k[i] = (char)tolower_((u8)name[i]);
    k[i] = 0;
    for (i = 0; i < 16; i++) { if (!strcmp(thr[i].name, k) && thr[i].name[0]) return i; if (!thr[i].name[0] && free_ < 0) free_ = i; }
    if (!make) return -1;
    if (free_ < 0) { free_ = 0; for (i = 1; i < 16; i++) if (thr[i].until < thr[free_].until) free_ = i; }   /* the one that waited longest */
    strcpy(thr[free_].name, k); thr[free_].fails = 0; thr[free_].until = 0;
    return free_;
}
u32 se_logon_delay_ms(const char *name)                  /* how long the next attempt for this account has to wait */
{
    u64 f = spin_lock_irqsave(&thr_lk), now = tick_ms();
    int i = thr_slot(name, 0);
    u32 d = i >= 0 && thr[i].until > now ? (u32)(thr[i].until - now) : 0;
    spin_unlock_irqrestore(&thr_lk, f);
    return d;
}
static void pw_gate(const char *name) { u32 d = se_logon_delay_ms(name); if (d) sleep_ms(d); }
static u32 pw_result(const char *name, int ok)           /* returns the delay now in force (ms) */
{
    u64 f = spin_lock_irqsave(&thr_lk);
    int i = thr_slot(name, !ok);
    u32 d = 0;
    if (i >= 0) {
        if (ok) thr[i].name[0] = 0;
        else { u32 n = ++thr[i].fails; d = n >= 6 ? 30000 : 1000u << (n - 1); thr[i].until = tick_ms() + d; }
    }
    spin_unlock_irqrestore(&thr_lk, f);
    return d;
}
/* the password check everyone but the automatic logon uses: waits out the delay, counts the misses */
static int pw_verify(const char *name, const char *pw)
{
    pw_gate(name);
    int ok = sam_check_pw(name, pw);
    pw_result(name, ok);
    return ok;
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
    if (sam_get(name, &rid, &flags, real)) { if (check_pw) { pw_gate("?"); pw_result("?", 0); } return ERROR_LOGON_FAILURE; }
    if (check_pw && !pw_verify(name, pw)) return ERROR_LOGON_FAILURE;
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
    if (strcmp(sid, CM_USER_SID)) cm_user_profile(sid, real, 0);      /* the hive if the profile exists, else a key in memory */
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

/* The answers have addresses in them: as wide as those of the program that asks. */
static u32 ptr_size(void) { return current_process()->wow ? 4 : 8; }
static void put_addr(u8 *at, u64 v) { if (ptr_size() == 4) *(u32 *)at = (u32)v; else *(u64 *)at = v; }
static u32 put_sid_attr(u8 *tmp, u32 at, u32 *off, u64 base, const void *sid, u32 attr)
{
    put_addr(tmp + at, base + *off);
    *(u32 *)(tmp + at + ptr_size()) = attr;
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
    const u64 base = ubuf;
    const u32 ps = ptr_size();
    if (!tmp) { kobj_unref(&t->x.h); return 8; }
    switch (cls) {
    case 1: need = 2 * ps; put_sid_attr(tmp, 0, &need, base, t->user, 0); break;             /* TokenUser */
    case 4: case 5: {                                                                     /* TokenOwner / TokenPrimaryGroup */
        const void *s = cls == 4 && t->admin && tok_elevated(t) ? (const void *)se_sid_admins : (const void *)t->user;
        put_addr(tmp, base + 8);
        memcpy(tmp + 8, s, se_sid_len(s));
        need = 8 + se_sid_len(s);
        break;
    }
    case 2: {                                                                             /* TokenGroups (+ the integrity label) */
        u32 n = (u32)t->ngroups + 1, off = ps + 2 * ps * n;
        se_sid il;
        se_sid_build(&il, 16, 1, t->il);
        *(u32 *)tmp = n;
        for (int i = 0; i < t->ngroups; i++) put_sid_attr(tmp, ps + 2 * ps * (u32)i, &off, base, t->gsid[i], t->gattr[i]);
        put_sid_attr(tmp, ps + 2 * ps * (u32)t->ngroups, &off, base, &il, SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED);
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
            put_addr(tmp, base + 8);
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
        need = ps;
        if (len >= ps) {
            token_t *d = tok_dup(l);
            if (d) { d->type = 2; u64 hv = handle_add_access(current_process(), &d->x.h, se_map_token.all); put_addr(tmp, hv); kobj_unref(&d->x.h); e = hv ? 0 : 4; }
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
        need = 2 * ps;
        put_sid_attr(tmp, 0, &need, base, &il, SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED);
        need = 2 * ps + se_sid_len(&il);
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
    if (e) {                                                                 /* (logon() already slowed the guessing down) */
        char m[200];
        fmt_snprintf(m, sizeof m, "LogonUser failure for %s by process %u (error %u)", user, current_pid(), e);
        evlog_write("Security", 16, 4625, m);
        return e;
    }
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
        con_noecho = 1;
        int n = con_readline(line, sizeof line);
        con_noecho = 0;
        if (n < 0) return 0;
        strncpy(pw, line, (size_t)plen - 1); pw[plen - 1] = 0;
        memset(line, 0, sizeof line);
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
        else if (type == SEN_MUTEX) { kmutex *m = kzalloc(sizeof *m); if (m) { obj_init(&m->h, OBJ_MUTEX); if (a) kmutex_own(m); fresh = &m->h; } }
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
#define MAXFSEC 128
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
static void fsec_remove(const char *path)
{
    u8 *old = NULL;
    u64 f = spin_lock_irqsave(&fsec_lk);
    for (int i = 0; i < MAXFSEC; i++)
        if (fsec[i].sd && path_eq(fsec[i].path, path)) { old = fsec[i].sd; fsec[i].sd = NULL; fsec[i].len = 0; break; }
    spin_unlock_irqrestore(&fsec_lk, f);
    if (old) { kfree(old); cm_kdel(FSEC_KEY, path); }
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
/* FILE_TRAVERSE on every folder above full - only for a token without SeChangeNotifyPrivilege
 * ("bypass traverse checking", which every account has enabled by default, as on Windows). */
static u32 traverse_check(const char *full)
{
    token_t *t = cur_token();
    if (!t || (t->enabled & P(SE_PRIV_CHANGE_NOTIFY))) return 0;
    char pre[264];
    size_t n = strlen(full);
    if (n >= sizeof pre) return 0;
    for (size_t i = 3; i < n; i++) if (full[i] == '\\') {
        memcpy(pre, full, i); pre[i] = 0;
        if (file_check(pre, 1, 0x20)) return ERROR_ACCESS_DENIED;
    }
    return 0;
}
/* DELETE on the file, or FILE_DELETE_CHILD on its folder (which wins even over a deny on the file) */
static u32 delete_check(const char *full, int is_dir)
{
    if (!file_check(full, is_dir, SE_DELETE)) return 0;
    char par[264];
    parent_of(full, par, sizeof par);
    return file_check(par, 1, 0x40);
}
static void fsec_remove(const char *path);
u32 se_file_access(const char *full, u32 wf_access, u32 disp, u32 flags)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    int is_dir = 0, exists = file_stat(full, &is_dir);
    if (traverse_check(full)) return ERROR_ACCESS_DENIED;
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
    u32 e = (want & ~SE_DELETE) ? file_check(full, is_dir, want & ~SE_DELETE) : 0;
    if (!e && (want & SE_DELETE)) e = delete_check(full, is_dir);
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
    if (traverse_check(full)) return ERROR_ACCESS_DENIED;
    if (op == 4) return file_check(full, is_dir, 0x100);         /* FILE_WRITE_ATTRIBUTES */
    return delete_check(full, is_dir);
}
/* MoveFile: the source goes (DELETE, or FILE_DELETE_CHILD on its folder), the target's folder gets an entry
 * (FILE_ADD_FILE / FILE_ADD_SUBDIRECTORY), and a file that is replaced must be deletable too. */
u32 se_file_rename(const char *from, const char *to)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    int is_dir = 0, tdir = 0;
    char par[264];
    if (!file_stat(from, &is_dir)) return 0;
    if (traverse_check(from) || traverse_check(to)) return ERROR_ACCESS_DENIED;
    u32 e = delete_check(from, is_dir);
    parent_of(to, par, sizeof par);
    if (!e) e = file_check(par, 1, is_dir ? 0x4 : 0x2);
    if (!e && file_stat(to, &tdir) && !path_eq(from, to)) e = delete_check(to, tdir);
    return e;
}
/* FindFirstFile: FILE_LIST_DIRECTORY on the folder */
u32 se_file_list(const char *dir)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    if (traverse_check(dir)) return ERROR_ACCESS_DENIED;
    char d[264];
    strncpy(d, dir, sizeof d - 1); d[sizeof d - 1] = 0;
    size_t n = strlen(d);
    if (n > 3 && d[n - 1] == '\\') d[n - 1] = 0;
    return file_check(d, 1, 0x1);
}
/* GetFileAttributes and the like: FILE_READ_ATTRIBUTES on the file, or FILE_LIST_DIRECTORY on its folder */
u32 se_file_stat(const char *full)
{
    token_t *t = cur_token();
    int is_dir = 0;
    if (!t || !se_ready || strlen(full) <= 3 || !file_stat(full, &is_dir)) return 0;
    if (traverse_check(full)) return ERROR_ACCESS_DENIED;
    if (!file_check(full, is_dir, 0x80)) return 0;
    char par[264];
    parent_of(full, par, sizeof par);
    return file_check(par, 1, 0x1);
}
/* A program or DLL file is mapped to run: FILE_EXECUTE (process.c, the DLL loader) */
u32 se_file_execute(const char *full)
{
    token_t *t = cur_token();
    if (!t || !se_ready) return 0;
    if (traverse_check(full)) return ERROR_ACCESS_DENIED;
    return file_check(full, 0, 0x20);
}

/* ---- lpSecurityAttributes: the descriptor a thread gave for the object it creates next --------- */
static u64 sys_create_sd(u64 usd, u64 len, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = current_thread();
    kfree(t->create_sd);
    t->create_sd = NULL; t->create_sdlen = 0;
    if (!usd || !len) return 0;
    if (len > FSD_MAX || len < 20) return ERROR_INVALID_SECURITY_DESCR;
    u8 *b = kmalloc(len);
    if (!b) return 8;
    if (copy_from_user(b, (void *)usd, len) || !se_sd_len(b, (u32)len)) { kfree(b); return ERROR_INVALID_SECURITY_DESCR; }
    t->create_sd = b; t->create_sdlen = (u32)len;
    return 0;
}
/* The descriptor of a new object (kmalloc'd): the DACL the creator passed, else the default
 * (the creator, SYSTEM, administrators); the creator is always the owner. everyone: the default
 * lets Everyone in instead (objects whose server checks its callers itself). */
u8 *se_new_object_sd(u32 *len, int everyone)
{
    thread_t *th = current_thread();
    token_t *c = cur_token() ? cur_token() : tok_system;
    u8 *tmp = kmalloc(FSD_MAX + 512), *out = NULL;
    *len = 0;
    if (!tmp || !c) { kfree(tmp); return NULL; }
    u32 n = 0;
    if (th && th->proc && th->create_sd) {
        u8 own[400];
        u32 ol = default_sd(c, 0, own, sizeof own);
        n = se_sd_merge(own, ol, th->create_sd, th->create_sdlen, SE_INFO_DACL, tmp, FSD_MAX);
        kfree(th->create_sd); th->create_sd = NULL; th->create_sdlen = 0;
        if (n > FSD_MAX) n = 0;
    }
    if (!n) {
        char sddl[400], us[96];
        se_sid_format(c->user, us, sizeof us);
        fmt_snprintf(sddl, sizeof sddl, everyone ? "O:%sD:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;WD)" : "O:%sD:(A;;GA;;;%s)(A;;GA;;;SY)(A;;GA;;;BA)", us, us);
        if (se_sddl_to_sd(sddl, NULL, tmp, FSD_MAX, &n) || n > FSD_MAX) n = 0;
    }
    if (n && (out = kmalloc(n))) { memcpy(out, tmp, n); *len = n; }
    kfree(tmp);
    return out;
}
/* an SDDL string from a kernel caller into a descriptor owned by the caller's user (lpc.c) */
u8 *se_sddl_object_sd(const char *sddl, u32 *len)
{
    token_t *c = cur_token() ? cur_token() : tok_system;
    u8 *tmp = kmalloc(2 * FSD_MAX), *out = NULL;
    u32 n = 0, ol, m;
    u8 own[400];
    *len = 0;
    if (!tmp || !c) { kfree(tmp); return NULL; }
    if (!se_sddl_to_sd(sddl, c->user, tmp, FSD_MAX, &n) && n && n <= FSD_MAX) {
        ol = default_sd(c, 0, own, sizeof own);
        m = se_sd_merge(own, ol, tmp, n, SE_INFO_DACL, tmp + FSD_MAX, FSD_MAX);
        if (m && m <= FSD_MAX && (out = kmalloc(m))) { memcpy(out, tmp + FSD_MAX, m); *len = m; }
    }
    kfree(tmp);
    return out;
}
/* fs/win32: a file or folder was just created by the calling thread: a descriptor left by a file that
 * had this name before must not come back, and lpSecurityAttributes (if any) becomes its own. */
void se_file_created(const char *full, int is_dir)
{
    (void)is_dir;
    thread_t *th = current_thread();
    token_t *c = cur_token();
    if (!c || !se_ready) return;
    fsec_remove(full);
    if (!th->create_sd) return;
    u8 own[400], *m = kmalloc(FSD_MAX);
    u32 ol = default_sd(c, 0, own, sizeof own);
    u32 ml = m ? se_sd_merge(own, ol, th->create_sd, th->create_sdlen, SE_INFO_DACL, m, FSD_MAX) : 0;
    if (ml && ml <= FSD_MAX) fsec_set(full, m, ml, 1);
    kfree(m);
    kfree(th->create_sd); th->create_sd = NULL; th->create_sdlen = 0;
}
void se_file_deleted(const char *full) { if (se_ready) fsec_remove(full); }
void se_file_renamed(const char *from, const char *to)           /* the descriptor set for the name moves with the file */
{
    if (!se_ready) return;
    u8 *sd = kmalloc(FSD_MAX);
    u32 len = 0;
    u64 f = spin_lock_irqsave(&fsec_lk);
    for (int i = 0; sd && i < MAXFSEC; i++)
        if (fsec[i].sd && path_eq(fsec[i].path, from)) { if (fsec[i].len <= FSD_MAX) { memcpy(sd, fsec[i].sd, fsec[i].len); len = fsec[i].len; } break; }
    spin_unlock_irqrestore(&fsec_lk, f);
    fsec_remove(to);
    if (len) { fsec_remove(from); fsec_set(to, sd, len, 1); }
    kfree(sd);
}

/* ---- who the caller is, for other kernel parts (lpc.c, win32k) ------------------------------- */
u32 se_current_il(void) { token_t *t = cur_token(); return t ? t->il : SE_IL_SYSTEM; }
u32 se_pid_il(u32 pid)
{
    process_t *p = process_by_pid(pid);
    u32 il = SE_IL_SYSTEM;
    if (p) { if (p->token) il = p->token->il; kobj_unref(&p->h); }
    return il;
}
/* flags: 2 LocalSystem, 4 an enabled administrator; trusted = SYSTEM or an elevated administrator */
static int tok_ident(const token_t *t, u8 *sid, u32 *il, u32 *flags, char *name, u32 nmax)
{
    tview tv;
    if (!t) t = tok_system;
    tok_view(t, &tv);
    memcpy(sid, t->user, se_sid_len(t->user));
    *il = t->il;
    int sys = se_sid_eq(t->user, se_sid_system), adm = se_token_has(&tv.v, se_sid_admins, 0);
    if (flags) *flags = (sys ? 2 : 0) | (adm ? 4 : 0);
    if (name) { strncpy(name, t->name, nmax - 1); name[nmax - 1] = 0; }
    return sys || (adm && t->il >= SE_IL_HIGH);
}
int se_caller_ident(u8 *sid, u32 *il, u32 *flags, char *name, u32 nmax) { return tok_ident(cur_token(), sid, il, flags, name, nmax); }
int se_process_ident(process_t *p, u8 *sid, u32 *il, u32 *flags, char *name, u32 nmax) { return tok_ident(p ? p->token : NULL, sid, il, flags, name, nmax); }
/* the access check with another process's token (lpc.c: a server asks about its client) */
u32 se_check_process(process_t *p, const void *sd, u32 len, u32 desired, const se_mapping *m)
{
    tview tv;
    if (!p || !p->token) return 0;
    tok_view(p->token, &tv);
    return se_access_check(sd, len, &tv.v, desired, m, &(u32){ 0 });
}
int se_priv_enabled(u32 luid) { token_t *t = cur_token(); return !t || (luid <= SE_PRIV_MAX && (t->enabled & P(luid))); }
int se_priv_held(u32 luid) { token_t *t = cur_token(); return !t || (luid <= SE_PRIV_MAX && (t->present & P(luid))); }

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
        } else if (section_security && (e = section_security(o, set, (u32)info, set ? in : sd, set ? &(u32){ (u32)len } : &sl, FSD_MAX, acc)) != ~0u) {
            /* a named file mapping (fs/win32/section.c) */
        } else {                                                              /* a registry key? */
            e = 0;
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

int kapi_caller_is_elevated(void) { token_t *c = cur_token(); return !c || (tok_elevated(c) && caller_is_admin()); }

static u64 sys_info(u64 op, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    token_t *c = cur_token();
    if (op == 3) {                                               /* an access check against an SDDL descriptor (COM launch permission) */
        static const se_mapping any = { 0x20001, 0x20002, 0x20001, 0x1F001F };
        char sddl[512];
        u8 *sd = kmalloc(FSD_MAX);
        u32 len = 0, e = ERROR_INVALID_SECURITY_DESCR;
        if (sd && strncpy_from_user(sddl, (const char *)a2, sizeof sddl) >= 0 && !se_sddl_to_sd(sddl, c ? c->user : NULL, sd, FSD_MAX, &len) && len <= FSD_MAX)
            e = se_check(sd, len, (u32)a3, &any, &(u32){ 0 }) ? ERROR_ACCESS_DENIED : 0;
        kfree(sd);
        return e;
    }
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
        if (user[0] && t) profile_create(t);                      /* like runas /profile: the user's hive and folders */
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
    if (!strcmp(w, "reset")) {                                    /* back to the first start: no accounts, the desktop asks for one */
        u32 one = 1;
        while (!cm_kenum(SAM, 0, 0, name, sizeof name)) { char path[160]; sam_path(name, path, sizeof path); if (cm_kdel(path, NULL)) break; }
        cm_kset("MACHINE\\SAM\\SAM", "Oobe", 4, &one, 4);
        cm_kdel(WINLOGON_KEY, "AutoAdminLogon");
        u64 f = spin_lock_irqsave(&sess_lk);
        token_t *old = tok_desktop;
        tok_desktop = NULL; sess.active = 0;
        spin_unlock_irqrestore(&sess_lk, f);
        se_token_drop(old);
        kprintf("All accounts were deleted. The desktop will ask to create the first account.\n");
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
    kprintf("(users add|addadmin <name> [password], users del <name>, users passwd <name> [password], users reset)\n");
}

/* ---- the interactive session and user profiles ----------------------------------------------- */
static int has_password(const char *name)
{
    char path[160];
    u32 sz = 0;
    sam_path(name, path, sizeof path);
    return cm_kget(path, "Hash", NULL, NULL, &sz) == 0 && sz;
}
/* The accounts someone can sign in to (not disabled), for the logon screen. */
int se_account_enum(u32 index, char *name, u32 max, u32 *flags, int *has_pw)
{
    char n[64], real[64];
    u32 seen = 0;
    for (u32 i = 0; !cm_kenum(SAM, i, 0, n, sizeof n); i++) {
        u32 rid, fl;
        if (sam_get(n, &rid, &fl, real) || (fl & SEUF_DISABLED)) continue;
        if (seen++ != index) continue;
        strncpy(name, real, max - 1); name[max - 1] = 0;
        if (flags) *flags = fl;
        if (has_pw) *has_pw = has_password(n);
        return 0;
    }
    return -1;
}
int se_account_count(void)
{
    char n[64];
    u32 f;
    int c = 0;
    while (!se_account_enum((u32)c, n, sizeof n, &f, NULL)) c++;
    return c;
}
/* The first-boot screen (win32/logon, a kernel thread): the machine's first account is an administrator. */
u32 se_account_create(const char *name, const char *pw, int admin)
{
    u32 e = sam_add(name, pw, admin ? SEUF_ADMIN : 0, 0);
    if (!e) {
        char m[128];
        fmt_snprintf(m, sizeof m, "account %s created%s", name, admin ? " (administrator)" : "");
        evlog_write("SAM", 4, 4720, m);
        kprintf("[security] %s\n", m);
    }
    return e;
}
/* Sign in without the logon screen? Winlogon's AutoAdminLogon = "1" with DefaultUserName (and DefaultPassword
 * when the account has one), or a machine whose only account has no password. */
int se_autologon(char *name, u32 max)
{
    wchar w[64];
    char def[64] = "", n[64];
    u32 sz = sizeof w - 2, rid, fl;
    memset(w, 0, sizeof w);
    int on = !cm_kget(WINLOGON_KEY, "AutoAdminLogon", NULL, w, &sz) && w[0] == '1';
    sz = sizeof w - 2; memset(w, 0, sizeof w);
    if (on && !cm_kget(WINLOGON_KEY, "DefaultUserName", NULL, w, &sz)) def[utf16_to_utf8(w, wcslen(w), def, sizeof def - 1)] = 0;
    if (on && def[0] && !sam_get(def, &rid, &fl, n) && !(fl & SEUF_DISABLED)) {
        char pw[128] = "";
        wchar wp[128];
        sz = sizeof wp - 2; memset(wp, 0, sizeof wp);
        if (!cm_kget(WINLOGON_KEY, "DefaultPassword", NULL, wp, &sz)) pw[utf16_to_utf8(wp, wcslen(wp), pw, sizeof pw - 1)] = 0;
        int ok = sam_check_pw(def, pw);
        memset(pw, 0, sizeof pw); memset(wp, 0, sizeof wp);
        if (ok) { strncpy(name, n, max - 1); name[max - 1] = 0; return 1; }
    }
    if (se_account_count() == 1 && !se_account_enum(0, n, sizeof n, &fl, &on) && !on) { strncpy(name, n, max - 1); name[max - 1] = 0; return 1; }
    return 0;
}

/* The profile of a token's user: the hive C:\Users\<name>\NTUSER.DAT mounted as HKEY_USERS\<SID>, the
 * folders, and the folder's ACL (the user, SYSTEM, administrators). Made on the first interactive logon. */
static void profile_create(const token_t *t)
{
    char sid[96], dir[128], sddl[400];
    u8 *sd;
    u32 len = 0;
    se_sid_format(t->user, sid, sizeof sid);
    if (strncmp(sid, DOMAIN_SID, strlen(DOMAIN_SID)) || !strcmp(sid, CM_USER_SID)) return;   /* system accounts; the built-in first user (cm.c) */
    if (cm_user_profile(sid, t->name, 1) != 0) return;
    fmt_snprintf(dir, sizeof dir, "C:\\Users\\%s", t->name);
    sd = kmalloc(FSD_MAX);
    if (sd && !fsec_explicit(dir, sd, FSD_MAX)) {
        fmt_snprintf(sddl, sizeof sddl, "O:%sG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;%s)", sid, sid);
        if (!se_sddl_to_sd(sddl, NULL, sd, FSD_MAX, &len) && len <= FSD_MAX) fsec_set(dir, sd, len, 1);
    }
    kfree(sd);
}
/* process.c: the per-user part of a new process's default environment (name=value\0...), bytes written */
u32 se_user_env(token_t *t, char *out, u32 max)
{
    char sid[96], prof[128], tmp[200];
    if (!t || !se_ready) return 0;
    se_sid_format(t->user, sid, sizeof sid);
    int sys = strncmp(sid, DOMAIN_SID, strlen(DOMAIN_SID)) != 0;
    if (sys) fmt_snprintf(prof, sizeof prof, "C:\\Users\\Public");
    else fmt_snprintf(prof, sizeof prof, "C:\\Users\\%s", t->name);
    int n = fmt_snprintf(out, max, "USERNAME=%s%cUSERDOMAIN=%s%cUSERPROFILE=%s%cHOMEDRIVE=C:%cHOMEPATH=%s%cAPPDATA=%s\\AppData\\Roaming%cLOCALAPPDATA=%s\\AppData\\Local%c",
                         t->name, 0, sys ? "NT AUTHORITY" : "PORTALS", 0, prof, 0, 0, prof + 2, 0, prof, 0, prof, 0);
    if (n < 0 || (u32)n >= max) return 0;
    /* an interactive (or runas) logon with a profile: its own TEMP; the text shell's programs keep C:\TEMP */
    fmt_snprintf(tmp, sizeof tmp, "%s\\AppData\\Local\\Temp", prof);
    if (!sys && t->logon_id != boot_logon_id && file_stat(tmp, &(int){ 0 }))
        n += fmt_snprintf(out + n, max - (u32)n, "TEMP=%s%cTMP=%s%c", tmp, 0, tmp, 0);
    if ((u32)n >= max) return 0;
    return (u32)n;
}

int se_session_none(void) { return se_ready && !tok_desktop; }
int se_session_user(char *name, u32 max, int *locked)
{
    u64 f = spin_lock_irqsave(&sess_lk);
    int a = sess.active;
    if (a && name) { strncpy(name, sess.name, max - 1); name[max - 1] = 0; }
    if (locked) *locked = sess.locked;
    spin_unlock_irqrestore(&sess_lk, f);
    return a;
}
void se_session_lock(int locked)
{
    sess.locked = locked;
    if (sess.active) { kprintf("[logon] the session of %s is %s\n", sess.name, locked ? "locked" : "unlocked"); evlog_write("Winlogon", 4, locked ? 4800 : 4801, locked ? "workstation locked" : "workstation unlocked"); }
}
/* The logon screen: check the password, load the profile, make this user the desktop's. */
u32 se_session_logon(const char *name, const char *pw, int check_pw)
{
    token_t *t = NULL;
    char m[160];
    u32 e = logon(name, pw, check_pw, &t);
    if (e) {
        fmt_snprintf(m, sizeof m, "logon failure for %s (error %u); the next attempt waits %u s", name, e, (se_logon_delay_ms(name) + 999) / 1000);
        evlog_write("Winlogon", 16, 4625, m);
        kprintf("[logon] %s\n", m);
        return e;
    }
    profile_create(t);
    u64 f = spin_lock_irqsave(&sess_lk);
    token_t *old = tok_desktop;
    tok_desktop = t;
    strcpy(sess.name, t->name);
    se_sid_format(t->user, sess.sid, sizeof sess.sid);
    fmt_snprintf(sess.profile, sizeof sess.profile, "C:\\Users\\%s", t->name);
    sess.logon_id = t->logon_id;
    sess.active = 1; sess.locked = 0;
    spin_unlock_irqrestore(&sess_lk, f);
    se_token_drop(old);
    fmt_snprintf(m, sizeof m, "%s signed in (%s, %s token, logon id 0x%x, profile %s)", sess.name, t->admin ? "administrator" : "standard user",
                 tok_elevated(t) ? "full" : t->admin ? "filtered" : "standard", sess.logon_id, sess.profile);
    evlog_write("Winlogon", 8, 4624, m);
    kprintf("[logon] %s\n", m);
    if (se_session_hook) se_session_hook(sess.sid);
    return 0;
}
u32 se_check_credentials(const char *name, const char *pw)       /* is this the account's password? (no session yet) */
{
    token_t *t = NULL;
    u32 e = logon(name, pw, 1, &t);
    se_token_drop(t);
    if (e) {
        char m[128];
        fmt_snprintf(m, sizeof m, "logon failure for %s (error %u); the next attempt waits %u s", name, e, (se_logon_delay_ms(name) + 999) / 1000);
        evlog_write("Winlogon", 16, 4625, m);
        kprintf("[logon] %s\n", m);
    }
    return e;
}
u32 se_session_verify(const char *pw)                             /* unlocking: the signed-in user's password */
{
    if (!sess.active) return 1312;
    if (pw_verify(sess.name, pw)) return 0;
    char m[128];
    fmt_snprintf(m, sizeof m, "unlock failure for %s; the next attempt waits %u s", sess.name, (se_logon_delay_ms(sess.name) + 999) / 1000);
    evlog_write("Winlogon", 16, 4625, m);
    kprintf("[logon] %s\n", m);
    return ERROR_LOGON_FAILURE;
}
u32 se_session_change_pw(const char *oldpw, const char *newpw)
{
    if (!sess.active) return 1312;
    if (!pw_verify(sess.name, oldpw)) {
        evlog_write("SAM", 16, 4724, "password change refused: the current password is wrong");
        return ERROR_LOGON_FAILURE;
    }
    sam_set_pw(sess.name, newpw);
    char m[128];
    fmt_snprintf(m, sizeof m, "%s changed their password", sess.name);
    evlog_write("SAM", 4, 4723, m);
    kprintf("[logon] %s\n", m);
    return 0;
}
/* Sign out: every program of the session ends (the filtered and the full token share the logon id),
 * the hives are written. Services and what the text shell started keep running. */
int se_session_logoff(void)
{
    if (!sess.active) return 0;
    u32 *pids = kmalloc(256 * 4), lid = sess.logon_id;
    int ended = 0;
    for (int round = 0; pids && round < 30; round++) {
        u32 n = process_pids(pids, 256), left = 0;
        for (u32 i = 0; i < n; i++) {
            process_t *p = process_by_pid(pids[i]);
            if (!p) continue;
            if (p->token && p->token->logon_id == lid) { if (!round) { process_terminate(p, 0x40010004); ended++; } left++; }   /* DBG_TERMINATE_PROCESS-like "session ended" */
            kobj_unref(&p->h);
        }
        if (!left) break;
        sleep_ms(100);
    }
    kfree(pids);
    u64 f = spin_lock_irqsave(&sess_lk);
    token_t *old = tok_desktop;
    tok_desktop = NULL;
    sess.active = 0; sess.locked = 0;
    spin_unlock_irqrestore(&sess_lk, f);
    se_token_drop(old);
    if (se_session_hook) se_session_hook(NULL);
    cm_shutdown();                                                /* the hives: on disk now */
    char m[128];
    fmt_snprintf(m, sizeof m, "%s signed out (%d program(s) ended)", sess.name, ended);
    evlog_write("Winlogon", 8, 4634, m);
    kprintf("[logon] %s\n", m);
    return ended;
}
u32 se_session_start(const char *cmdline)                         /* a program in the session (Task Manager from Ctrl+Alt+Del) */
{
    token_t *t = se_desktop_token();
    return t ? kapi_process_start_token(cmdline, t) : 0;
}

static int in_session(const token_t *c) { return c && sess.active && c->logon_id == sess.logon_id; }
static u64 sys_session(u64 op, u64 a, u64 b, u64 a4, u64 a5, u64 a6)
{
    (void)a4; (void)a5; (void)a6;
    token_t *c = cur_token();
    switch (op) {
    case SES_INFO: {
        se_session_info si;
        memset(&si, 0, sizeof si);
        u64 f = spin_lock_irqsave(&sess_lk);
        int act = sess.active;
        strcpy(si.name, sess.name); strcpy(si.sid, sess.sid); strcpy(si.profile, sess.profile);
        si.logon_id = sess.logon_id; si.locked = (u32)sess.locked;
        spin_unlock_irqrestore(&sess_lk, f);
        if (!act) return 1312;                                    /* ERROR_NO_SUCH_LOGON_SESSION */
        return copy_to_user((void *)a, &si, sizeof si) ? ERROR_NOACCESS : 0;
    }
    case SES_LOCK: case SES_LOGOFF:
        if (!in_session(c)) return ERROR_ACCESS_DENIED;           /* only the session's own programs */
        if (!logon_request) return 50;
        logon_request(op == SES_LOCK ? 1 : 2);
        return 0;
    case SES_LOAD_PROFILE: {
        token_t *t = tok_get(a);
        char dir[260];
        if (!t) return ERROR_INVALID_HANDLE;
        u32 e = (c && !caller_is_admin() && !se_sid_eq(c->user, se_sid_system) && !se_sid_eq(c->user, t->user)) ? ERROR_ACCESS_DENIED : 0;
        if (!e) {
            profile_create(t);
            fmt_snprintf(dir, sizeof dir, "C:\\Users\\%s", t->name);
            if (b && copy_to_user((void *)b, dir, sizeof dir)) e = ERROR_NOACCESS;
        }
        kobj_unref(&t->x.h);
        return e;
    }
    }
    return ERROR_INVALID_PARAMETER;
}

/* win32k (clipbrd.c): the clipboard belongs to the interactive session. 1 = the calling process is part of
 * it: its token has the session's logon id (the filtered and the full token of an administrator share
 * it), or it runs as the same user under another logon (what the text shell started for the account that
 * is also at the desktop). Programs of other users (runas, LogonUser) and services are not. The kernel
 * itself, and everyone while nobody is signed in, pass. *session: the session's logon id (0 = none). */
int se_session_member(u32 *session)
{
    char sid[96], ssid[96];
    u64 f = spin_lock_irqsave(&sess_lk);
    int act = sess.active;
    u32 lid = sess.logon_id;
    strcpy(ssid, sess.sid);
    spin_unlock_irqrestore(&sess_lk, f);
    if (session) *session = act ? lid : 0;
    thread_t *th = current_thread();
    token_t *t = th && th->proc ? th->proc->token : NULL;
    if (!t || !act || t->logon_id == lid) return 1;
    se_sid_format(t->user, sid, sizeof sid);
    return !strcmp(sid, ssid);
}

/* ---- the text console behind the accounts ("secure_console") ----------------------------------------
 * The boot shell on the screen and the serial port is an elevated administrator's console. That is
 * what the tests and a machine without passwords want; with Winlogon\SecureConsole = 1 (shell:
 * "secure_console on") and at least one account that has a password the prompt first asks who is
 * there: only an administrator's name and password open it (the built-in commands are the kernel's
 * own and are not access-checked, so a standard user has no business here), the programs it starts
 * get that administrator's full token, "logout" closes it again and so does a quarter of an hour
 * without a command. \PORTALS\STARTUP.TXT still runs before anyone signs in: it is the machine's
 * start-up script and only administrators can write it. */
static struct { int open; char name[64]; u64 last; } con_sess;
static int console_secured(void)
{
    u32 v = 0, sz = 4, fl;
    char n[64];
    int pw = 0;
    if (cm_kget(WINLOGON_KEY, "SecureConsole", NULL, &v, &sz) || !v) return 0;
    for (u32 i = 0; !pw && !se_account_enum(i, n, sizeof n, &fl, &pw); i++) ;
    return pw;                                                    /* nobody has a password: nothing to ask for */
}
void se_console_gate(void)                                        /* main.c: before every prompt */
{
    char user[64], pw[128], real[64], m[160];
    if (!se_ready || !console_secured()) { con_sess.open = 0; return; }
    if (con_sess.open && tick_ms() - con_sess.last < 15 * 60 * 1000) { con_sess.last = tick_ms(); return; }
    if (con_sess.open) kprintf("[security] console: %s was signed out after 15 minutes without a command\n", con_sess.name);
    con_sess.open = 0;
    for (;;) {
        u32 rid, fl;
        kprintf("\nPortals Core - this console is for administrators.\nlogin: ");
        if (con_readline(user, sizeof user) <= 0) continue;
        kprintf("password: ");
        con_noecho = 1;
        int n = con_readline(pw, sizeof pw);
        con_noecho = 0;
        kprintf("\n");
        if (n < 0) continue;
        int known = !sam_get(user, &rid, &fl, real) && !(fl & SEUF_DISABLED);
        int ok = known ? pw_verify(user, pw) : (pw_gate("?"), pw_result("?", 0), 0);
        memset(pw, 0, sizeof pw);
        if (!ok || !(fl & SEUF_ADMIN)) {
            fmt_snprintf(m, sizeof m, "console logon failure for %s%s", user, ok ? " (not an administrator)" : "");
            evlog_write("Winlogon", 16, 4625, m);
            kprintf("[security] %s\n", m);
            kprintf(ok ? "Only administrators may use this console.\n" : "Login incorrect.\n");
            continue;
        }
        token_t *t = NULL;
        if (logon(real, "", 0, &t) || !t) continue;
        token_t *full = t->linked ? tok_dup(t->linked) : tok_dup(t), *old = tok_shell;
        se_token_drop(t);
        if (!full) continue;
        tok_shell = full;
        se_token_drop(old);
        strcpy(con_sess.name, real); con_sess.open = 1; con_sess.last = tick_ms();
        fmt_snprintf(m, sizeof m, "console: %s signed in (administrator, full token)", real);
        evlog_write("Winlogon", 8, 4624, m);
        kprintf("[security] %s\n", m);
        return;
    }
}
static void logout_cmd(const char *args)
{
    (void)args;
    if (!con_sess.open) { kprintf("logout: the console is not behind a sign-in (secure_console on)\n"); return; }
    kprintf("[security] console: %s signed out\n", con_sess.name);
    evlog_write("Winlogon", 8, 4634, "console sign-out");
    con_sess.open = 0; con_sess.last = 0;
}
static void secure_console_cmd(const char *args)
{
    u32 v = 0, sz = 4;
    if (!strcmp(args, "on") || !strcmp(args, "off")) {
        v = args[1] == 'n';
        cm_kset(WINLOGON_KEY, "SecureConsole", 4, &v, 4);
        evlog_write("Security", 4, 4719, v ? "secure_console on: the text console asks for an administrator" : "secure_console off");
    } else cm_kget(WINLOGON_KEY, "SecureConsole", NULL, &v, &sz);
    kprintf("secure_console is %s%s\n", v ? "on" : "off", v && !console_secured() ? " (no account has a password yet: the console stays open)" : "");
}

/* ---- operations a privilege guards ---------------------------------------------------------------- */
static void power_thread(void *arg) { sleep_ms(50); sys_reset((int)(u64)arg); }
static u64 sys_priv(u64 op, u64 a, u64 b, u64 a4, u64 a5, u64 a6)
{
    (void)b; (void)a4; (void)a5; (void)a6;
    token_t *c = cur_token();
    char m[200];
    switch (op) {
    case SEP_CHECK: return !c || (a <= SE_PRIV_MAX && (c->enabled & P(a))) ? 0 : ERROR_PRIVILEGE_NOT_HELD;
    case SEP_HELD: return !c || (a <= SE_PRIV_MAX && (c->present & P(a))) ? 0 : ERROR_PRIVILEGE_NOT_HELD;
    case SEP_SHUTDOWN:
        if (c && !(c->enabled & P(SE_PRIV_SHUTDOWN))) {
            fmt_snprintf(m, sizeof m, "%s refused for %s (process %u): SeShutdownPrivilege is not enabled", a ? "restart" : "shutdown", c->name, current_pid());
            evlog_write("Security", 16, 4674, m);
            kprintf("[security] %s\n", m);
            return ERROR_PRIVILEGE_NOT_HELD;
        }
        fmt_snprintf(m, sizeof m, "%s requested by %s (process %u)", a ? "restart" : "shutdown", c ? c->name : "the kernel", current_pid());
        evlog_write("Security", 4, 1074, m);
        kprintf("[security] %s\n", m);
        kthread_create("power", power_thread, (void *)(u64)(a ? 0 : 1));
        return 0;
    case SEP_SET_TIME:
        if (c && !(c->present & P(12))) {
            fmt_snprintf(m, sizeof m, "setting the clock refused for %s (process %u): no SeSystemtimePrivilege", c->name, current_pid());
            evlog_write("Security", 16, 4674, m);
            kprintf("[security] %s\n", m);
            return ERROR_PRIVILEGE_NOT_HELD;
        }
        if (a < 0x019DB1DED53E8000ull) return ERROR_INVALID_PARAMETER;     /* before 1970 */
        se_set_time(a);
        if (time_was_set) time_was_set();
        fmt_snprintf(m, sizeof m, "the system time was changed by %s (process %u)", c ? c->name : "the kernel", current_pid());
        evlog_write("Security", 4, 4616, m);
        kprintf("[security] %s\n", m);
        return 0;
    case SEP_LOAD_DRIVER:
        if (c && !(c->enabled & P(10))) return ERROR_PRIVILEGE_NOT_HELD;
        return 120;                                               /* ERROR_CALL_NOT_IMPLEMENTED: drivers are built into the kernel */
    }
    return ERROR_INVALID_PARAMETER;
}

/* change the clock (kernel side, no check); time_was_set: win32/nls/kernel/time_sys.c sets the board's clock */
u32 se_set_time(u64 ft) { boot.boot_filetime += ft - filetime_now(); return 0; }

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
    u32 rid, flags, oobe = 0, osz = 4;
    char first[64];
    /* First start. Normally the machine gets its administrator "User" (no password, signed in automatically).
     * With the file C:\PORTALS\OOBE.TXT on the boot volume (or after the shell's "users reset") no account is
     * made: the desktop's first screen asks for the first account's name and password (win32/logon). */
    cm_kget("MACHINE\\SAM\\SAM", "Oobe", NULL, &oobe, &osz);
    if (!oobe && cm_kenum(SAM, 0, 0, first, sizeof first) &&
        (fs_find("\\PORTALS\\OOBE.TXT") || (vfs_stat && file_stat("C:\\PORTALS\\OOBE.TXT", &(int){ 0 })))) {
        oobe = 1;
        cm_kset("MACHINE\\SAM\\SAM", "Oobe", 4, &oobe, 4);
    }
    if (!oobe && sam_get(CM_USER_NAME, &rid, &flags, NULL)) {     /* first start: the administrator of this machine */
        sam_add(CM_USER_NAME, "", SEUF_ADMIN, 1001);
        cm_kset(POLICY_KEY, NULL, 0, NULL, 0);
        cm_kset(WINLOGON_KEY, "AutoAdminLogon", 1, L"1", 4);
        cm_kset(WINLOGON_KEY, "DefaultUserName", 1, L"" CM_USER_NAME, sizeof(L"" CM_USER_NAME));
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
        boot_logon_id = l->logon_id;
    } else tok_shell = tok_dup(tok_system);
    se_ready = 1;
    if (l) kprintf("[security] logon: PORTALS\\%s (administrator); the shell is elevated, desktop programs get the %s token\n", CM_USER_NAME,
            tok_desktop && !tok_elevated(tok_desktop) ? "filtered" : "full");
    else kprintf("[security] %s: the shell runs as SYSTEM; the desktop asks who signs in\n", se_account_count() ? "no built-in account" : "no accounts yet");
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
        { SE_SYS_PRIV, sys_priv }, { SE_SYS_CREATE_SD, sys_create_sd }, { SE_SYS_SESSION, sys_session },
    };
    for (unsigned i = 0; i < sizeof tab / sizeof tab[0]; i++) ksyscall_register(tab[i].nr, tab[i].fn);
    kapi_shell_command("whoami", "the user, groups and privileges of the shell's token", whoami_cmd);
    kapi_shell_command("runas", "runas [/user:NAME] [/limited|/elevated|/system|/service] <program>: run as someone else", runas_cmd);
    kapi_shell_command("users", "the local accounts: users [add|addadmin|del|passwd <name> [password]]", users_cmd);
    kapi_shell_command("secure_console", "secure_console [on|off]: ask for an administrator's name and password before the prompt", secure_console_cmd);
    kapi_shell_command("logout", "close the console again (secure_console on)", logout_cmd);
    kapi_shell_command("eventlog", "eventlog [N | clear | write text]: the last N lines of C:\\PORTALS\\LOGS\\events.log", eventlog_cmd);
    return 0;
}
static driver_t se_driver = { "security", se_init, NULL };
KAPI_DRIVER(se_driver);
