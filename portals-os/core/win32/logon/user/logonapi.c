/*
 * logonapi.c - the user-mode side of sessions, privileges and window isolation
 * (part of portals.dll):
 *
 *   user32    ChangeWindowMessageFilter(Ex) (UIPI: open a window to a message
 *             from lower integrity levels), SendInput (refused into a higher
 *             level's window), SetWindowsHookEx (ERROR_ACCESS_DENIED across
 *             integrity levels; hooks of the program's own threads:
 *             gui/user/winmore.c; others ERROR_NOT_SUPPORTED), PortalsGetClipboardIntegrity,
 *             PortalsGetWindowIntegrity. LockWorkStation and ExitWindowsEx
 *             are in gui/user/shellapi.c (SE_SYS_SESSION, SeShutdownPrivilege).
 *   advapi32  InitiateSystemShutdown(Ex)W/A, AbortSystemShutdown: need an
 *             enabled SeShutdownPrivilege (src/se.c SE_SYS_PRIV).
 *   kernel32  CreateSymbolicLinkW/A: SeCreateSymbolicLinkPrivilege is asked
 *             for first; the file systems have no symbolic links yet
 *             (ERROR_NOT_SUPPORTED).
 *   ntdll     NtLoadDriver / NtUnloadDriver (SeLoadDriverPrivilege, then
 *             STATUS_NOT_IMPLEMENTED: drivers are built into the kernel),
 *             NtShutdownSystem, NtSetSystemTime.
 *   userenv   LoadUserProfileW/A (the user's hive and folders),
 *             UnloadUserProfile, GetUserProfileDirectoryW/A,
 *             GetProfilesDirectoryW/A, GetDefaultUserProfileDirectoryW,
 *             CreateEnvironmentBlock / DestroyEnvironmentBlock.
 *   wtsapi32  WTSQuerySessionInformationW (user name, session state),
 *             WTSFreeMemory, WTSDisconnectSession (= lock), WTSLogoffSession.
 */
#include "../../gui/user/u.h"
#include "../../../src/se_abi.h"
static void *dll_fn_(const char *dll, const char *name) { const dll_t *d = find_dll(dll); return d ? find_export(d, name) : NULL; }
#define DLLFN(var, dll, name, type) static type var; if (!var) var = (type)dll_fn_(dll, name)

USER_SYSCALL(lg_priv, 0x1B12);
USER_SYSCALL(lg_session, 0x1B14);
USER_SYSCALL(lg_token_query, 0x1B01);
GUI_SYSCALL(NtUipi, 0x1030);
#undef E
#define E(n) { #n, (void *)n }
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL done(u64 e) { if (e) { set_err((u32)e); return FALSE; } return TRUE; }

/* ---- user32: UIPI ---------------------------------------------------------------------------- */
#define MSGFLT_ADD 1
#define MSGFLT_REMOVE 2
typedef struct { DWORD cbSize, ExtStatus; } CHANGEFILTERSTRUCT_;
static BOOL WINAPI ChangeWindowMessageFilter(UINT msg, DWORD flag)
{
    if (flag != MSGFLT_ADD && flag != MSGFLT_REMOVE) { set_err(87); return FALSE; }
    return (BOOL)SYS(NtUipi, UI_PROC_FILTER, msg, flag);
}
static BOOL WINAPI ChangeWindowMessageFilterEx(HWND h, UINT msg, DWORD action, CHANGEFILTERSTRUCT_ *cfs)
{
    if (action > 2) { set_err(87); return FALSE; }                 /* MSGFLT_RESET 0, ALLOW 1, DISALLOW 2 */
    if (!SYS(NtUipi, UI_FILTER, h, msg, action)) { set_err(5); return FALSE; }
    if (cfs && cfs->cbSize >= sizeof *cfs) cfs->ExtStatus = 0;
    return TRUE;
}
static UINT WINAPI SendInput(UINT n, void *inputs, int cb)
{
    if (!n || !inputs || cb != ON64(40, 28)) { set_err(87); return 0; }
#ifdef __i386__
    UINT r = gui_send_input(inputs, n);
#else
    UINT r = (UINT)SYS(NtUipi, UI_SENDINPUT, inputs, n, cb);
#endif
    if (!r) set_err(5);                                            /* the foreground window is of a higher integrity level */
    return r;
}
static void WINAPI keybd_event(BYTE vk, BYTE scan, DWORD flags, ULONG_PTR extra)
{
    struct { u32 type; PAD64(pad) u16 vk, scan; u32 flags, time; uptr extra; u64 pad2; } in = { .type = 1, .vk = vk, .scan = scan, .flags = flags, .extra = extra };
    SendInput(1, &in, sizeof in);
}
void *hook_install(int type, void *fn, u32 tid);
BOOL hook_remove(void *id);
LRESULT hook_call_next(int code, WPARAM wp, LPARAM lp);
static void *WINAPI SetWindowsHookExW(int id, void *proc, void *mod, DWORD tid)
{
    (void)mod;
    if (!SYS(NtUipi, UI_HOOK, tid)) { set_err(5); return NULL; }   /* into another integrity level: refused */
    return hook_install(id, proc, tid);                            /* gui/user/winmore.c: hooks of this program's threads */
}
static BOOL WINAPI UnhookWindowsHookEx(void *h) { return hook_remove(h); }
static LRESULT WINAPI CallNextHookEx(void *h, int code, WPARAM wp, LPARAM lp) { (void)h; return hook_call_next(code, wp, lp); }
static DWORD WINAPI PortalsGetClipboardIntegrity(void) { return (DWORD)SYS(NtUipi, UI_CLIP_IL); }
static DWORD WINAPI PortalsGetWindowIntegrity(HWND h) { return (DWORD)SYS(NtUipi, UI_WINDOW_IL, h); }
static const export_t user32x_exports[] = {
    E(ChangeWindowMessageFilter), E(ChangeWindowMessageFilterEx), E(SendInput), E(keybd_event),
    { "SetWindowsHookExA", (void *)SetWindowsHookExW }, E(SetWindowsHookExW), E(UnhookWindowsHookEx), E(CallNextHookEx),
    E(PortalsGetClipboardIntegrity), E(PortalsGetWindowIntegrity),
    { NULL, NULL }
};
USER_DLL(user32_logon, "user32.dll", user32x_exports);

/* ---- advapi32: shutting the machine down --------------------------------------------------------- */
static BOOL WINAPI InitiateSystemShutdownExW(const wchar *machine, const wchar *msg, DWORD timeout, BOOL force, BOOL reboot, DWORD reason)
{
    (void)msg; (void)timeout; (void)force; (void)reason;
    if (machine && machine[0]) { set_err(53); return FALSE; }      /* ERROR_BAD_NETPATH: this machine only */
    return done(KCALL(lg_priv, SEP_SHUTDOWN, reboot ? 1 : 0));
}
static BOOL WINAPI InitiateSystemShutdownW(const wchar *machine, const wchar *msg, DWORD timeout, BOOL force, BOOL reboot)
{
    return InitiateSystemShutdownExW(machine, msg, timeout, force, reboot, 0);
}
static BOOL WINAPI InitiateSystemShutdownExA(const char *machine, const char *msg, DWORD timeout, BOOL force, BOOL reboot, DWORD reason)
{
    (void)msg;
    if (machine && machine[0]) { set_err(53); return FALSE; }
    return InitiateSystemShutdownExW(NULL, NULL, timeout, force, reboot, reason);
}
static BOOL WINAPI InitiateSystemShutdownA(const char *machine, const char *msg, DWORD timeout, BOOL force, BOOL reboot)
{
    return InitiateSystemShutdownExA(machine, msg, timeout, force, reboot, 0);
}
static BOOL WINAPI AbortSystemShutdownW(const wchar *machine)
{
    (void)machine;
    if (KCALL(lg_priv, SEP_CHECK, 19)) { set_err(1314); return FALSE; }
    set_err(1116);                                                 /* ERROR_NO_SHUTDOWN_IN_PROGRESS */
    return FALSE;
}
static const export_t advapi32x_exports[] = {
    E(InitiateSystemShutdownW), E(InitiateSystemShutdownA), E(InitiateSystemShutdownExW), E(InitiateSystemShutdownExA),
    E(AbortSystemShutdownW), { "AbortSystemShutdownA", (void *)AbortSystemShutdownW },
    { NULL, NULL }
};
USER_DLL(advapi32_logon, "advapi32.dll", advapi32x_exports);

/* ---- kernel32 / ntdll --------------------------------------------------------------------------- */
static BOOL WINAPI CreateSymbolicLinkW(const wchar *link, const wchar *target, DWORD flags)
{
    (void)link; (void)target;
    if (!(flags & 2) && KCALL(lg_priv, SEP_CHECK, 35)) { set_err(1314); return FALSE; }   /* SeCreateSymbolicLinkPrivilege (2 = ALLOW_UNPRIVILEGED_CREATE is not honoured) */
    if ((flags & 2) && KCALL(lg_priv, SEP_CHECK, 35)) { set_err(1314); return FALSE; }
    set_err(50);                                                   /* no symbolic links in our file systems yet */
    return FALSE;
}
static BOOL WINAPI CreateSymbolicLinkA(const char *link, const char *target, DWORD flags) { (void)link; (void)target; return CreateSymbolicLinkW(NULL, NULL, flags); }
static const export_t kernel32x_exports[] = { E(CreateSymbolicLinkW), E(CreateSymbolicLinkA), { NULL, NULL } };
USER_DLL(kernel32_logon, "kernel32.dll", kernel32x_exports);

static u32 nt_of(u64 e) { return e == 0 ? 0 : e == 1314 ? 0xC0000061u : e == 120 ? 0xC0000002u : e == 87 ? 0xC000000Du : 0xC0000022u; }
static u32 WINAPI NtLoadDriver(const void *service) { (void)service; return nt_of(KCALL(lg_priv, SEP_LOAD_DRIVER)); }
static u32 WINAPI NtUnloadDriver(const void *service) { (void)service; return nt_of(KCALL(lg_priv, SEP_LOAD_DRIVER)); }
static u32 WINAPI NtShutdownSystem(int action) { return nt_of(KCALL(lg_priv, SEP_SHUTDOWN, action == 1 ? 1 : 0)); }   /* ShutdownReboot = 1 */
static u32 WINAPI NtSetSystemTime(const s64 *t, s64 *prev) { (void)prev; if (!t) return 0xC000000Du; return nt_of(KCALL(lg_priv, SEP_SET_TIME, KA(*t))); }
static const export_t ntdllx_exports[] = {
    E(NtLoadDriver), E(NtUnloadDriver), E(NtShutdownSystem), E(NtSetSystemTime),
    { "ZwLoadDriver", (void *)NtLoadDriver }, { "ZwUnloadDriver", (void *)NtUnloadDriver }, { "ZwShutdownSystem", (void *)NtShutdownSystem },
    { "ZwSetSystemTime", (void *)NtSetSystemTime },
    { NULL, NULL }
};
USER_DLL(ntdll_logon, "ntdll.dll", ntdllx_exports);

/* ---- userenv.dll ----------------------------------------------------------------------------- */
typedef struct { DWORD dwSize, dwFlags; wchar *lpUserName, *lpProfilePath, *lpDefaultPath, *lpServerName, *lpPolicyPath; HANDLE hProfile; } PROFILEINFOW_;
static int wput(wchar *out, DWORD *size, const char *s)                /* a path into a caller buffer: TRUE / ERROR_INSUFFICIENT_BUFFER */
{
    DWORD n = (DWORD)strlen(s) + 1;
    if (!size) { set_err(87); return 0; }
    if (!out || *size < n) { *size = n; set_err(122); return 0; }
    for (DWORD i = 0; i < n; i++) out[i] = (wchar)(u8)s[i];
    *size = n;
    return 1;
}
#ifdef __i386__
USER_SYSCALL(se_user, 0x1B0C);
#else
u64 se_user();                                                  /* security.c: SE_SYS_USER */
#endif
static int token_name(HANDLE tok, char *name, int max)                 /* the account name of a token (through its SID) */
{
    u8 buf[128];
    u32 need = 0;
    se_user_info ui;
    if (KCALL(lg_token_query, KA(tok), 1, KA(buf), sizeof buf, KA(&need))) return 0;
    if (KCALL(se_user, SEU_BYSID, *(void **)buf, KA(&ui), 0)) return 0;
    strncpy(name, ui.name, (size_t)max - 1); name[max - 1] = 0;
    return 1;
}
static BOOL WINAPI GetUserProfileDirectoryW(HANDLE tok, wchar *dir, DWORD *size)
{
    char name[64], path[160];
    if (!token_name(tok, name, sizeof name)) { set_err(6); return FALSE; }
    fmt_snprintf(path, sizeof path, "C:\\Users\\%s", name);
    return wput(dir, size, path);
}
static BOOL WINAPI GetProfilesDirectoryW(wchar *dir, DWORD *size) { return wput(dir, size, "C:\\Users"); }
static BOOL WINAPI GetDefaultUserProfileDirectoryW(wchar *dir, DWORD *size) { return wput(dir, size, "C:\\Users\\Default"); }
static BOOL WINAPI GetAllUsersProfileDirectoryW(wchar *dir, DWORD *size) { return wput(dir, size, "C:\\ProgramData"); }
static BOOL WINAPI LoadUserProfileW(HANDLE tok, PROFILEINFOW_ *pi)
{
    char dir[260];
    if (!pi || pi->dwSize < sizeof *pi) { set_err(87); return FALSE; }
    u64 e = KCALL(lg_session, SES_LOAD_PROFILE, KA(tok), KA(dir));
    if (e) { set_err((u32)e); return FALSE; }
    pi->hProfile = (HANDLE)(ULONG_PTR)1;                               /* the hive stays mounted as HKEY_USERS\<SID> */
    return TRUE;
}
static BOOL WINAPI UnloadUserProfile(HANDLE tok, HANDLE profile) { (void)tok; (void)profile; return TRUE; }
typedef wchar *(WINAPI *getenvs_fn)(void);
typedef BOOL (WINAPI *freeenvs_fn)(wchar *);
static BOOL WINAPI CreateEnvironmentBlock(void **env, HANDLE tok, BOOL inherit)
{
    /* the caller's block with the user's own variables replaced (USERPROFILE, APPDATA ...) */
    static const char *const mine[] = { "USERNAME", "USERPROFILE", "HOMEPATH", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP" };
    char name[64], val[7][200];
    (void)inherit;
    if (!env) { set_err(87); return FALSE; }
    int have = tok && token_name(tok, name, sizeof name);
    DLLFN(ge, "kernel32.dll", "GetEnvironmentStringsW", getenvs_fn);
    DLLFN(fe, "kernel32.dll", "FreeEnvironmentStringsW", freeenvs_fn);
    wchar *cur = ge ? ge() : NULL;
    size_t n = 0;
    if (cur) while (cur[n] || cur[n + 1]) n++;
    wchar *out = proc_alloc((n + 2 + 7 * 220) * 2);
    if (!out) { if (cur && fe) fe(cur); set_err(8); return FALSE; }
    size_t o = 0;
    if (have) {
        fmt_snprintf(val[0], 200, "%s", name); fmt_snprintf(val[1], 200, "C:\\Users\\%s", name); fmt_snprintf(val[2], 200, "\\Users\\%s", name);
        fmt_snprintf(val[3], 200, "C:\\Users\\%s\\AppData\\Roaming", name); fmt_snprintf(val[4], 200, "C:\\Users\\%s\\AppData\\Local", name);
        fmt_snprintf(val[5], 200, "C:\\Users\\%s\\AppData\\Local\\Temp", name); strcpy(val[6], val[5]);
    }
    for (const wchar *v = cur; v && *v; v += wlen(v) + 1) {
        int skip = 0;
        for (int k = 0; have && k < 7 && !skip; k++) {
            size_t l = strlen(mine[k]), i = 0;
            while (i < l && (v[i] | 0x20) == (wchar)(mine[k][i] | 0x20)) i++;
            if (i == l && v[l] == '=') skip = 1;
        }
        if (skip) continue;
        size_t l = (size_t)wlen(v) + 1;
        memcpy(out + o, v, l * 2); o += l;
    }
    for (int k = 0; have && k < 7; k++) {
        for (const char *c = mine[k]; *c; c++) out[o++] = (wchar)*c;
        out[o++] = '=';
        for (const char *c = val[k]; *c; c++) out[o++] = (wchar)(u8)*c;
        out[o++] = 0;
    }
    out[o++] = 0; out[o] = 0;
    if (cur && fe) fe(cur);
    *env = out;
    return TRUE;
}
static BOOL WINAPI DestroyEnvironmentBlock(void *env) { if (env) proc_free(env); return TRUE; }
static const export_t userenv_exports[] = {
    E(LoadUserProfileW), { "LoadUserProfileA", (void *)LoadUserProfileW }, E(UnloadUserProfile), E(GetUserProfileDirectoryW),
    E(GetProfilesDirectoryW), E(GetDefaultUserProfileDirectoryW), E(GetAllUsersProfileDirectoryW),
    E(CreateEnvironmentBlock), E(DestroyEnvironmentBlock),
    { NULL, NULL }
};
USER_DLL(userenv, "userenv.dll", userenv_exports);

/* ---- wtsapi32.dll: the one interactive session ------------------------------------------------- */
static BOOL WINAPI WTSQuerySessionInformationW(HANDLE server, DWORD session, int cls, wchar **buf, DWORD *bytes)
{
    (void)server; (void)session;
    se_session_info si;
    u64 e = KCALL(lg_session, SES_INFO, KA(&si));
    if (!buf || !bytes) { set_err(87); return FALSE; }
    const char *s = NULL;
    if (cls == 5) s = e ? "" : si.name;                                /* WTSUserName */
    else if (cls == 7) s = "PORTALS";                                  /* WTSDomainName */
    else if (cls == 6) s = "Console";                                  /* WTSWinStationName */
    if (s) {
        size_t n = strlen(s) + 1;
        wchar *w = proc_alloc(n * 2);
        if (!w) { set_err(8); return FALSE; }
        for (size_t i = 0; i < n; i++) w[i] = (wchar)(u8)s[i];
        *buf = w; *bytes = (DWORD)(n * 2);
        return TRUE;
    }
    if (cls == 8) {                                                    /* WTSConnectState: 0 active, 4 disconnected (nobody / locked) */
        u32 *v = proc_alloc(4);
        if (!v) { set_err(8); return FALSE; }
        *v = e ? 4 : 0;
        *buf = (wchar *)v; *bytes = 4;
        return TRUE;
    }
    if (cls == 4) { u32 *v = proc_alloc(4); if (!v) { set_err(8); return FALSE; } *v = 1; *buf = (wchar *)v; *bytes = 4; return TRUE; }   /* WTSSessionId */
    set_err(87);
    return FALSE;
}
static void WINAPI WTSFreeMemory(void *p) { if (p) proc_free(p); }
static BOOL WINAPI WTSDisconnectSession(HANDLE server, DWORD session, BOOL wait) { (void)server; (void)session; (void)wait; return done(KCALL(lg_session, SES_LOCK)); }
static BOOL WINAPI WTSLogoffSession(HANDLE server, DWORD session, BOOL wait) { (void)server; (void)session; (void)wait; return done(KCALL(lg_session, SES_LOGOFF)); }
static BOOL WINAPI WTSRegisterSessionNotification(HWND h, DWORD flags) { (void)h; (void)flags; return TRUE; }
static BOOL WINAPI WTSUnRegisterSessionNotification(HWND h) { (void)h; return TRUE; }
static const export_t wtsapi32_exports[] = {
    E(WTSQuerySessionInformationW), E(WTSFreeMemory), E(WTSDisconnectSession), E(WTSLogoffSession),
    E(WTSRegisterSessionNotification), E(WTSUnRegisterSessionNotification),
    { NULL, NULL }
};
USER_DLL(wtsapi32, "wtsapi32.dll", wtsapi32_exports);
