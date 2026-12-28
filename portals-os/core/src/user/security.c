/*
 * security.c - advapi32's security functions on the kernel's security
 * reference monitor (src/se.c) and the shared formats in src/secutil.c:
 *
 *   tokens    OpenProcessToken, OpenThreadToken, GetTokenInformation,
 *             AdjustTokenPrivileges, DuplicateToken(Ex), ImpersonateSelf,
 *             ImpersonateLoggedOnUser, SetThreadToken, RevertToSelf,
 *             CheckTokenMembership, PrivilegeCheck, LogonUser,
 *             CreateProcessAsUser, CreateProcessWithLogonW
 *   SIDs      the Sid functions, ConvertSidToStringSid, ConvertStringSidToSid,
 *             CreateWellKnownSid, LookupAccountSid / LookupAccountName
 *   ACLs/SDs  InitializeSecurityDescriptor, Set/GetSecurityDescriptor*,
 *             MakeSelfRelativeSD, InitializeAcl, AddAccessAllowed/DeniedAce(Ex),
 *             GetAce, SetEntriesInAcl, SDDL in both directions, AccessCheck
 *   objects   Get/SetFileSecurity, Get/SetSecurityInfo, Get/SetNamedSecurityInfo,
 *             Get/SetKernelObjectSecurity, RegGet/SetKeySecurity
 *   accounts  netapi32: NetUserEnum, NetUserAdd, NetUserDel, NetUserSetInfo
 *             (password), NetApiBufferFree
 *   event log RegisterEventSource, ReportEvent (a line in C:\PORTALS\LOGS\events.log)
 */
#include "user.h"
#include "../cm_abi.h"
#include "../secutil.h"
#include "../se_abi.h"

typedef int BOOL;
typedef int LONG;
typedef u32 DWORD;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_NO_TOKEN 1008
#define ERROR_NONE_MAPPED 1332
#define ERROR_INVALID_SID 1337
#define ERROR_INVALID_SECURITY_DESCR 1338

USER_SYSCALL(se_open_token, 0x1B00);
USER_SYSCALL(se_token_query, 0x1B01);
USER_SYSCALL(se_token_adjust, 0x1B02);
USER_SYSCALL(se_token_dup, 0x1B03);
USER_SYSCALL(se_thread_token, 0x1B04);
USER_SYSCALL(se_logon, 0x1B05);
USER_SYSCALL(se_create_as, 0x1B06);
USER_SYSCALL(se_elevate, 0x1B07);
USER_SYSCALL(se_get_security, 0x1B08);
USER_SYSCALL(se_set_security, 0x1B09);
USER_SYSCALL(se_open_process, 0x1B0A);
USER_SYSCALL(se_named, 0x1B0B);
USER_SYSCALL(se_user, 0x1B0C);
USER_SYSCALL(se_eventlog, 0x1B10);
USER_SYSCALL(se_info, 0x1B11);
USER_SYSCALL(se_cm_info, 0x1A0A);
USER_SYSCALL(se_wf_get_path, 0x1917);
long adv_real_key(void *h, void **out);                    /* advapi32.c */

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL ok(u64 e) { if (e) { set_err((u32)e); return FALSE; } return TRUE; }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
typedef void *(WINAPI *localalloc_fn)(u32, size_t);
static void *local_alloc(size_t n)
{
    static localalloc_fn la;
    if (!la) la = (localalloc_fn)k32("LocalAlloc");
    return la ? la(0x40, n) : NULL;
}
static void local_free(void *p)
{
    typedef void *(WINAPI *lf_fn)(void *);
    static lf_fn lf;
    if (!lf) lf = (lf_fn)k32("LocalFree");
    if (lf && p) lf(p);
}
static void w2u(const wchar *w, char *out, size_t max) { size_t n = w ? utf16_to_utf8(w, wcslen(w), out, max - 1) : 0; out[n] = 0; }
static wchar *u2w_local(const char *s)
{
    size_t n = strlen(s);
    wchar *w = local_alloc(2 * n + 2);
    if (w) { size_t k = utf8_to_utf16(s, n, w, n); w[k] = 0; }
    return w;
}

/* ==== the user ============================================================================ */
static BOOL WINAPI GetUserNameW(wchar *buf, DWORD *n)
{
    wchar name[64];
    u32 len = (u32)KCALL(se_cm_info, U(CMI_USER_NAME), U(name), U(64));
    if (len >= 64 || !n) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *n < len + 1) { *n = len + 1; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, name, 2ull * len + 2);
    *n = len + 1;
    return TRUE;
}
static BOOL WINAPI GetUserNameA(char *buf, DWORD *n)
{
    wchar w[64]; DWORD wn = 64;
    if (!GetUserNameW(w, &wn)) return FALSE;
    char a[192];
    w2u(w, a, sizeof a);
    u32 al = (u32)strlen(a);
    if (!n) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *n < al + 1) { *n = al + 1; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, a, al + 1);
    *n = al + 1;
    return TRUE;
}

/* ==== SIDs ================================================================================== */
typedef se_sid SID_;
static BOOL WINAPI IsValidSid(const SID_ *s) { return s && s->rev == 1 && s->count <= 15; }
static DWORD WINAPI GetLengthSid(const SID_ *s) { return IsValidSid(s) ? se_sid_len(s) : 0; }
static BOOL WINAPI EqualSid(const SID_ *a, const SID_ *b) { return IsValidSid(a) && IsValidSid(b) && se_sid_eq(a, b); }
static BOOL WINAPI EqualPrefixSid(const SID_ *a, const SID_ *b)
{
    return IsValidSid(a) && IsValidSid(b) && a->count == b->count && a->count && !memcmp(a, b, se_sid_len(a) - 4);
}
static BOOL WINAPI CopySid(DWORD len, SID_ *d, const SID_ *s)
{
    if (!IsValidSid(s) || len < se_sid_len(s)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(d, s, se_sid_len(s));
    return TRUE;
}
static DWORD WINAPI GetSidLengthRequired(u8 n) { return 8 + 4u * n; }
static BOOL WINAPI InitializeSid(SID_ *s, const u8 *auth, u8 n)
{
    if (!s || n > 15) return FALSE;
    s->rev = 1; s->count = n; memcpy(s->auth, auth, 6);
    for (int i = 0; i < n; i++) s->sub[i] = 0;
    return TRUE;
}
static u32 *WINAPI GetSidSubAuthority(SID_ *s, DWORD i) { return &s->sub[i]; }
static u8 *WINAPI GetSidSubAuthorityCount(SID_ *s) { return &s->count; }
static u8 *WINAPI GetSidIdentifierAuthority(SID_ *s) { return s->auth; }
static BOOL WINAPI AllocateAndInitializeSid(const u8 *auth, u8 n, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, SID_ **out)
{
    if (!out || n > 8) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    SID_ *s = proc_alloc(8 + 4u * n);
    if (!s) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    u32 v[8] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    s->rev = 1; s->count = n; memcpy(s->auth, auth, 6);
    for (int i = 0; i < n; i++) s->sub[i] = v[i];
    *out = s;
    return TRUE;
}
static void *WINAPI FreeSid(SID_ *s) { if (s) proc_free(s); return NULL; }
static BOOL WINAPI ConvertSidToStringSidA(const SID_ *s, char **out)
{
    if (!IsValidSid(s) || !out) { set_err(ERROR_INVALID_SID); return FALSE; }
    char b[192];
    se_sid_format(s, b, sizeof b);
    *out = local_alloc(strlen(b) + 1);
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    strcpy(*out, b);
    return TRUE;
}
static BOOL WINAPI ConvertSidToStringSidW(const SID_ *s, wchar **out)
{
    if (!IsValidSid(s) || !out) { set_err(ERROR_INVALID_SID); return FALSE; }
    char b[192];
    se_sid_format(s, b, sizeof b);
    *out = u2w_local(b);
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    return TRUE;
}
static BOOL WINAPI ConvertStringSidToSidA(const char *str, SID_ **out)
{
    SID_ s;
    const char *end;
    if (!str || !out || se_sid_parse(str, &s, &end, 1) || *end) { set_err(ERROR_INVALID_SID); return FALSE; }
    *out = local_alloc(se_sid_len(&s));
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memcpy(*out, &s, se_sid_len(&s));
    return TRUE;
}
static BOOL WINAPI ConvertStringSidToSidW(const wchar *str, SID_ **out)
{
    char a[192];
    if (!str) { set_err(ERROR_INVALID_SID); return FALSE; }
    w2u(str, a, sizeof a);
    return ConvertStringSidToSidA(a, out);
}

static const struct { const char *sid, *name, *domain; u32 use; } known[] = {
    { "S-1-5-32-544", "Administrators", "BUILTIN", 4 },             /* SidTypeAlias */
    { "S-1-5-32-545", "Users", "BUILTIN", 4 },
    { "S-1-5-32-546", "Guests", "BUILTIN", 4 },
    { "S-1-1-0", "Everyone", "", 5 },                               /* SidTypeWellKnownGroup */
    { "S-1-5-11", "Authenticated Users", "NT AUTHORITY", 5 },
    { "S-1-5-4", "INTERACTIVE", "NT AUTHORITY", 5 },
    { "S-1-5-6", "SERVICE", "NT AUTHORITY", 5 },
    { "S-1-5-18", "SYSTEM", "NT AUTHORITY", 5 },
    { "S-1-5-19", "LOCAL SERVICE", "NT AUTHORITY", 5 },
    { "S-1-5-20", "NETWORK SERVICE", "NT AUTHORITY", 5 },
    { "S-1-3-0", "CREATOR OWNER", "", 5 },
    { "S-1-16-4096", "Low Mandatory Level", "Mandatory Label", 10 },
    { "S-1-16-8192", "Medium Mandatory Level", "Mandatory Label", 10 },
    { "S-1-16-12288", "High Mandatory Level", "Mandatory Label", 10 },
    { "S-1-16-16384", "System Mandatory Level", "Mandatory Label", 10 },
};
/* name and domain of a SID (UTF-8); 0 if unknown */
static int sid_to_name(const SID_ *s, char *name, char *dom, u32 *use)
{
    char b[192];
    se_sid_format(s, b, sizeof b);
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!strcmp(b, known[i].sid)) { strcpy(name, known[i].name); strcpy(dom, known[i].domain); *use = known[i].use; return 1; }
    se_user_info ui;
    if (KCALL(se_user, U(SEU_BYSID), U(s), U(&ui)) == 0) { strcpy(name, ui.name); strcpy(dom, "PORTALS"); *use = 1; return 1; }
    return 0;
}
static int name_to_sid(const char *n, SID_ *s, char *dom, u32 *use)
{
    const char *bs = strrchr(n, '\\');
    if (bs) n = bs + 1;
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!stricmp_(n, known[i].name)) { se_sid_parse(known[i].sid, s, NULL, 0); strcpy(dom, known[i].domain); *use = known[i].use; return 1; }
    if (!stricmp_(n, "LocalSystem")) { se_sid_parse("S-1-5-18", s, NULL, 0); strcpy(dom, "NT AUTHORITY"); *use = 5; return 1; }
    se_user_info ui;
    if (KCALL(se_user, U(SEU_BYNAME), U(n), U(&ui)) == 0) { memcpy(s, ui.sid, se_sid_len(ui.sid)); strcpy(dom, "PORTALS"); *use = 1; return 1; }
    return 0;
}
static BOOL put_w(const char *s, wchar *out, DWORD *cch)
{
    wchar w[128];
    size_t k = utf8_to_utf16(s, strlen(s), w, 127);
    w[k] = 0;
    if (!out || *cch <= k) { *cch = (DWORD)k + 1; return FALSE; }
    memcpy(out, w, 2 * k + 2);
    *cch = (DWORD)k;
    return TRUE;
}
static BOOL put_a(const char *s, char *out, DWORD *cch)
{
    size_t n = strlen(s);
    if (!out || *cch <= n) { *cch = (DWORD)n + 1; return FALSE; }
    memcpy(out, s, n + 1);
    *cch = (DWORD)n;
    return TRUE;
}
static BOOL WINAPI LookupAccountSidW(const wchar *sys, const SID_ *s, wchar *name, DWORD *cn, wchar *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    char n[64], d[32]; u32 u;
    if (!IsValidSid(s) || !cn || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!sid_to_name(s, n, d, &u)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL a = put_w(n, name, cn), b = put_w(d, dom, cd);
    if (!a || !b) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = u;
    return TRUE;
}
static BOOL WINAPI LookupAccountSidA(const char *sys, const SID_ *s, char *name, DWORD *cn, char *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    char n[64], d[32]; u32 u;
    if (!IsValidSid(s) || !cn || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!sid_to_name(s, n, d, &u)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL a = put_a(n, name, cn), b = put_a(d, dom, cd);
    if (!a || !b) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = u;
    return TRUE;
}
static BOOL WINAPI LookupAccountNameA(const char *sys, const char *n, SID_ *sid, DWORD *cb, char *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    SID_ s; char d[32]; u32 u;
    if (!n || !cb || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!name_to_sid(n, &s, d, &u)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL fits = *cb >= se_sid_len(&s) && sid;
    if (fits) memcpy(sid, &s, se_sid_len(&s));
    *cb = se_sid_len(&s);
    if (!put_a(d, dom, cd) || !fits) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = u;
    return TRUE;
}
static BOOL WINAPI LookupAccountNameW(const wchar *sys, const wchar *n, SID_ *sid, DWORD *cb, wchar *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    char a[256], d[32];
    SID_ s; u32 u;
    if (!n || !cb || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    w2u(n, a, sizeof a);
    if (!name_to_sid(a, &s, d, &u)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL fits = *cb >= se_sid_len(&s) && sid;
    if (fits) memcpy(sid, &s, se_sid_len(&s));
    *cb = se_sid_len(&s);
    if (!put_w(d, dom, cd) || !fits) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = u;
    return TRUE;
}
static BOOL WINAPI CreateWellKnownSid(u32 type, const SID_ *dom, SID_ *out, DWORD *cb)
{
    (void)dom;
    const char *s = type == 1 ? "S-1-1-0" : type == 22 ? "S-1-5-18" : type == 26 ? "S-1-5-32-544" : type == 27 ? "S-1-5-32-545" :
                    type == 17 ? "S-1-5-11" : type == 13 ? "S-1-5-4" : type == 23 ? "S-1-5-19" : type == 24 ? "S-1-5-20" :
                    type == 12 ? "S-1-5-6" : type == 3 ? "S-1-3-0" : type == 28 ? "S-1-5-32-546" :
                    type == 68 ? "S-1-16-12288" : type == 66 ? "S-1-16-4096" : type == 67 ? "S-1-16-8192" : type == 69 ? "S-1-16-16384" : NULL;
    SID_ sid;
    if (!s || !cb || se_sid_parse(s, &sid, NULL, 0)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!out || *cb < se_sid_len(&sid)) { *cb = se_sid_len(&sid); set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(out, &sid, se_sid_len(&sid));
    *cb = se_sid_len(&sid);
    return TRUE;
}
static BOOL WINAPI IsWellKnownSid(const SID_ *s, u32 type)
{
    u8 buf[68]; DWORD cb = sizeof buf;
    return CreateWellKnownSid(type, NULL, (SID_ *)buf, &cb) && EqualSid(s, (SID_ *)buf);
}

/* ==== tokens ================================================================================= */
static BOOL WINAPI OpenProcessToken(HANDLE proc, DWORD access, HANDLE *out)
{
    if (!out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *out = NULL;
    return ok(OUT_HANDLE(out, KCALL(se_open_token, U(proc), U(0), U(access), U(&wide_))));
}
static BOOL WINAPI OpenThreadToken(HANDLE th, DWORD access, BOOL self, HANDLE *out)
{
    (void)self;
    if (!out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *out = NULL;
    return ok(OUT_HANDLE(out, KCALL(se_open_token, U(th), U(1), U(access), U(&wide_))));
}
static BOOL WINAPI GetTokenInformation(HANDLE tok, u32 cls, void *buf, DWORD len, DWORD *ret)
{
    u32 need = 0;
    u64 e = KCALL(se_token_query, U(tok), U(cls), U(buf), U(buf ? len : 0), U(&need));
    if (ret) *ret = need;
    return ok(e);
}
static BOOL WINAPI SetTokenInformation(HANDLE t, u32 c, void *b, DWORD l) { (void)t; (void)c; (void)b; (void)l; return TRUE; }
static BOOL WINAPI DuplicateTokenEx(HANDLE t, DWORD a, void *sa, int lvl, int type, HANDLE *out)
{
    (void)a; (void)sa;
    if (!out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    return ok(OUT_HANDLE(out, KCALL(se_token_dup, U(t), U(type), U(lvl), U(&wide_))));
}
static BOOL WINAPI DuplicateToken(HANDLE t, int lvl, HANDLE *out) { return DuplicateTokenEx(t, 0, NULL, lvl, 2, out); }
static BOOL WINAPI SetThreadToken(HANDLE *th, HANDLE tok) { return ok(KCALL(se_thread_token, U(th ? *th : NULL), U(tok))); }
static BOOL WINAPI ImpersonateLoggedOnUser(HANDLE tok) { return ok(KCALL(se_thread_token, U(0), U(tok))); }
static BOOL WINAPI RevertToSelf(void) { return ok(KCALL(se_thread_token, U(0), U(0))); }
static BOOL WINAPI ImpersonateSelf(int lvl)
{
    HANDLE t, d;
    if (!OpenProcessToken((HANDLE)~0ull, 0xF01FF, &t)) return FALSE;
    BOOL r = DuplicateTokenEx(t, 0, NULL, lvl, 2, &d);
    sys_close(U(t));
    if (!r) return FALSE;
    r = ok(KCALL(se_thread_token, U(0), U(d)));
    sys_close(U(d));
    return r;
}
/* the token the thread acts with: its impersonation token or the process's (close it) */
static HANDLE effective_token(void)
{
    HANDLE t = NULL;
    if (OUT_HANDLE(&t, KCALL(se_open_token, U(~1ull), U(1), U(8), U(&wide_))) == 0) return t;
    if (OUT_HANDLE(&t, KCALL(se_open_token, U(~0ull), U(0), U(8), U(&wide_))) == 0) return t;
    return NULL;
}

static const char *const privs[] = { NULL, NULL, "SeCreateTokenPrivilege", "SeAssignPrimaryTokenPrivilege", "SeLockMemoryPrivilege",
    "SeIncreaseQuotaPrivilege", "SeMachineAccountPrivilege", "SeTcbPrivilege", "SeSecurityPrivilege", "SeTakeOwnershipPrivilege",
    "SeLoadDriverPrivilege", "SeSystemProfilePrivilege", "SeSystemtimePrivilege", "SeProfileSingleProcessPrivilege",
    "SeIncreaseBasePriorityPrivilege", "SeCreatePagefilePrivilege", "SeCreatePermanentPrivilege", "SeBackupPrivilege",
    "SeRestorePrivilege", "SeShutdownPrivilege", "SeDebugPrivilege", "SeAuditPrivilege", "SeSystemEnvironmentPrivilege",
    "SeChangeNotifyPrivilege", "SeRemoteShutdownPrivilege", "SeUndockPrivilege", "SeSyncAgentPrivilege",
    "SeEnableDelegationPrivilege", "SeManageVolumePrivilege", "SeImpersonatePrivilege", "SeCreateGlobalPrivilege",
    "SeTrustedCredManAccessPrivilege", "SeRelabelPrivilege", "SeIncreaseWorkingSetPrivilege", "SeTimeZonePrivilege",
    "SeCreateSymbolicLinkPrivilege", "SeDelegateSessionUserImpersonatePrivilege" };
#define N_PRIVS (sizeof privs / sizeof privs[0])
static BOOL WINAPI LookupPrivilegeValueA(const char *sys, const char *name, u32 *luid)
{
    (void)sys;
    for (u32 i = 2; name && i < N_PRIVS; i++) if (!stricmp_(name, privs[i])) { luid[0] = i; luid[1] = 0; return TRUE; }
    set_err(1313);                                             /* ERROR_NO_SUCH_PRIVILEGE */
    return FALSE;
}
static BOOL WINAPI LookupPrivilegeValueW(const wchar *sys, const wchar *name, u32 *luid)
{
    (void)sys;
    char a[64];
    if (!name) { set_err(1313); return FALSE; }
    w2u(name, a, sizeof a);
    return LookupPrivilegeValueA(NULL, a, luid);
}
static BOOL WINAPI LookupPrivilegeNameW(const wchar *sys, const u32 *luid, wchar *out, DWORD *cch)
{
    (void)sys;
    if (!luid || luid[0] < 2 || luid[0] >= N_PRIVS || !cch) { set_err(1313); return FALSE; }
    if (!put_w(privs[luid[0]], out, cch)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}
static BOOL WINAPI LookupPrivilegeNameA(const char *sys, const u32 *luid, char *out, DWORD *cch)
{
    (void)sys;
    if (!luid || luid[0] < 2 || luid[0] >= N_PRIVS || !cch) { set_err(1313); return FALSE; }
    if (!put_a(privs[luid[0]], out, cch)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}
/* TRUE with GetLastError() = ERROR_NOT_ALL_ASSIGNED when the token does not hold a privilege */
static BOOL WINAPI AdjustTokenPrivileges(HANDLE t, BOOL all, const void *np, DWORD len, void *prev, DWORD *ret)
{
    u32 r = 0;
    u64 e = KCALL(se_token_adjust, U(t), U(all), U(np), U(prev), U(prev ? len : 0), U(&r));
    if (ret) *ret = r;
    set_err((u32)e);
    return e == 0 || e == 1300;
}
/* the enabled privileges of a token as a bit mask */
static u64 token_privs(HANDLE t)
{
    u8 buf[4 + 12 * 40];
    DWORD n;
    u64 m = 0;
    if (!GetTokenInformation(t, 3, buf, sizeof buf, &n)) return 0;
    for (u32 i = 0; i < *(u32 *)buf; i++) { u32 *e = (u32 *)(buf + 4 + 12 * i); if ((e[2] & 2) && e[0] < 64) m |= 1ull << e[0]; }
    return m;
}
static BOOL WINAPI PrivilegeCheck(HANDLE t, void *set, BOOL *res)
{
    u32 *ps = set;                                             /* PRIVILEGE_SET: count, control, LUID_AND_ATTRIBUTES[] */
    if (!ps || !res) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u64 have = token_privs(t);
    u32 hit = 0;
    for (u32 i = 0; i < ps[0]; i++) { u32 *e = ps + 2 + 3 * i; if (e[0] < 64 && (have >> e[0] & 1)) { hit++; e[2] |= 0x80000000u; } }
    *res = (ps[1] & 1) ? hit == ps[0] : hit > 0;               /* PRIVILEGE_SET_ALL_NECESSARY */
    return TRUE;
}

/* user + groups of a token for the access check */
#define PW sizeof(void *)                                      /* SID_AND_ATTRIBUTES: an address, 32 bits, as wide as two addresses */
typedef struct { se_token_view v; se_group g[20]; u8 user[80]; u8 groups[2048]; } tokview;
static int token_view(HANDLE tok, tokview *tv)
{
    DWORD n;
    if (!GetTokenInformation(tok, 1, tv->user, sizeof tv->user, &n)) return 0;
    if (!GetTokenInformation(tok, 2, tv->groups, sizeof tv->groups, &n)) return 0;
    u32 cnt = *(u32 *)tv->groups, k = 0;
    tv->v.user = *(void **)tv->user;
    tv->v.integrity = SE_IL_MEDIUM;
    for (u32 i = 0; i < cnt && k < 20; i++) {
        void *sid = *(void **)(tv->groups + PW + 2 * PW * i);
        u32 attr = *(u32 *)(tv->groups + 2 * PW + 2 * PW * i);
        if (attr & SE_GROUP_INTEGRITY) { tv->v.integrity = ((SID_ *)sid)->sub[0]; continue; }
        tv->g[k].sid = sid; tv->g[k++].attr = attr;
    }
    tv->v.groups = tv->g; tv->v.ngroups = (int)k;
    tv->v.privs = token_privs(tok);
    return 1;
}
static BOOL WINAPI CheckTokenMembership(HANDLE tok, const SID_ *s, BOOL *is)
{
    if (!is || !IsValidSid(s)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    HANDLE t = tok ? tok : effective_token();
    tokview *tv = proc_alloc(sizeof *tv);
    BOOL r = t && tv && token_view(t, tv);
    if (r) *is = se_token_has(&tv->v, s, 0);
    if (!tok && t) sys_close(U(t));
    if (tv) proc_free(tv);
    return r;
}
static BOOL WINAPI IsUserAnAdmin(void) { return KCALL(se_info, U(2)) == 1; }

static BOOL WINAPI LogonUserA(const char *user, const char *dom, const char *pw, DWORD type, DWORD prov, HANDLE *out)
{
    (void)dom; (void)prov;
    if (!user || !out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *out = NULL;
    return ok(OUT_HANDLE(out, KCALL(se_logon, U(user), U(pw ? pw : ""), U(type), U(&wide_))));
}
static BOOL WINAPI LogonUserW(const wchar *user, const wchar *dom, const wchar *pw, DWORD type, DWORD prov, HANDLE *out)
{
    (void)dom;
    char u[128], p[128];
    if (!user) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    w2u(user, u, sizeof u); w2u(pw, p, sizeof p);
    BOOL r = LogonUserA(u, NULL, p, type, prov, out);
    memset(p, 0, sizeof p);
    return r;
}
typedef struct { HANDLE hProcess, hThread; DWORD dwProcessId, dwThreadId; } PROCINFO;
static void cmdline_of(const char *app, const char *cmd, char *line, size_t max)
{
    if (cmd && *cmd) fmt_snprintf(line, max, "%s", cmd);
    else fmt_snprintf(line, max, "\"%s\"", app ? app : "");
}
static BOOL finish_create(u64 e, u64 *out, PROCINFO *pi)
{
    if (e) { set_err((u32)e); return FALSE; }
    if (pi) { pi->hProcess = (HANDLE)out[0]; pi->hThread = (HANDLE)out[1]; pi->dwProcessId = (DWORD)out[2]; pi->dwThreadId = (DWORD)out[3]; }
    else { sys_close(out[0]); sys_close(out[1]); }
    return TRUE;
}
static BOOL WINAPI CreateProcessAsUserA(HANDLE tok, const char *app, char *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags,
                                        void *env, const char *dir, void *si, PROCINFO *pi)
{
    (void)psa; (void)tsa; (void)inherit; (void)dir; (void)si;
    char line[1024];
    u64 out[4];
    cmdline_of(app, cmd, line, sizeof line);
    return finish_create(KCALL(se_create_as, U(tok), U(line), U((flags & 0x400) ? env : NULL), U(flags), U(out)), out, pi);
}
static BOOL WINAPI CreateProcessAsUserW(HANDLE tok, const wchar *app, wchar *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags,
                                        void *env, const wchar *dir, void *si, PROCINFO *pi)
{
    char a[260], c[1024];
    w2u(app, a, sizeof a); w2u(cmd, c, sizeof c);
    return CreateProcessAsUserA(tok, app ? a : NULL, cmd ? c : NULL, psa, tsa, inherit, flags, env, NULL, si, pi);
    (void)dir;
}
static BOOL WINAPI CreateProcessWithLogonW(const wchar *user, const wchar *dom, const wchar *pw, DWORD lf, const wchar *app, wchar *cmd,
                                           DWORD flags, void *env, const wchar *dir, void *si, PROCINFO *pi)
{
    (void)lf;
    HANDLE t;
    if (!LogonUserW(user, dom, pw, 2, 0, &t)) return FALSE;
    BOOL r = CreateProcessAsUserW(t, app, cmd, NULL, NULL, FALSE, flags, env, dir, si, pi);
    u32 e = TEB_LAST_ERROR(teb());
    sys_close(U(t));
    set_err(e);
    return r;
}
/* shell32's "runas" (and programs whose manifest asks for an administrator): the kernel shows the
 * consent prompt on the secure desktop and starts the program elevated. 1223 = the user said no. */
static BOOL WINAPI PortalsCreateProcessElevated(const wchar *cmd, PROCINFO *pi)
{
    char c[1024];
    u64 out[4];
    w2u(cmd, c, sizeof c);
    return finish_create(KCALL(se_elevate, U(c), U(0), U(0), U(out)), out, pi);
}

/* ==== ACLs and security descriptors ======================================================= */
typedef struct { u8 rev, sbz; u16 control; PAD64(pad) void *owner, *group, *sacl, *dacl; } SD_ABS;
static int is_rel(const void *sd) { return (((const u16 *)sd)[1] & SE_SELF_RELATIVE) != 0; }
/* any descriptor -> self-relative in buf; returns the length (0 = bad, or > max = too small) */
u32 se_sd_to_rel(const void *sd, u8 *buf, u32 max)
{
    if (!sd || ((const u8 *)sd)[0] != 1) return 0;
    if (is_rel(sd)) {
        u32 n = se_sd_len(sd, 0x10000);
        if (n && n <= max) memcpy(buf, sd, n);
        return n;
    }
    const SD_ABS *a = sd;
    const void *dacl = (a->control & SE_DACL_PRESENT) ? a->dacl : NULL, *sacl = (a->control & SE_SACL_PRESENT) ? a->sacl : NULL;
    u32 n = se_sd_build(buf, max, a->control & ~(SE_SELF_RELATIVE | SE_DACL_PRESENT | SE_SACL_PRESENT), a->owner, a->group, sacl, dacl);
    if (n <= max && (a->control & SE_DACL_PRESENT) && !a->dacl) buf[2] |= SE_DACL_PRESENT;      /* a NULL DACL */
    return n;
}
/* SECURITY_ATTRIBUTES -> { u32 len; descriptor } for the kernel (kernel32.c: named objects); NULL if none */
void *se_sa_block(const void *sa)
{
    const struct { u32 len; void *sd; BOOL inherit; } *s = sa;
    if (!s || !s->sd) return NULL;
    u8 *b = proc_alloc(4 + 2048);
    if (!b) return NULL;
    u32 n = se_sd_to_rel(s->sd, b + 4, 2048);
    if (!n || n > 2048) { proc_free(b); return NULL; }
    *(u32 *)b = n;
    return b;
}
USER_SYSCALL(se_create_sd, 0x1B13);
/* lpSecurityAttributes of CreateFile / CreateDirectory / CreateFileMapping / RegCreateKeyEx: the kernel uses
 * the descriptor for the object the calling thread creates next (SE_SYS_CREATE_SD). 1 = one was set. */
int se_sa_push(const void *sa)
{
    u8 *blk = se_sa_block(sa);
    if (!blk) return 0;
    u64 e = KCALL(se_create_sd, KA((blk + 4)), KA(*(u32 *)blk));
    proc_free(blk);
    return e == 0;
}
void se_sa_pop(void) { KCALL(se_create_sd, 0, 0); }
static BOOL WINAPI InitializeSecurityDescriptor(void *sd, DWORD rev)
{
    if (!sd) return FALSE;
    memset(sd, 0, sizeof(SD_ABS)); ((u8 *)sd)[0] = (u8)rev;
    return TRUE;
}
static BOOL WINAPI SetSecurityDescriptorDacl(SD_ABS *sd, BOOL present, void *acl, BOOL def)
{
    if (!sd || is_rel(sd)) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    sd->control = (u16)((sd->control & ~0xC) | (present ? 4 : 0) | (def ? 8 : 0));
    sd->dacl = present ? acl : NULL;
    return TRUE;
}
static BOOL WINAPI SetSecurityDescriptorSacl(SD_ABS *sd, BOOL present, void *acl, BOOL def)
{
    if (!sd || is_rel(sd)) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    sd->control = (u16)((sd->control & ~0x30) | (present ? 0x10 : 0) | (def ? 0x20 : 0));
    sd->sacl = present ? acl : NULL;
    return TRUE;
}
static BOOL WINAPI SetSecurityDescriptorOwner(SD_ABS *sd, void *o, BOOL def) { if (!sd || is_rel(sd)) return FALSE; sd->owner = o; sd->control = (u16)((sd->control & ~1) | (def ? 1 : 0)); return TRUE; }
static BOOL WINAPI SetSecurityDescriptorGroup(SD_ABS *sd, void *g, BOOL def) { if (!sd || is_rel(sd)) return FALSE; sd->group = g; sd->control = (u16)((sd->control & ~2) | (def ? 2 : 0)); return TRUE; }
static BOOL WINAPI SetSecurityDescriptorControl(SD_ABS *sd, u16 mask, u16 bits) { if (!sd) return FALSE; sd->control = (u16)((sd->control & ~mask) | (bits & mask)); return TRUE; }
static void *sd_part(const void *sd, int which)            /* 0 owner 1 group 2 sacl 3 dacl */
{
    if (!is_rel(sd)) { const SD_ABS *a = sd; return which == 0 ? a->owner : which == 1 ? a->group : which == 2 ? a->sacl : a->dacl; }
    u32 off = ((const u32 *)sd)[1 + which];
    return off ? (u8 *)sd + off : NULL;
}
static BOOL WINAPI GetSecurityDescriptorDacl(const void *sd, BOOL *present, void **acl, BOOL *def)
{
    if (!sd || !present) return FALSE;
    u16 c = ((const u16 *)sd)[1];
    *present = (c & 4) != 0;
    if (*present) { if (acl) *acl = sd_part(sd, 3); if (def) *def = (c & 8) != 0; }
    return TRUE;
}
static BOOL WINAPI GetSecurityDescriptorSacl(const void *sd, BOOL *present, void **acl, BOOL *def)
{
    if (!sd || !present) return FALSE;
    u16 c = ((const u16 *)sd)[1];
    *present = (c & 0x10) != 0;
    if (*present) { if (acl) *acl = sd_part(sd, 2); if (def) *def = (c & 0x20) != 0; }
    return TRUE;
}
static BOOL WINAPI GetSecurityDescriptorOwner(const void *sd, void **o, BOOL *def) { if (!sd || !o) return FALSE; *o = sd_part(sd, 0); if (def) *def = ((const u16 *)sd)[1] & 1; return TRUE; }
static BOOL WINAPI GetSecurityDescriptorGroup(const void *sd, void **g, BOOL *def) { if (!sd || !g) return FALSE; *g = sd_part(sd, 1); if (def) *def = (((const u16 *)sd)[1] & 2) != 0; return TRUE; }
static BOOL WINAPI GetSecurityDescriptorControl(const void *sd, u16 *c, DWORD *rev) { if (!sd || !c) return FALSE; *c = ((const u16 *)sd)[1]; if (rev) *rev = 1; return TRUE; }
static DWORD WINAPI GetSecurityDescriptorLength(const void *sd)
{
    u8 tmp[4096];
    return se_sd_to_rel(sd, tmp, sizeof tmp);
}
static BOOL WINAPI IsValidSecurityDescriptor(const void *sd)
{
    if (!sd || ((const u8 *)sd)[0] != 1) return FALSE;
    return is_rel(sd) ? se_sd_len(sd, 0x10000) != 0 : TRUE;
}
static BOOL WINAPI MakeSelfRelativeSD(const void *abs, void *rel, DWORD *len)
{
    u8 tmp[4096];
    u32 n = se_sd_to_rel(abs, tmp, sizeof tmp);
    if (!n || n > sizeof tmp || !len) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    if (!rel || *len < n) { *len = n; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(rel, tmp, n);
    *len = n;
    return TRUE;
}
static BOOL WINAPI MakeAbsoluteSD(const void *rel, SD_ABS *abs, DWORD *abslen, void *dacl, DWORD *dlen, void *sacl, DWORD *slen,
                                  void *owner, DWORD *olen, void *group, DWORD *glen)
{
    se_sd_view v;
    u32 n = rel ? se_sd_len(rel, 0x10000) : 0;
    if (!n || se_sd_parse(rel, n, &v)) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    u32 nd = v.dacl ? se_acl_size(v.dacl) : 0, ns = v.sacl ? se_acl_size(v.sacl) : 0, no = v.owner ? se_sid_len(v.owner) : 0, ng = v.group ? se_sid_len(v.group) : 0;
    BOOL fits = abslen && *abslen >= sizeof(SD_ABS) && (!nd || (dlen && *dlen >= nd)) && (!ns || (slen && *slen >= ns)) &&
                (!no || (olen && *olen >= no)) && (!ng || (glen && *glen >= ng));
    if (abslen) *abslen = sizeof(SD_ABS);
    if (dlen) *dlen = nd;
    if (slen) *slen = ns;
    if (olen) *olen = no;
    if (glen) *glen = ng;
    if (!fits) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memset(abs, 0, sizeof *abs);
    abs->rev = 1; abs->control = v.control & (u16)~SE_SELF_RELATIVE;
    if (nd) { memcpy(dacl, v.dacl, nd); abs->dacl = dacl; }
    if (ns) { memcpy(sacl, v.sacl, ns); abs->sacl = sacl; }
    if (no) { memcpy(owner, v.owner, no); abs->owner = owner; }
    if (ng) { memcpy(group, v.group, ng); abs->group = group; }
    return TRUE;
}
static BOOL WINAPI InitializeAcl(void *acl, DWORD size, DWORD rev)
{
    (void)rev;
    if (!acl || se_acl_init(acl, size)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    ((u8 *)acl)[0] = (u8)(rev ? rev : 2);
    return TRUE;
}
static BOOL add_ace(void *acl, u8 type, DWORD fl, DWORD mask, const void *sid)
{
    if (!acl || !IsValidSid(sid)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (se_acl_add(acl, type, (u8)fl, mask, sid)) { set_err(1344); return FALSE; }      /* ERROR_ALLOTTED_SPACE_EXCEEDED */
    return TRUE;
}
static BOOL WINAPI AddAccessAllowedAce(void *acl, DWORD rev, DWORD mask, void *sid) { (void)rev; return add_ace(acl, SE_ACE_ALLOWED, 0, mask, sid); }
static BOOL WINAPI AddAccessAllowedAceEx(void *acl, DWORD rev, DWORD fl, DWORD mask, void *sid) { (void)rev; return add_ace(acl, SE_ACE_ALLOWED, fl, mask, sid); }
static BOOL WINAPI AddAccessDeniedAce(void *acl, DWORD rev, DWORD mask, void *sid) { (void)rev; return add_ace(acl, SE_ACE_DENIED, 0, mask, sid); }
static BOOL WINAPI AddAccessDeniedAceEx(void *acl, DWORD rev, DWORD fl, DWORD mask, void *sid) { (void)rev; return add_ace(acl, SE_ACE_DENIED, fl, mask, sid); }
static BOOL WINAPI AddMandatoryAce(void *acl, DWORD rev, DWORD fl, DWORD policy, void *sid) { (void)rev; return add_ace(acl, SE_ACE_LABEL, fl, policy, sid); }
static BOOL WINAPI IsValidAcl(const void *acl) { return acl && se_acl_valid(acl, 0x10000); }
static BOOL WINAPI GetAce(const void *acl, DWORD i, void **ace)
{
    if (!IsValidAcl(acl) || (int)i >= se_acl_count(acl) || !ace) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *ace = (void *)se_acl_ace(acl, (int)i);
    return TRUE;
}
static BOOL WINAPI DeleteAce(void *acl, DWORD i)
{
    if (!IsValidAcl(acl) || (int)i >= se_acl_count(acl)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u8 *e = (u8 *)se_acl_ace(acl, (int)i), *end = (u8 *)acl + se_acl_used(acl);
    u32 n = *(u16 *)(e + 2);
    memmove(e, e + n, (size_t)(end - e - n));
    *(u16 *)((u8 *)acl + 4) -= 1;
    return TRUE;
}
static BOOL WINAPI GetAclInformation(const void *acl, void *out, DWORD len, int cls)
{
    if (!IsValidAcl(acl) || !out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u32 *o = out;
    if (cls == 1 && len >= 4) o[0] = ((const u8 *)acl)[0];                       /* AclRevisionInformation */
    else if (cls == 2 && len >= 12) { o[0] = (u32)se_acl_count(acl); o[1] = se_acl_used(acl); o[2] = se_acl_size(acl) - se_acl_used(acl); }
    else { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}
/* SetEntriesInAclW: EXPLICIT_ACCESS entries with SID trustees merged into a copy of old (LocalAlloc) */
typedef struct { DWORD perms, mode, inherit; PAD64(pad) struct { void *mult; int op, form, type; void *name; } t; } EXPLICIT_ACCESS_;
static DWORD set_entries(u32 n, const EXPLICIT_ACCESS_ *ea, const void *old, void **out, int ansi);
static DWORD WINAPI SetEntriesInAclW(u32 n, const EXPLICIT_ACCESS_ *ea, const void *old, void **out) { return set_entries(n, ea, old, out, 0); }
static DWORD WINAPI SetEntriesInAclA(u32 n, const EXPLICIT_ACCESS_ *ea, const void *old, void **out) { return set_entries(n, ea, old, out, 1); }
static DWORD set_entries(u32 n, const EXPLICIT_ACCESS_ *ea, const void *old, void **out, int ansi)
{
    if (!out) return ERROR_INVALID_PARAMETER;
    u32 size = 8 + (old ? se_acl_used(old) : 0);
    SID_ sids[32];
    if (n > 32) return ERROR_INVALID_PARAMETER;
    for (u32 i = 0; i < n; i++) {
        if (ea[i].t.form == 0) memcpy(&sids[i], ea[i].t.name, se_sid_len(ea[i].t.name));     /* TRUSTEE_IS_SID */
        else {
            char a[128], d[32]; u32 u;
            if (ansi) { strncpy(a, ea[i].t.name, sizeof a - 1); a[sizeof a - 1] = 0; } else w2u(ea[i].t.name, a, sizeof a);
            if (!name_to_sid(a, &sids[i], d, &u)) return ERROR_NONE_MAPPED;
        }
        size += 8 + se_sid_len(&sids[i]);
    }
    u8 *acl = local_alloc(size);
    if (!acl) return ERROR_NOT_ENOUGH_MEMORY;
    se_acl_init(acl, size);
    /* denies first, then the old entries (minus what SET/REVOKE replace), then the grants */
    for (u32 i = 0; i < n; i++) if (ea[i].mode == 3) se_acl_add(acl, SE_ACE_DENIED, (u8)ea[i].inherit, ea[i].perms, &sids[i]);
    for (int k = 0; old && k < se_acl_count(old); k++) {
        const u8 *e = se_acl_ace(old, k);
        int drop = 0;
        for (u32 i = 0; i < n; i++) if ((ea[i].mode == 2 || ea[i].mode == 4) && se_sid_eq(e + 8, &sids[i])) drop = 1;   /* SET_ACCESS, REVOKE_ACCESS */
        if (!drop) se_acl_add(acl, e[0], e[1], *(u32 *)(e + 4), e + 8);
    }
    for (u32 i = 0; i < n; i++) if (ea[i].mode == 1 || ea[i].mode == 2) se_acl_add(acl, SE_ACE_ALLOWED, (u8)ea[i].inherit, ea[i].perms, &sids[i]);
    *out = acl;
    return 0;
}

static BOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorA(const char *s, DWORD rev, void **sd, DWORD *len)
{
    u8 tmp[2048];
    u32 n = 0;
    if (!s || !sd || rev != 1) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    u8 user[80]; DWORD un;
    HANDLE t = effective_token();
    void *owner = t && GetTokenInformation(t, 1, user, sizeof user, &un) ? *(void **)user : NULL;
    if (t) sys_close(U(t));
    if (se_sddl_to_sd(s, owner, tmp, sizeof tmp, &n) || n > sizeof tmp) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    *sd = local_alloc(n);
    if (!*sd) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memcpy(*sd, tmp, n);
    if (len) *len = n;
    return TRUE;
}
static BOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorW(const wchar *s, DWORD rev, void **sd, DWORD *len)
{
    char a[2048];
    if (!s) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    w2u(s, a, sizeof a);
    return ConvertStringSecurityDescriptorToSecurityDescriptorA(a, rev, sd, len);
}
static BOOL WINAPI ConvertSecurityDescriptorToStringSecurityDescriptorA(const void *sd, DWORD rev, DWORD info, char **out, DWORD *len)
{
    u8 rel[4096];
    char s[4096];
    u32 n = se_sd_to_rel(sd, rel, sizeof rel);
    if (!n || n > sizeof rel || rev != 1 || !out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    int k = se_sd_to_sddl(rel, n, info, s, sizeof s);
    if (k < 0 || k >= (int)sizeof s) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    *out = local_alloc((size_t)k + 1);
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memcpy(*out, s, (size_t)k + 1);
    if (len) *len = (DWORD)k + 1;
    return TRUE;
}
static BOOL WINAPI ConvertSecurityDescriptorToStringSecurityDescriptorW(const void *sd, DWORD rev, DWORD info, wchar **out, DWORD *len)
{
    char *a; DWORD n;
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, rev, info, &a, &n)) return FALSE;
    *out = u2w_local(a);
    local_free(a);
    if (len) *len = n;
    return *out != NULL;
}

static BOOL WINAPI MapGenericMask(DWORD *mask, const se_mapping *m) { if (mask && m) *mask = se_map_generic(*mask, m); return TRUE; }
static BOOL WINAPI AccessCheck(const void *sd, HANDLE tok, DWORD desired, const se_mapping *m, void *ps, DWORD *pslen, DWORD *granted, BOOL *status)
{
    (void)ps;
    u8 rel[4096];
    u32 n = se_sd_to_rel(sd, rel, sizeof rel);
    tokview *tv = proc_alloc(sizeof *tv);
    if (!n || n > sizeof rel || !m || !granted || !status || !tv) { if (tv) proc_free(tv); set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    if (!token_view(tok, tv)) { proc_free(tv); return FALSE; }
    u32 g = 0, e = se_access_check(rel, n, &tv->v, desired, m, &g);
    proc_free(tv);
    if (pslen) *pslen = 0;
    *granted = g;
    *status = e == 0;
    set_err(e);
    return TRUE;
}

/* ==== security of objects ================================================================ */
static DWORD get_sd(u64 kind, u64 target, DWORD info, void **out)
{
    u32 need = 0;
    u8 probe[20];
    u64 e = KCALL(se_get_security, kind, target, U(info), U(probe), U(0), U(&need));
    if (e != ERROR_INSUFFICIENT_BUFFER && e) return (DWORD)e;
    u8 *sd = local_alloc(need + 16);
    if (!sd) return ERROR_NOT_ENOUGH_MEMORY;
    e = KCALL(se_get_security, kind, target, U(info), U(sd), U(need + 16), U(&need));
    if (e) { local_free(sd); return (DWORD)e; }
    *out = sd;
    return 0;
}
static BOOL WINAPI GetFileSecurityW(const wchar *path, DWORD info, void *sd, DWORD len, DWORD *need)
{
    char a[780];
    u32 n = 0;
    if (!path) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    w2u(path, a, sizeof a);
    u64 e = KCALL(se_get_security, U(SEK_FILE), U(a), U(info), U(sd), U(sd ? len : 0), U(&n));
    if (need) *need = n;
    return ok(e);
}
static BOOL WINAPI GetFileSecurityA(const char *path, DWORD info, void *sd, DWORD len, DWORD *need)
{
    u32 n = 0;
    u64 e = KCALL(se_get_security, U(SEK_FILE), U(path), U(info), U(sd), U(sd ? len : 0), U(&n));
    if (need) *need = n;
    return ok(e);
}
static BOOL set_file_sd(const char *path, DWORD info, const void *sd)
{
    u8 rel[4096];
    u32 n = se_sd_to_rel(sd, rel, sizeof rel);
    if (!n || n > sizeof rel) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    return ok(KCALL(se_set_security, U(SEK_FILE), U(path), U(info), U(rel), U(n)));
}
static BOOL WINAPI SetFileSecurityA(const char *path, DWORD info, const void *sd) { return set_file_sd(path, info, sd); }
static BOOL WINAPI SetFileSecurityW(const wchar *path, DWORD info, const void *sd)
{
    char a[780];
    if (!path) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    w2u(path, a, sizeof a);
    return set_file_sd(a, info, sd);
}
static BOOL WINAPI GetKernelObjectSecurity(HANDLE h, DWORD info, void *sd, DWORD len, DWORD *need)
{
    u32 n = 0;
    u64 e = KCALL(se_get_security, U(SEK_HANDLE), U(h), U(info), U(sd), U(sd ? len : 0), U(&n));
    if (need) *need = n;
    return ok(e);
}
static BOOL WINAPI SetKernelObjectSecurity(HANDLE h, DWORD info, const void *sd)
{
    u8 rel[4096];
    u32 n = se_sd_to_rel(sd, rel, sizeof rel);
    if (!n || n > sizeof rel) { set_err(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
    return ok(KCALL(se_set_security, U(SEK_HANDLE), U(h), U(info), U(rel), U(n)));
}
static LONG WINAPI RegGetKeySecurity(void *h, DWORD info, void *sd, DWORD *cb)
{
    void *k;
    LONG e = (LONG)adv_real_key(h, &k);
    if (e) return e;
    if (!cb) return ERROR_INVALID_PARAMETER;
    u32 n = 0;
    e = (LONG)KCALL(se_get_security, U(SEK_HANDLE), U(k), U(info), U(sd), U(sd ? *cb : 0), U(&n));
    *cb = n;
    return e;
}
static LONG WINAPI RegSetKeySecurity(void *h, DWORD info, const void *sd)
{
    void *k;
    u8 rel[4096];
    LONG e = (LONG)adv_real_key(h, &k);
    if (e) return e;
    u32 n = se_sd_to_rel(sd, rel, sizeof rel);
    if (!n || n > sizeof rel) return ERROR_INVALID_SECURITY_DESCR;
    return (LONG)KCALL(se_set_security, U(SEK_HANDLE), U(k), U(info), U(rel), U(n));
}
/* an object handle of SE_OBJECT_TYPE type -> what the kernel wants */
static DWORD target_of(HANDLE h, int type, u64 *kind, u64 *target, char *path)
{
    if (type == 1) {                                           /* SE_FILE_OBJECT: by the handle's path */
        if (KCALL(se_wf_get_path, U(h), U(path))) return ERROR_INVALID_HANDLE;
        *kind = SEK_FILE; *target = U(path);
        return 0;
    }
    if (type == 4) { void *k; DWORD e = (DWORD)adv_real_key(h, &k); if (e) return e; *kind = SEK_HANDLE; *target = U(k); return 0; }
    *kind = SEK_HANDLE; *target = U(h);
    return 0;
}
static void sd_parts(void *sd, void **owner, void **group, void **dacl, void **sacl)
{
    if (owner) *owner = sd_part(sd, 0);
    if (group) *group = sd_part(sd, 1);
    if (dacl) *dacl = (((u16 *)sd)[1] & 4) ? sd_part(sd, 3) : NULL;
    if (sacl) *sacl = (((u16 *)sd)[1] & 0x10) ? sd_part(sd, 2) : NULL;
}
static DWORD WINAPI GetSecurityInfo(HANDLE h, int type, DWORD info, void **owner, void **group, void **dacl, void **sacl, void **psd)
{
    u64 kind, target;
    char path[1024];
    void *sd = NULL;
    DWORD e = target_of(h, type, &kind, &target, path);
    if (!e) e = get_sd(kind, target, info, &sd);
    if (e) return e;
    sd_parts(sd, owner, group, dacl, sacl);
    if (psd) *psd = sd;                                        /* (without ppSD the pointers stay valid: not freed) */
    return 0;
}
static DWORD set_parts(u64 kind, u64 target, DWORD info, void *owner, void *group, void *dacl, void *sacl)
{
    u8 rel[4096];
    u16 control = 0;
    if (info & 0x80000000u) control |= SE_DACL_PROTECTED;      /* PROTECTED_DACL_SECURITY_INFORMATION */
    u32 n = se_sd_build(rel, sizeof rel, control, info & 1 ? owner : NULL, info & 2 ? group : NULL, info & 0x18 ? sacl : NULL, info & 4 ? dacl : NULL);
    if (n > sizeof rel) return ERROR_INVALID_SECURITY_DESCR;
    if ((info & 4) && !dacl) rel[2] |= SE_DACL_PRESENT;
    return (DWORD)KCALL(se_set_security, kind, target, U(info & 0x1F), U(rel), U(n));
}
static DWORD WINAPI SetSecurityInfo(HANDLE h, int type, DWORD info, void *owner, void *group, void *dacl, void *sacl)
{
    u64 kind, target;
    char path[1024];
    DWORD e = target_of(h, type, &kind, &target, path);
    return e ? e : set_parts(kind, target, info, owner, group, dacl, sacl);
}
/* a registry key by name: "MACHINE\..", "CURRENT_USER\..", "CLASSES_ROOT\..", "USERS\.." */
typedef LONG (WINAPI *regopen_fn)(void *, const wchar *, DWORD, DWORD, void **);
static DWORD open_named_key(const wchar *name, DWORD access, void **key)
{
    static const struct { const char *n; u64 root; } roots[] = { { "MACHINE", 0x80000002 }, { "CURRENT_USER", 0x80000001 },
        { "CLASSES_ROOT", 0x80000000 }, { "USERS", 0x80000003 }, { "HKEY_LOCAL_MACHINE", 0x80000002 }, { "HKEY_CURRENT_USER", 0x80000001 } };
    char a[600];
    w2u(name, a, sizeof a);
    char *bs = strchr(a, '\\');
    if (bs) *bs = 0;
    regopen_fn ro = (regopen_fn)find_export(find_dll("advapi32.dll"), "RegOpenKeyExW");
    for (unsigned i = 0; i < sizeof roots / sizeof roots[0]; i++) if (!stricmp_(a, roots[i].n)) {
        const wchar *sub = name;
        while (*sub && *sub != '\\') sub++;
        if (*sub) sub++;
        return (DWORD)ro((void *)(s64)(s32)roots[i].root, sub, 0, access, key);
    }
    return ERROR_INVALID_PARAMETER;
}
typedef LONG (WINAPI *regclose_fn)(void *);
static void close_key(void *k) { regclose_fn rc = (regclose_fn)find_export(find_dll("advapi32.dll"), "RegCloseKey"); if (rc) rc(k); }
static DWORD WINAPI GetNamedSecurityInfoW(const wchar *name, int type, DWORD info, void **owner, void **group, void **dacl, void **sacl, void **psd)
{
    void *sd = NULL;
    DWORD e;
    if (!name) return ERROR_INVALID_PARAMETER;
    if (type == 1) { char a[780]; w2u(name, a, sizeof a); e = get_sd(SEK_FILE, U(a), info, &sd); }
    else if (type == 4) {
        void *k;
        if ((e = open_named_key(name, 0x20000, &k))) return e;
        e = get_sd(SEK_HANDLE, U(k), info, &sd);
        close_key(k);
    } else return ERROR_INVALID_PARAMETER;
    if (e) return e;
    sd_parts(sd, owner, group, dacl, sacl);
    if (psd) *psd = sd;
    return 0;
}
static DWORD WINAPI GetNamedSecurityInfoA(const char *name, int type, DWORD info, void **owner, void **group, void **dacl, void **sacl, void **psd)
{
    wchar w[780];
    if (!name) return ERROR_INVALID_PARAMETER;
    w[utf8_to_utf16(name, strlen(name), w, 779)] = 0;
    return GetNamedSecurityInfoW(w, type, info, owner, group, dacl, sacl, psd);
}
static DWORD WINAPI SetNamedSecurityInfoW(wchar *name, int type, DWORD info, void *owner, void *group, void *dacl, void *sacl)
{
    if (!name) return ERROR_INVALID_PARAMETER;
    if (type == 1) { char a[780]; w2u(name, a, sizeof a); return set_parts(SEK_FILE, U(a), info, owner, group, dacl, sacl); }
    if (type == 4) {
        void *k;
        DWORD e = open_named_key(name, ((info & 4) ? 0x40000 : 0) | ((info & 3) ? 0x80000 : 0) | 0x20000, &k);
        if (e) return e;
        e = set_parts(SEK_HANDLE, U(k), info, owner, group, dacl, sacl);
        close_key(k);
        return e;
    }
    return ERROR_INVALID_PARAMETER;
}
static DWORD WINAPI SetNamedSecurityInfoA(char *name, int type, DWORD info, void *owner, void *group, void *dacl, void *sacl)
{
    wchar w[780];
    if (!name) return ERROR_INVALID_PARAMETER;
    w[utf8_to_utf16(name, strlen(name), w, 779)] = 0;
    return SetNamedSecurityInfoW(w, type, info, owner, group, dacl, sacl);
}

/* ==== the event log ======================================================================= */
typedef struct { u32 magic; char source[64]; } evsrc;
static HANDLE WINAPI RegisterEventSourceA(const char *srv, const char *src)
{
    (void)srv;
    evsrc *e = proc_alloc(sizeof *e);
    if (!e) return NULL;
    e->magic = 0xE7E0;
    strncpy(e->source, src ? src : "Application", sizeof e->source - 1); e->source[sizeof e->source - 1] = 0;
    return (void *)e;
}
static HANDLE WINAPI RegisterEventSourceW(const wchar *srv, const wchar *src)
{
    (void)srv;
    char a[64];
    w2u(src, a, sizeof a);
    return RegisterEventSourceA(NULL, src ? a : NULL);
}
static BOOL WINAPI DeregisterEventSource(HANDLE h) { evsrc *e = (void *)h; if (e && e->magic == 0xE7E0) { e->magic = 0; proc_free(e); } return TRUE; }
static BOOL WINAPI ReportEventW(HANDLE h, u16 type, u16 cat, DWORD id, void *sid, u16 n, DWORD datalen, const wchar **strs, void *data)
{
    (void)cat; (void)sid; (void)datalen; (void)data;
    evsrc *e = (void *)h;
    char line[1000];
    int k = 0;
    if (!e || e->magic != 0xE7E0) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    for (u16 i = 0; strs && i < n && k < 900; i++) {
        if (i) line[k++] = ' ';
        k += (int)utf16_to_utf8(strs[i], wcslen(strs[i]), line + k, (size_t)(990 - k));
    }
    line[k] = 0;
    return ok(KCALL(se_eventlog, U(e->source), U(type), U(id), U(line)));
}
static BOOL WINAPI ReportEventA(HANDLE h, u16 type, u16 cat, DWORD id, void *sid, u16 n, DWORD datalen, const char **strs, void *data)
{
    (void)cat; (void)sid; (void)datalen; (void)data;
    evsrc *e = (void *)h;
    char line[1000];
    int k = 0;
    if (!e || e->magic != 0xE7E0) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    for (u16 i = 0; strs && i < n && k < 900; i++) k += fmt_snprintf(line + k, (size_t)(990 - k), "%s%s", i ? " " : "", strs[i]);
    line[k < 999 ? k : 999] = 0;
    return ok(KCALL(se_eventlog, U(e->source), U(type), U(id), U(line)));
}
static HANDLE WINAPI OpenEventLogW(const wchar *s, const wchar *n) { (void)s; (void)n; return (HANDLE)0xE7E1; }
static HANDLE WINAPI OpenEventLogA(const char *s, const char *n) { (void)s; (void)n; return (HANDLE)0xE7E1; }
static BOOL WINAPI CloseEventLog(HANDLE h) { (void)h; return TRUE; }
static BOOL WINAPI ReadEventLogW(HANDLE h, DWORD f, DWORD o, void *b, DWORD n, DWORD *r, DWORD *m)
{
    (void)h; (void)f; (void)o; (void)b; (void)n;
    if (r) *r = 0;
    if (m) *m = 0;
    set_err(38);                                               /* ERROR_HANDLE_EOF: the log is a text file */
    return FALSE;
}
static BOOL WINAPI GetNumberOfEventLogRecords(HANDLE h, DWORD *n) { (void)h; if (n) *n = 0; return TRUE; }
static BOOL WINAPI ClearEventLogW(HANDLE h, const wchar *b) { (void)h; (void)b; return TRUE; }

/* ==== netapi32: local accounts ============================================================= */
typedef struct { wchar *name, *password; DWORD password_age, priv; wchar *home_dir, *comment; DWORD flags; wchar *script_path; } USER_INFO_1;
static wchar *wdup_into(u8 **p, const char *s)
{
    wchar *w = (wchar *)*p;
    size_t k = utf8_to_utf16(s, strlen(s), w, 80);
    w[k] = 0;
    *p += (k + 1) * 2;
    return w;
}
static DWORD WINAPI NetApiBufferFree(void *p) { if (p) proc_free(p); return 0; }
static DWORD WINAPI NetUserEnum(const wchar *srv, DWORD level, DWORD filter, u8 **buf, DWORD prefmax, DWORD *read, DWORD *total, DWORD *resume)
{
    (void)srv; (void)filter; (void)prefmax;
    if (!buf || (level != 0 && level != 1)) return 124;        /* ERROR_INVALID_LEVEL */
    se_user_info ui;
    u32 n = 0;
    while (KCALL(se_user, U(SEU_ENUM), U(n), U(&ui)) == 0) n++;
    u8 *b = proc_alloc(n * (sizeof(USER_INFO_1) + 180) + 16);
    if (!b) return ERROR_NOT_ENOUGH_MEMORY;
    u8 *str = b + n * sizeof(USER_INFO_1);
    u32 esz = level ? sizeof(USER_INFO_1) : sizeof(wchar *);
    memset(b, 0, n * sizeof(USER_INFO_1));
    for (u32 i = 0; i < n; i++) {
        if (KCALL(se_user, U(SEU_ENUM), U(i), U(&ui))) { n = i; break; }
        USER_INFO_1 *u = (USER_INFO_1 *)(b + i * esz);
        wchar *nm = wdup_into(&str, ui.name);
        if (!level) { *(wchar **)u = nm; continue; }
        u->name = nm;
        u->priv = ui.flags & SEUF_ADMIN ? 2 : 1;               /* USER_PRIV_ADMIN / USER_PRIV_USER */
        u->flags = 0x201 | (ui.flags & SEUF_DISABLED ? 2 : 0); /* UF_SCRIPT | UF_NORMAL_ACCOUNT */
    }
    *buf = b;
    if (read) *read = n;
    if (total) *total = n;
    if (resume) *resume = 0;
    return 0;
}
static DWORD net_err(u64 e) { return e == 1316 ? 2224 : e == 1317 ? 2221 : (DWORD)e; }   /* NERR_UserExists, NERR_UserNotFound */
static DWORD WINAPI NetUserAdd(const wchar *srv, DWORD level, const u8 *buf, DWORD *parm_err)
{
    (void)srv;
    if (level != 1 || !buf) return 124;
    const USER_INFO_1 *u = (const USER_INFO_1 *)buf;
    char name[64], pw[128];
    w2u(u->name, name, sizeof name); w2u(u->password, pw, sizeof pw);
    if (parm_err) *parm_err = 0;
    DWORD e = net_err(KCALL(se_user, U(SEU_ADD), U(name), U(pw), U((u->priv == 2 ? SEUF_ADMIN : 0) | (u->flags & 2 ? SEUF_DISABLED : 0))));
    memset(pw, 0, sizeof pw);
    return e;
}
static DWORD WINAPI NetUserDel(const wchar *srv, const wchar *name)
{
    (void)srv;
    char a[64];
    w2u(name, a, sizeof a);
    return net_err(KCALL(se_user, U(SEU_DEL), U(a)));
}
static DWORD WINAPI NetUserSetInfo(const wchar *srv, const wchar *name, DWORD level, const u8 *buf, DWORD *parm_err)
{
    (void)srv;
    char a[64], pw[128];
    if (parm_err) *parm_err = 0;
    if (level != 1003 && level != 1) return 124;               /* USER_INFO_1003: the password */
    const wchar *p = level == 1003 ? *(wchar *const *)buf : ((const USER_INFO_1 *)buf)->password;
    w2u(name, a, sizeof a); w2u(p, pw, sizeof pw);
    DWORD e = net_err(KCALL(se_user, U(SEU_SETPW), U(a), U(pw)));
    memset(pw, 0, sizeof pw);
    return e;
}
static DWORD WINAPI NetUserGetInfo(const wchar *srv, const wchar *name, DWORD level, u8 **buf)
{
    (void)srv;
    char a[64];
    se_user_info ui;
    if (level > 1 || !buf) return 124;
    w2u(name, a, sizeof a);
    if (KCALL(se_user, U(SEU_BYNAME), U(a), U(&ui))) return 2221;
    u8 *b = proc_alloc(sizeof(USER_INFO_1) + 180);
    if (!b) return ERROR_NOT_ENOUGH_MEMORY;
    memset(b, 0, sizeof(USER_INFO_1));
    u8 *str = b + sizeof(USER_INFO_1);
    USER_INFO_1 *u = (USER_INFO_1 *)b;
    u->name = wdup_into(&str, ui.name);
    u->priv = ui.flags & SEUF_ADMIN ? 2 : 1;
    u->flags = 0x201 | (ui.flags & SEUF_DISABLED ? 2 : 0);
    *buf = b;
    return 0;
}

#define E(n) { #n, (void *)n }
static const export_t sec_exports[] = {
    E(GetUserNameA), E(GetUserNameW), E(OpenProcessToken), E(OpenThreadToken), E(GetTokenInformation), E(SetTokenInformation),
    E(DuplicateToken), E(DuplicateTokenEx), E(ImpersonateSelf), E(ImpersonateLoggedOnUser), E(RevertToSelf), E(SetThreadToken),
    E(AdjustTokenPrivileges), E(LookupPrivilegeValueA), E(LookupPrivilegeValueW), E(LookupPrivilegeNameA), E(LookupPrivilegeNameW),
    E(PrivilegeCheck), E(LookupAccountSidA), E(LookupAccountSidW), E(LookupAccountNameA), E(LookupAccountNameW),
    E(ConvertSidToStringSidA), E(ConvertSidToStringSidW), E(ConvertStringSidToSidA), E(ConvertStringSidToSidW), E(IsValidSid),
    E(GetLengthSid), E(EqualSid), E(EqualPrefixSid), E(CopySid), E(GetSidLengthRequired), E(InitializeSid), E(GetSidSubAuthority),
    E(GetSidSubAuthorityCount), E(GetSidIdentifierAuthority), E(AllocateAndInitializeSid), E(FreeSid), E(CreateWellKnownSid),
    E(IsWellKnownSid), E(CheckTokenMembership), E(LogonUserA), E(LogonUserW), E(CreateProcessAsUserA), E(CreateProcessAsUserW),
    E(CreateProcessWithLogonW), E(PortalsCreateProcessElevated),
    E(InitializeSecurityDescriptor), E(SetSecurityDescriptorDacl), E(SetSecurityDescriptorSacl), E(SetSecurityDescriptorOwner),
    E(SetSecurityDescriptorGroup), E(SetSecurityDescriptorControl), E(GetSecurityDescriptorDacl), E(GetSecurityDescriptorSacl),
    E(GetSecurityDescriptorOwner), E(GetSecurityDescriptorGroup), E(GetSecurityDescriptorControl), E(GetSecurityDescriptorLength),
    E(IsValidSecurityDescriptor), E(MakeSelfRelativeSD), E(MakeAbsoluteSD), E(InitializeAcl), E(AddAccessAllowedAce),
    E(AddAccessAllowedAceEx), E(AddAccessDeniedAce), E(AddAccessDeniedAceEx), E(AddMandatoryAce), E(IsValidAcl), E(GetAce),
    E(DeleteAce), E(GetAclInformation), E(SetEntriesInAclW), E(SetEntriesInAclA),
    E(ConvertStringSecurityDescriptorToSecurityDescriptorA), E(ConvertStringSecurityDescriptorToSecurityDescriptorW),
    E(ConvertSecurityDescriptorToStringSecurityDescriptorA), E(ConvertSecurityDescriptorToStringSecurityDescriptorW),
    E(MapGenericMask), E(AccessCheck), E(GetFileSecurityA), E(GetFileSecurityW), E(SetFileSecurityA), E(SetFileSecurityW),
    E(GetKernelObjectSecurity), E(SetKernelObjectSecurity), E(RegGetKeySecurity), E(RegSetKeySecurity), E(GetSecurityInfo),
    E(SetSecurityInfo), E(GetNamedSecurityInfoA), E(GetNamedSecurityInfoW), E(SetNamedSecurityInfoA), E(SetNamedSecurityInfoW),
    E(RegisterEventSourceA), E(RegisterEventSourceW), E(DeregisterEventSource), E(ReportEventA), E(ReportEventW),
    E(OpenEventLogA), E(OpenEventLogW), E(CloseEventLog), E(ReadEventLogW), E(GetNumberOfEventLogRecords), E(ClearEventLogW),
    { NULL, NULL }
};
USER_DLL(advsec, "advapi32.dll", sec_exports);
static const export_t ksec_exports[] = {                       /* kernelbase has these too */
    E(GetUserNameW), E(OpenProcessToken), E(OpenThreadToken), E(GetTokenInformation), E(CheckTokenMembership),
    E(AllocateAndInitializeSid), E(FreeSid), E(EqualSid), E(GetLengthSid), E(IsValidSid), E(CopySid), E(CreateWellKnownSid),
    E(AdjustTokenPrivileges), E(InitializeSecurityDescriptor), E(SetSecurityDescriptorDacl), E(GetFileSecurityW), E(SetFileSecurityW),
    E(GetKernelObjectSecurity), E(SetKernelObjectSecurity), E(DuplicateTokenEx), E(ImpersonateLoggedOnUser), E(RevertToSelf),
    { NULL, NULL }
};
USER_DLL(ksec, "kernel32.dll", ksec_exports);
static const export_t shsec_exports[] = { E(IsUserAnAdmin), { NULL, NULL } };
USER_DLL(shsec, "advpack.dll", shsec_exports);
static const export_t netapi_exports[] = {
    E(NetApiBufferFree), E(NetUserEnum), E(NetUserAdd), E(NetUserDel), E(NetUserSetInfo), E(NetUserGetInfo), { NULL, NULL }
};
USER_DLL(netapi32, "netapi32.dll", netapi_exports);
USER_DLL(samcli, "samcli.dll", netapi_exports);
