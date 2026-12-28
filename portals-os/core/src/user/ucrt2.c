/*
 * ucrt2.c - more of the C runtime: starting programs (_spawn, _exec, system,
 * _popen), file times and modes, the console's single keys (_getch), wide
 * input, locale tables, temporary names. The rest: ucrt.c, crtfile.c, msvcrt.c.
 */
#define CRT_SOURCE
#include "user.h"
#include "files.h"
#include "crtfile.h"
#include "kio.h"

typedef int BOOL;
typedef khandle HANDLE;
#define ENOENT 2
#define EACCES 13
#define EEXIST 17
#define EINVAL 22
#define ERANGE 34
#define ENOMEM 12
#define ECHILD 10
static void set_errno(int e) { TEB_ERRNO(teb()) = e; }
static void *crt(const char *n) { return find_export(find_dll("ucrtbase.dll"), n); }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
static char *u8dup(const wchar *w)
{
    if (!w) return NULL;
    size_t n = wcslen(w), k = utf16_to_utf8(w, n, NULL, 0);
    char *s = proc_alloc(k + 1);
    if (s) { utf16_to_utf8(w, n, s, k + 1); s[k] = 0; }
    return s;
}
static wchar *u16dup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s), k = utf8_to_utf16(s, n, NULL, 0);
    wchar *w = proc_alloc((k + 1) * 2);
    if (w) { utf8_to_utf16(s, n, w, k); w[k] = 0; }
    return w;
}
static int win_errno(void)
{
    u32 e = TEB_LAST_ERROR(teb());
    set_errno(e == 2 || e == 3 || e == 126 ? ENOENT : e == 5 || e == 32 ? EACCES : e == 8 || e == 1455 ? ENOMEM : e == 80 || e == 183 ? EEXIST : e == 193 ? 8 : EINVAL);
    return -1;
}

/* ==== programs =============================================================== */
BOOL proc_spawn(const char *app, char *cmd, const char *env, u64 *process);      /* proc.c */
static s64 wait_exit(u64 h) { u32 c = 0; kio_wait(1, &h, 0, 0xFFFFFFFF, 0, 0); sys_exit_code(h, &c); sys_close(h); return (s32)c; }
/* like Windows' CRT: the arguments are joined with spaces, as they are */
static char *join(const char *const *argv)
{
    size_t n = 1;
    for (int i = 0; argv[i]; i++) n += strlen(argv[i]) + 1;
    char *s = proc_alloc(n), *p = s;
    if (!s) return NULL;
    for (int i = 0; argv[i]; i++) { size_t l = strlen(argv[i]); if (i) *p++ = ' '; memcpy(p, argv[i], l); p += l; }
    *p = 0;
    return s;
}
static char *env_block(const char *const *envp)
{
    size_t n = 2;
    if (!envp) return NULL;
    for (int i = 0; envp[i]; i++) n += strlen(envp[i]) + 1;
    char *s = proc_alloc(n), *p = s;
    if (!s) return NULL;
    for (int i = 0; envp[i]; i++) { size_t l = strlen(envp[i]) + 1; memcpy(p, envp[i], l); p += l; }
    *p++ = 0; *p = 0;
    return s;
}
static int exists(const char *p) { f_info i; return !f_stat(p, &i) && !(i.attr & 0x10); }
/* name, with the usual extensions, here or (path = 1) along PATH */
static int find_prog(const char *name, int path, char *out, size_t max)
{
    static const char *const ext[] = { "", ".com", ".exe", ".bat", ".cmd" };
    const char *base = name;
    for (const char *p = name; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
    int has_ext = strrchr(base, '.') != NULL;
    const char *dirs = base == name && path ? ((char *(WINAPI *)(const char *))crt("getenv"))("PATH") : NULL;
    const char *d = NULL;
    for (;;) {
        for (int i = has_ext ? 0 : 1; i < 5; i++) {
            if (d) { size_t l = 0; while (d[l] && d[l] != ';') l++; fmt_snprintf(out, max, "%.*s%s%s%s", (int)l, d, l && d[l - 1] != '\\' ? "\\" : "", name, ext[i]); }
            else fmt_snprintf(out, max, "%s%s", name, ext[i]);
            if (exists(out)) return 1;
        }
        if (!d) d = dirs; else { while (*d && *d != ';') d++; if (*d) d++; }
        if (!d || !*d) return 0;
    }
}
static s64 do_spawn(int mode, const char *name, const char *const *argv, const char *const *envp, int path)
{
    char prog[600];
    if (!name || !argv || !argv[0] || mode < 0 || mode > 4) { set_errno(EINVAL); return -1; }
    if (!find_prog(name, path, prog, sizeof prog)) { set_errno(ENOENT); return -1; }
    char *cmd = join(argv), *env = env_block(envp);
    size_t l = strlen(prog);
    if (cmd && l > 4 && (!stricmp_(prog + l - 4, ".bat") || !stricmp_(prog + l - 4, ".cmd"))) {      /* a script: the command interpreter runs it */
        size_t n = strlen(cmd) + l + 32;
        char *c2 = proc_alloc(n);
        const char *a = strchr(cmd, ' ');
        if (c2) fmt_snprintf(c2, n, "cmd.exe /c %s%s", prog, a ? a : "");
        proc_free(cmd);
        cmd = c2;
        find_prog("cmd.exe", 1, prog, sizeof prog);
    }
    u64 h = 0;
    crtf_flushall();
    BOOL ok = cmd && proc_spawn(prog, cmd, env, &h);
    proc_free(cmd); proc_free(env);
    if (!ok) return win_errno();
    if (mode == 2) { proc_exit((int)wait_exit(h)); }                 /* _P_OVERLAY: this process ends; its waiters see the new one's result */
    if (mode == 0) return wait_exit(h);                              /* _P_WAIT */
    if (mode == 4) { sys_close(h); return 0; }                       /* _P_DETACH */
    return (s64)h;
}
static const char **narrow_v(const wchar *const *w)
{
    if (!w) return NULL;
    int n = 0;
    while (w[n]) n++;
    const char **v = proc_alloc((size_t)(n + 1) * sizeof *v);
    if (!v) return NULL;
    for (int i = 0; i < n; i++) v[i] = u8dup(w[i]);
    v[n] = NULL;
    return v;
}
static void free_v(const char **v) { if (v) { for (int i = 0; v[i]; i++) proc_free((void *)v[i]); proc_free(v); } }
static s64 do_wspawn(int mode, const wchar *name, const wchar *const *argv, const wchar *const *envp, int path)
{
    char *n = u8dup(name);
    const char **a = narrow_v(argv), **e = narrow_v(envp);
    s64 r = do_spawn(mode, n, a, e, path);
    free_v(a); free_v(e); proc_free(n);
    return r;
}
static sptr WINAPI crt__spawnv(int m, const char *n, const char *const *a) { return do_spawn(m, n, a, NULL, 0); }
static sptr WINAPI crt__spawnve(int m, const char *n, const char *const *a, const char *const *e) { return do_spawn(m, n, a, e, 0); }
static sptr WINAPI crt__spawnvp(int m, const char *n, const char *const *a) { return do_spawn(m, n, a, NULL, 1); }
static sptr WINAPI crt__spawnvpe(int m, const char *n, const char *const *a, const char *const *e) { return do_spawn(m, n, a, e, 1); }
static sptr WINAPI crt__execv(const char *n, const char *const *a) { return do_spawn(2, n, a, NULL, 0); }
static sptr WINAPI crt__execve(const char *n, const char *const *a, const char *const *e) { return do_spawn(2, n, a, e, 0); }
static sptr WINAPI crt__execvp(const char *n, const char *const *a) { return do_spawn(2, n, a, NULL, 1); }
static sptr WINAPI crt__execvpe(const char *n, const char *const *a, const char *const *e) { return do_spawn(2, n, a, e, 1); }
static sptr WINAPI crt__wspawnv(int m, const wchar *n, const wchar *const *a) { return do_wspawn(m, n, a, NULL, 0); }
static sptr WINAPI crt__wspawnve(int m, const wchar *n, const wchar *const *a, const wchar *const *e) { return do_wspawn(m, n, a, e, 0); }
static sptr WINAPI crt__wspawnvp(int m, const wchar *n, const wchar *const *a) { return do_wspawn(m, n, a, NULL, 1); }
static sptr WINAPI crt__wspawnvpe(int m, const wchar *n, const wchar *const *a, const wchar *const *e) { return do_wspawn(m, n, a, e, 1); }
static sptr WINAPI crt__wexecv(const wchar *n, const wchar *const *a) { return do_wspawn(2, n, a, NULL, 0); }
static sptr WINAPI crt__wexecve(const wchar *n, const wchar *const *a, const wchar *const *e) { return do_wspawn(2, n, a, e, 0); }
static sptr WINAPI crt__wexecvp(const wchar *n, const wchar *const *a) { return do_wspawn(2, n, a, NULL, 1); }
static sptr WINAPI crt__wexecvpe(const wchar *n, const wchar *const *a, const wchar *const *e) { return do_wspawn(2, n, a, e, 1); }
/* the list forms: arguments up to NULL (e: then the environment) */
#define LIST(first) const char *v[128]; int n = 0; va_list ap; v[n++] = first; va_start(ap, first); while (n < 127 && v[n - 1]) v[n++] = va_arg(ap, const char *); v[n - (v[n - 1] ? 0 : 1)] = NULL
static sptr crt__spawnl(int m, const char *p, const char *a, ...) { LIST(a); va_end(ap); return do_spawn(m, p, v, NULL, 0); }
static sptr crt__spawnlp(int m, const char *p, const char *a, ...) { LIST(a); va_end(ap); return do_spawn(m, p, v, NULL, 1); }
static sptr crt__spawnle(int m, const char *p, const char *a, ...) { LIST(a); const char *const *e = va_arg(ap, const char *const *); va_end(ap); return do_spawn(m, p, v, e, 0); }
static sptr crt__execl(const char *p, const char *a, ...) { LIST(a); va_end(ap); return do_spawn(2, p, v, NULL, 0); }
static sptr crt__execlp(const char *p, const char *a, ...) { LIST(a); va_end(ap); return do_spawn(2, p, v, NULL, 1); }
static sptr crt__execle(const char *p, const char *a, ...) { LIST(a); const char *const *e = va_arg(ap, const char *const *); va_end(ap); return do_spawn(2, p, v, e, 0); }
static sptr WINAPI crt__cwait(int *st, sptr h, int act)
{
    (void)act;
    if (!h || h == -1) { set_errno(ECHILD); return -1; }
    s64 c = wait_exit((u64)h);
    if (st) *st = (int)c;
    return h;
}
static const char *comspec(void) { const char *c = ((char *(WINAPI *)(const char *))crt("getenv"))("COMSPEC"); return c && *c ? c : "cmd.exe"; }
static char *shell_line(const char *cmd)
{
    const char *cs = comspec();
    size_t n = strlen(cs) + strlen(cmd) + 8;
    char *s = proc_alloc(n);
    if (s) fmt_snprintf(s, n, "%s /c %s", cs, cmd);
    return s;
}
static int WINAPI crt_system(const char *cmd)
{
    char prog[600];
    if (!cmd) return find_prog(comspec(), 1, prog, sizeof prog);
    if (!find_prog(comspec(), 1, prog, sizeof prog)) { set_errno(ENOENT); return -1; }
    char *l = shell_line(cmd);
    u64 h;
    crtf_flushall();
    BOOL ok = l && proc_spawn(prog, l, NULL, &h);
    proc_free(l);
    return ok ? (int)wait_exit(h) : win_errno();
}
static int WINAPI crt__wsystem(const wchar *cmd) { char *c = u8dup(cmd); int r = crt_system(c); proc_free(c); return r; }

int WINAPI crtf__pipe(int *out, unsigned size, int mode);
int WINAPI crtf__dup(int fd);
int WINAPI crtf__dup2(int a, int b);
void *WINAPI crtf__fdopen(int fd, const char *mode);
static struct { void *f; u64 proc; } popens[32];
static ulock_t popen_lock;
static void *WINAPI crt__popen(const char *cmd, const char *mode)
{
    int p[2], rd;
    char prog[600];
    if (!cmd || !mode || (mode[0] != 'r' && mode[0] != 'w')) { set_errno(EINVAL); return NULL; }
    rd = mode[0] == 'r';
    if (!find_prog(comspec(), 1, prog, sizeof prog)) { set_errno(ENOENT); return NULL; }
    if (crtf__pipe(p, 4096, 0x8000 | 0x80)) return NULL;       /* _O_BINARY | _O_NOINHERIT */
    void *f = NULL;
    ulock(&popen_lock);                                        /* the standard descriptor is ours for a moment */
    crtf_flushall();
    int target = rd ? 1 : 0, saved = crtf__dup(target);
    crtf__dup2(p[rd ? 1 : 0], target);
    crtf__close(p[rd ? 1 : 0]);
    char *l = shell_line(cmd);
    u64 h = 0;
    BOOL ok = l && proc_spawn(prog, l, NULL, &h);
    u32 e = TEB_LAST_ERROR(teb());
    proc_free(l);
    if (saved >= 0) { crtf__dup2(saved, target); crtf__close(saved); } else crtf__close(target);
    int keep = p[rd ? 0 : 1], slot = -1;
    for (int i = 0; i < 32 && slot < 0; i++) if (!popens[i].f) slot = i;
    if (ok && slot >= 0) {
        char m[4] = { mode[0], strchr(mode, 'b') ? 'b' : 't', 0 };
        f = crtf__fdopen(keep, m);
        if (f) { popens[slot].f = f; popens[slot].proc = h; }
    }
    uunlock(&popen_lock);
    if (!f) { crtf__close(keep); if (h) sys_close(h); TEB_LAST_ERROR(teb()) = e; win_errno(); }
    return f;
}
static void *WINAPI crt__wpopen(const wchar *cmd, const wchar *mode) { char *c = u8dup(cmd), *m = u8dup(mode); void *f = crt__popen(c, m); proc_free(c); proc_free(m); return f; }
static int WINAPI crt__pclose(void *f)
{
    u64 h = 0;
    ulock(&popen_lock);
    for (int i = 0; i < 32; i++) if (f && popens[i].f == f) { h = popens[i].proc; popens[i].f = NULL; break; }
    uunlock(&popen_lock);
    if (!h) { set_errno(EINVAL); return -1; }
    crtf_fclose(f);
    return (int)wait_exit(h);
}

/* ==== files ================================================================== */
int k32f_SetFileAttributesA(const char *p, u32 a) STDCALL;
static int WINAPI crt__umask(int m) { static int cur_mask; int o = cur_mask; cur_mask = m & 0x180; return o; }
static int WINAPI crt__umask_s(int m, int *o) { int v = crt__umask(m); if (!o) return EINVAL; *o = v; return 0; }
static int WINAPI crt__chmod(const char *p, int mode)
{
    f_info i;
    if (!p) { set_errno(EINVAL); return -1; }
    u32 e = f_stat(p, &i);
    if (e) { TEB_LAST_ERROR(teb()) = e; return win_errno(); }
    u32 a = mode & 0x80 ? i.attr & ~1u : i.attr | 1u;          /* _S_IWRITE */
    return k32f_SetFileAttributesA(p, a ? a : 0x80) ? 0 : win_errno();
}
static int WINAPI crt__wchmod(const wchar *w, int mode) { char *p = u8dup(w); int r = crt__chmod(p, mode); proc_free(p); return r; }
static int set_times(HANDLE h, const s64 *t)
{
    u64 ft[2];
    s64 now = (s64)((filetime_now() - 116444736000000000ull) / 10000000ull);
    for (int i = 0; i < 2; i++) ft[i] = (u64)(t ? t[i] : now) * 10000000ull + 116444736000000000ull;
    return k32f_SetFileTime(h, NULL, &ft[0], &ft[1]) ? 0 : win_errno();
}
static int WINAPI crt__futime64(int fd, const s64 *t) { HANDLE h = crtf_get_osfhandle(fd); return h == (HANDLE)~0ull ? -1 : set_times(h, t); }
static int WINAPI crt__futime32(int fd, const s32 *t) { s64 v[2]; if (t) { v[0] = t[0]; v[1] = t[1]; } return crt__futime64(fd, t ? v : NULL); }
static int WINAPI crt__utime64(const char *p, const s64 *t)
{
    HANDLE h = k32f_CreateFileA(p, 0x100, 7, NULL, 3, 0x02000000, NULL);     /* FILE_WRITE_ATTRIBUTES */
    if (h == F_INVALID_HANDLE) return win_errno();
    int r = set_times(h, t);
    sys_close(KA(h));
    return r;
}
static int WINAPI crt__utime32(const char *p, const s32 *t) { s64 v[2]; if (t) { v[0] = t[0]; v[1] = t[1]; } return crt__utime64(p, t ? v : NULL); }
static int WINAPI crt__wutime64(const wchar *w, const s64 *t) { char *p = u8dup(w); int r = crt__utime64(p, t); proc_free(p); return r; }
static int __attribute__((unused)) WINAPI crt__wutime32(const wchar *w, const s32 *t) { s64 v[2]; if (t) { v[0] = t[0]; v[1] = t[1]; } return crt__wutime64(w, t ? v : NULL); }
static int WINAPI crt__locking(int fd, int mode, long n)
{
    HANDLE h = crtf_get_osfhandle(fd);
    s64 at = 0;
    if (h == (HANDLE)~0ull) return -1;
    if (n < 0 || mode < 0 || mode > 4) { set_errno(EINVAL); return -1; }
    k32f_SetFilePointerEx(h, 0, &at, 1);
    typedef BOOL (STDCALL *lk_fn)(HANDLE, u32, u32, u32, u32);
    lk_fn f = (lk_fn)k32(mode == 0 ? "UnlockFile" : "LockFile");
    for (int i = 0; ; i++) {
        if (f(h, (u32)at, (u32)(at >> 32), (u32)n, 0)) return 0;
        if (mode == 0 || mode == 2 || mode == 4 || i >= 9) { set_errno(mode == 1 || mode == 3 ? 36 : EACCES); return -1; }
        sys_sleep(1000);                                       /* _LK_LOCK: ten tries, a second apart */
    }
}
static wchar *WINAPI crt__wgetcwd(wchar *b, int n)
{
    char t[1024];
    u32 l = k32f_GetCurrentDirectoryA(sizeof t, t);
    if (!l || l >= sizeof t) { win_errno(); return NULL; }
    int k = (int)utf8_to_utf16(t, l, NULL, 0) + 1;
    if (!b) { if (n < k) n = k; b = proc_alloc((size_t)n * 2); if (!b) { set_errno(ENOMEM); return NULL; } }
    else if (k > n) { set_errno(ERANGE); return NULL; }
    utf8_to_utf16(t, l, b, (size_t)k - 1);
    b[k - 1] = 0;
    return b;
}
static wchar *WINAPI crt__wfullpath(wchar *out, const wchar *rel, size_t n)
{
    typedef u32 (STDCALL *fp_fn)(const wchar *, u32, wchar *, wchar **);
    wchar t[1024];
    u32 l = rel && *rel ? ((fp_fn)k32("GetFullPathNameW"))(rel, 1024, t, NULL) : 0;
    if (!rel || !*rel) return crt__wgetcwd(out, (int)n);
    if (!l || l >= 1024) { set_errno(ENOENT); return NULL; }
    if (!out) { out = proc_alloc((l + 1) * 2); if (!out) return NULL; }
    else if (l >= n) { set_errno(ERANGE); return NULL; }
    memcpy(out, t, (l + 1) * 2);
    return out;
}
static int WINAPI crt__wstat64i32(const wchar *w, void *o) { char *p = u8dup(w); int r = ((int (WINAPI *)(const char *, void *))crt("_stat64i32"))(p, o); proc_free(p); return r; }
static int WINAPI crt__wstat32(const wchar *w, void *o) { char *p = u8dup(w); int r = ((int (WINAPI *)(const char *, void *))crt("_stat32"))(p, o); proc_free(p); return r; }
/* _wfindfirst*: the narrow ones with the name converted; variants 64i32 and 64 */
static void widen_fd(const u8 *a, u8 *o, int name_at) { memcpy(o, a, (size_t)name_at); wchar *w = (wchar *)(o + name_at); const char *s = (const char *)a + name_at; w[utf8_to_utf16(s, strlen(s), w, 259)] = 0; }
static sptr wfind(const wchar *w, void *o, const char *fn, int at)
{
    u8 b[320];
    char *p = u8dup(w);
    sptr h = ((sptr (WINAPI *)(const char *, void *))crt(fn))(p, b);
    proc_free(p);
    if (h != -1) widen_fd(b, o, at);
    return h;
}
static int wfindn(sptr h, void *o, const char *fn, int at) { u8 b[320]; int r = ((int (WINAPI *)(sptr, void *))crt(fn))(h, b); if (!r) widen_fd(b, o, at); return r; }
static sptr WINAPI crt__wfindfirst64(const wchar *w, void *o) { return wfind(w, o, "_findfirst64", 40); }
static sptr WINAPI crt__wfindfirst64i32(const wchar *w, void *o) { return wfind(w, o, "_findfirst64i32", 36); }
static int WINAPI crt__wfindnext64(sptr h, void *o) { return wfindn(h, o, "_findnext64", 40); }
static int WINAPI crt__wfindnext64i32(sptr h, void *o) { return wfindn(h, o, "_findnext64i32", 36); }
static sptr WINAPI crt__wfindfirst32(const wchar *w, void *o) { return wfind(w, o, "_findfirst32", 20); }
static sptr WINAPI crt__wfindfirst32i64(const wchar *w, void *o) { return wfind(w, o, "_findfirst32i64", 24); }
static int WINAPI crt__wfindnext32(sptr h, void *o) { return wfindn(h, o, "_findnext32", 20); }
static int WINAPI crt__wfindnext32i64(sptr h, void *o) { return wfindn(h, o, "_findnext32i64", 24); }
static void *WINAPI crt__wfdopen(int fd, const wchar *m) { char *p = u8dup(m); void *f = p ? crtf__fdopen(fd, p) : NULL; proc_free(p); return f; }
void *WINAPI crtf__fsopen(const char *name, const char *mode, int sh);
static void *WINAPI crt__wfsopen(const wchar *n, const wchar *m, int sh) { char *p = u8dup(n), *q = u8dup(m); void *f = p && q ? crtf__fsopen(p, q, sh) : NULL; proc_free(p); proc_free(q); return f; }
int WINAPI crtf__sopen(const char *path, int oflag, int shflag, int pmode);
static int WINAPI crt__wsopen(const wchar *n, int of, int sh, int pm) { char *p = u8dup(n); int r = p ? crtf__sopen(p, of, sh, pm) : -1; proc_free(p); return r; }
static int WINAPI crt__wsopen_s(int *fd, const wchar *n, int of, int sh, int pm) { if (!fd) return EINVAL; *fd = crt__wsopen(n, of, sh, pm); return *fd < 0 ? TEB_ERRNO(teb()) : 0; }
static int WINAPI crt__wsopen_dispatch(const wchar *n, int of, int sh, int pm, int *fd, int secure) { (void)secure; return crt__wsopen_s(fd, n, of, sh, pm); }
static int WINAPI crt__sopen_dispatch(const char *n, int of, int sh, int pm, int *fd, int secure) { (void)secure; if (!fd) return EINVAL; *fd = crtf__sopen(n, of, sh, pm); return *fd < 0 ? TEB_ERRNO(teb()) : 0; }
static int WINAPI crt__wcreat(const wchar *n, int pm) { return crt__wsopen(n, 0x301, 0x40, pm); }
static int WINAPI crt__getmaxstdio(void) { static int v = 512; return v; }
static int WINAPI crt__setmaxstdio(int n) { if (n < 3 || n > 8192) { set_errno(EINVAL); return -1; } return n; }

/* ---- temporary names ---- */
static int unique(char *p, size_t at)          /* p + at: room for 11 characters */
{
    static volatile long seq;
    for (int i = 0; i < 1000; i++) {
        u32 v = (u32)__atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED) * 7919u + (u32)tick_ms() + cur->pid * 65599u;
        fmt_snprintf(p + at, 12, "%x.%x", v & 0xFFFFFF, cur->pid & 0xFFF);
        f_info fi;
        if (f_stat(p, &fi)) return 1;
    }
    set_errno(EEXIST);
    return 0;
}
static char *WINAPI crt_tmpnam(char *b)
{
    static char own[300];
    char t[300];
    u32 l = ((u32 (STDCALL *)(u32, char *))k32("GetTempPathA"))(240, t);
    if (!l || l >= 240) l = 0;
    t[l++] = 's';
    if (!unique(t, l)) return NULL;
    return strcpy(b ? b : own, t);
}
static int WINAPI crt_tmpnam_s(char *b, size_t n) { char t[300]; if (!b || !n) return EINVAL; if (!crt_tmpnam(t)) return EEXIST; if (strlen(t) >= n) { b[0] = 0; return ERANGE; } strcpy(b, t); return 0; }
static char *WINAPI crt__tempnam(const char *dir, const char *pre)
{
    char t[600];
    const char *e = ((char *(WINAPI *)(const char *))crt("getenv"))("TMP");
    fmt_snprintf(t, 540, "%s", e && *e ? e : dir ? dir : ".");
    size_t l = strlen(t);
    if (l && t[l - 1] != '\\') t[l++] = '\\';
    fmt_snprintf(t + l, 580 - l, "%.20s", pre ? pre : "");
    if (!unique(t, strlen(t))) return NULL;
    char *r = proc_alloc(strlen(t) + 1);
    return r ? strcpy(r, t) : NULL;
}
static char *WINAPI crt__mktemp(char *t)       /* the last six X become a letter and the process id */
{
    size_t l = t ? strlen(t) : 0;
    if (l < 6 || strcmp(t + l - 6, "XXXXXX")) { set_errno(EINVAL); return NULL; }
    for (int c = 'a'; c <= 'z'; c++) {
        f_info fi;
        fmt_snprintf(t + l - 6, 7, "%c%05u", c, cur->pid % 100000);
        if (f_stat(t, &fi)) return t;
    }
    set_errno(EEXIST);
    return NULL;
}
static int WINAPI crt__mktemp_s(char *t, size_t n) { if (!t || strlen(t) >= n) return EINVAL; return crt__mktemp(t) ? 0 : TEB_ERRNO(teb()); }

/* ==== wide input ============================================================== */
static u16 low_half[8]; static void *low_of[8];                /* the second unit of a pair, per stream */
static unsigned short WINAPI crt_fgetwc(void *f)
{
    for (int i = 0; i < 8; i++) if (low_of[i] == f && f) { low_of[i] = NULL; return low_half[i]; }
    int c = crtf_fgetc(f);
    if (c < 0) return 0xFFFF;
    if (c < 0x80) return (unsigned short)c;
    char b[4] = { (char)c };
    int l = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4, k = 1;
    for (; k < l; k++) { c = crtf_fgetc(f); if (c < 0) break; b[k] = (char)c; }
    wchar w[2];
    size_t n = utf8_to_utf16(b, (size_t)k, w, 2);
    if (n == 2) for (int i = 0; i < 8; i++) if (!low_of[i]) { low_half[i] = w[1]; low_of[i] = f; break; }
    return n ? w[0] : 0xFFFD;
}
int WINAPI crtf_ungetc(int c, void *f);
static unsigned short WINAPI crt_ungetwc(unsigned short w, void *f)
{
    char b[4];
    if (w == 0xFFFF) return w;
    size_t n = utf16_to_utf8(&w, 1, b, 4);
    while (n--) if (crtf_ungetc((u8)b[n], f) < 0) return 0xFFFF;
    return w;
}
static void *WINAPI std_in(void) { return ((void *(WINAPI *)(unsigned))crt("__acrt_iob_func"))(0); }
static unsigned short WINAPI crt_getwchar(void) { return crt_fgetwc(std_in()); }
static wchar *WINAPI crt_fgetws(wchar *b, int n, void *f)
{
    int k = 0;
    if (!b || n < 1) return NULL;
    while (k < n - 1) { unsigned short c = crt_fgetwc(f); if (c == 0xFFFF) break; b[k++] = c; if (c == '\n') break; }
    b[k] = 0;
    return k ? b : NULL;
}

/* ==== the console's keys (conin.c) ============================================= */
int con_getch(void);
int con_kbhit(void);
int con_ungetch(int c);
static ulock_t key_lock;
static int WINAPI crt__getch(void) { ulock(&key_lock); int c = con_getch(); uunlock(&key_lock); return c < 0 ? -1 : c & 0xFF; }
static unsigned short WINAPI crt__getwch(void) { ulock(&key_lock); int c = con_getch(); uunlock(&key_lock); return (unsigned short)c; }
static int WINAPI crt__kbhit(void) { ulock(&key_lock); int r = con_kbhit(); uunlock(&key_lock); return r; }
static int WINAPI crt__ungetch(int c) { return con_ungetch(c); }
static unsigned short WINAPI crt__ungetwch(unsigned short c) { return (unsigned short)con_ungetch(c); }
static unsigned short WINAPI crt__putwch(unsigned short c) { char b[4]; proc_flush_stdout(); sys_write(1, b, utf16_to_utf8(&c, 1, b, 4)); return c; }
static int WINAPI crt__putch(int c) { char b = (char)c; proc_flush_stdout(); sys_write(1, &b, 1); return (u8)c; }
static int WINAPI crt__getche(void) { int c = crt__getch(); if (c > 0) crt__putch(c); return c; }
static unsigned short WINAPI crt__getwche(void) { unsigned short c = crt__getwch(); if (c && c != 0xFFFF) crt__putwch(c); return c; }
static int WINAPI crt__cputs(const char *s) { proc_flush_stdout(); sys_write(1, s, strlen(s)); return 0; }
static int WINAPI crt__cputws(const wchar *s) { char *p = u8dup(s); if (p) crt__cputs(p); proc_free(p); return 0; }

/* ==== locale =================================================================== */
static wchar *WINAPI crt__wsetlocale(int cat, const wchar *l)
{
    static wchar name[128];
    char *n = u8dup(l);
    const char *r = ((const char *(WINAPI *)(int, const char *))crt("setlocale"))(cat, n);
    proc_free(n);
    if (!r) return NULL;
    name[utf8_to_utf16(r, strlen(r), name, 127)] = 0;
    return name;
}
static ulock_t loc_lock;
static u32 loc_owner, loc_depth;
static void WINAPI crt__lock_locales(void) { u32 me = current_tid_u(); if (loc_owner == me) { loc_depth++; return; } ulock(&loc_lock); loc_owner = me; loc_depth = 1; }
static void WINAPI crt__unlock_locales(void) { if (loc_owner == current_tid_u() && !--loc_depth) { loc_owner = 0; uunlock(&loc_lock); } }
static u32 WINAPI crt____lc_collate_cp_func(void) { return ((u32 (WINAPI *)(void))crt("___lc_codepage_func"))(); }
static wchar **WINAPI crt____lc_locale_name_func(void) { static wchar *names[6]; return names; }     /* all NULL: the "C" locale */
static char *WINAPI crt__Getdays(void) { static const char s[] = ":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"; char *r = proc_alloc(sizeof s); return r ? strcpy(r, s) : NULL; }
static char *WINAPI crt__Getmonths(void)
{
    static const char s[] = ":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:Oct:October:Nov:November:Dec:December";
    char *r = proc_alloc(sizeof s);
    return r ? strcpy(r, s) : NULL;
}
static wchar *WINAPI crt__W_Getdays(void) { char *s = crt__Getdays(); wchar *w = u16dup(s); proc_free(s); return w; }
static wchar *WINAPI crt__W_Getmonths(void) { char *s = crt__Getmonths(); wchar *w = u16dup(s); proc_free(s); return w; }
/* struct __crt_lc_time_data: 7 + 7 day, 12 + 12 month names, AM/PM, three formats, calendar type, reference count,
 * then the same as UTF-16 and the locale's name */
typedef struct { const char *a[43]; int cal; int refs; const wchar *w[43]; const wchar *loc; } lc_time;
static void *WINAPI crt__Gettnames(void)
{
    static const char *const n[43] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec", "January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December", "AM", "PM", "MM/dd/yy", "dddd, MMMM dd, yyyy", "HH:mm:ss" };
    lc_time *t = proc_alloc(sizeof *t);        /* freed by the caller with free(): the names stay */
    static const wchar *wn[43];
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    for (int i = 0; i < 43; i++) { t->a[i] = n[i]; if (!wn[i]) wn[i] = u16dup(n[i]); t->w[i] = wn[i]; }
    t->cal = 1; t->refs = 1;
    return t;
}
static size_t WINAPI crt__Strftime(char *o, size_t n, const char *f, const void *tm, void *t) { (void)t; return ((size_t (WINAPI *)(char *, size_t, const char *, const void *))crt("strftime"))(o, n, f, tm); }
static size_t WINAPI crt__Wcsftime(wchar *o, size_t n, const wchar *f, const void *tm, void *t) { (void)t; return ((size_t (WINAPI *)(wchar *, size_t, const wchar *, const void *))crt("wcsftime"))(o, n, f, tm); }
static size_t WINAPI crt__wcsftime_l(wchar *o, size_t n, const wchar *f, const void *tm, void *l) { (void)l; return crt__Wcsftime(o, n, f, tm, NULL); }

/* ==== text and numbers ========================================================= */
static wchar *WINAPI crt_wcstok_s(wchar *s, const wchar *del, wchar **ctx)
{
    if (!ctx || !del || (!s && !*ctx)) { set_errno(EINVAL); return NULL; }
    if (!s) s = *ctx;
#define IS(c) ({ const wchar *d_ = del; while (*d_ && *d_ != (c)) d_++; *d_ != 0; })
    while (*s && IS(*s)) s++;
    if (!*s) { *ctx = s; return NULL; }
    wchar *r = s;
    while (*s && !IS(*s)) s++;
    if (*s) *s++ = 0;
#undef IS
    *ctx = s;
    return r;
}
static size_t WINAPI crt___strncnt(const char *s, size_t n) { size_t k = 0; while (k < n && s[k]) k++; return k; }
static size_t WINAPI crt___wcsncnt(const wchar *s, size_t n) { size_t k = 0; while (k < n && s[k]) k++; return k; }
static int part(const wchar *s, size_t l, wchar *o, size_t n) { if (!o) return n != 0; if (l >= n) { if (n) o[0] = 0; return 1; } memcpy(o, s, l * 2); o[l] = 0; return 0; }
static int WINAPI crt__wsplitpath_s(const wchar *p, wchar *dr, size_t ndr, wchar *di, size_t ndi, wchar *fn, size_t nfn, wchar *ex, size_t nex)
{
    if (!p) return EINVAL;
    size_t d = p[0] && p[1] == ':' ? 2 : 0, base = d, dot, l = wcslen(p);
    for (size_t i = d; i < l; i++) if (p[i] == '\\' || p[i] == '/') base = i + 1;
    dot = l;
    for (size_t i = l; i > base; i--) if (p[i - 1] == '.') { dot = i - 1; break; }
    int bad = part(p, d, dr, ndr) | part(p + d, base - d, di, ndi) | part(p + base, dot - base, fn, nfn) | part(p + dot, l - dot, ex, nex);
    if (bad) { set_errno(ERANGE); return ERANGE; }
    return 0;
}
static void WINAPI crt__wsplitpath(const wchar *p, wchar *a, wchar *b, wchar *c, wchar *d) { crt__wsplitpath_s(p, a, a ? 3 : 0, b, b ? 256 : 0, c, c ? 256 : 0, d, d ? 256 : 0); }
static int WINAPI crt__wmakepath_s(wchar *o, size_t n, const wchar *dr, const wchar *di, const wchar *fn, const wchar *ex)
{
    size_t k = 0;
    if (!o || !n) return EINVAL;
#define ADD(c) do { if (k + 1 >= n) { o[0] = 0; return ERANGE; } o[k++] = (c); } while (0)
    if (dr && *dr) { ADD(*dr); ADD(':'); }
    if (di && *di) { while (*di) ADD(*di++); if (o[k - 1] != '\\' && o[k - 1] != '/') ADD('\\'); }
    if (fn) while (*fn) ADD(*fn++);
    if (ex && *ex) { if (*ex != '.') ADD('.'); while (*ex) ADD(*ex++); }
#undef ADD
    o[k] = 0;
    return 0;
}
static void WINAPI crt__wmakepath(wchar *o, const wchar *a, const wchar *b, const wchar *c, const wchar *d) { crt__wmakepath_s(o, 260, a, b, c, d); }
static int WINAPI crt__wputenv_s(const wchar *n, const wchar *v) { if (!n || !v) return EINVAL; typedef BOOL (STDCALL *se_fn)(const wchar *, const wchar *); return ((se_fn)k32("SetEnvironmentVariableW"))(n, *v ? v : NULL) ? 0 : EINVAL; }
static int WINAPI crt__timespec64_get(s64 *ts, int base) { u64 f = filetime_now() - 116444736000000000ull; if (!ts || base != 1) return 0; ts[0] = (s64)(f / 10000000); ts[1] = (s64)(f % 10000000 * 100); return base; }
static int WINAPI crt__timespec32_get(s32 *ts, int base) { s64 v[2]; if (!ts || base != 1) return 0; crt__timespec64_get(v, 1); ts[0] = (s32)v[0]; ts[1] = (s32)v[1]; return base; }
typedef struct { s64 time; u16 ms; s16 tz, dst; } timeb64;
static void WINAPI crt__ftime64(timeb64 *t)
{
    u64 f = filetime_now() - 116444736000000000ull;
    long z = 0;
    ((int (WINAPI *)(long *))crt("_get_timezone"))(&z);
    t->time = (s64)(f / 10000000); t->ms = (u16)(f / 10000 % 1000); t->tz = (s16)(z / 60); t->dst = 0;
}
static void WINAPI crt__ftime32(s32 *o) { timeb64 t; crt__ftime64(&t); o[0] = (s32)t.time; memcpy(o + 1, &t.ms, 6); }
static int WINAPI crt__ftime64_s(timeb64 *t) { if (!t) return EINVAL; crt__ftime64(t); return 0; }
static short WINAPI crt__ldclass(double d) { u64 v; memcpy(&v, &d, 8); u64 e = (v >> 52) & 0x7FF, m = v << 12; return e == 0x7FF ? m ? 2 : 1 : e ? -1 : m ? -2 : 0; }
static double WINAPI crt_lgammal(double x) { return ((double (WINAPI *)(double))crt("lgamma"))(x); }
static int WINAPI crt___fpe_flt_rounds(void) { u32 m; __asm__ volatile("stmxcsr %0" : "=m"(m)); static const u8 t[4] = { 1, 3, 2, 0 }; return t[(m >> 13) & 3]; }
static int WINAPI crt__heapmin(void) { return 0; }
static int WINAPI crt__heapchk(void) { return -2; }            /* _HEAPOK */
static sptr WINAPI crt__get_heap_handle(void) { return 0x48454150; }
static const char *errs[43];
static int nerr = 43;
static const char **WINAPI crt___sys_errlist(void)
{
    if (!errs[0]) for (int i = 42; i >= 0; i--) { const char *s = ((const char *(WINAPI *)(int))crt("strerror"))(i); char *c = proc_alloc(strlen(s) + 1); errs[i] = c ? strcpy(c, s) : ""; }
    return errs;
}
static int *WINAPI crt___sys_nerr(void) { return &nerr; }

#define X(n) { #n, (void *)crt_##n }
#define A(n, f) A_(n, f)                                  /* (f may be an ON64) */
#define A_(n, f) { n, (void *)crt_##f }
static const export_t ucrt2_exports[] = {
    X(_spawnv), X(_spawnve), X(_spawnvp), X(_spawnvpe), X(_spawnl), X(_spawnlp), X(_spawnle), X(_execv), X(_execve), X(_execvp), X(_execvpe),
    X(_execl), X(_execlp), X(_execle), X(_wspawnv), X(_wspawnve), X(_wspawnvp), X(_wspawnvpe), X(_wexecv), X(_wexecve), X(_wexecvp), X(_wexecvpe),
    A("spawnv", _spawnv), A("spawnvp", _spawnvp), A("execv", _execv), A("execvp", _execvp), A("execl", _execl), A("execlp", _execlp),
    X(_cwait), X(system), X(_wsystem), X(_popen), X(_wpopen), X(_pclose), A("popen", _popen), A("pclose", _pclose),
    X(_umask), X(_umask_s), A("umask", _umask), X(_chmod), X(_wchmod), A("chmod", _chmod), X(_futime64), X(_futime32), X(_utime64), X(_utime32), X(_wutime64),
    A("_utime", ON64(_utime64, _utime32)), A("_futime", ON64(_futime64, _futime32)), A("_wutime", ON64(_wutime64, _wutime32)), X(_locking), X(_wgetcwd), X(_wfullpath), X(_wstat64i32), X(_wstat32),
    X(_wfindfirst64), X(_wfindfirst64i32), X(_wfindnext64), X(_wfindnext64i32), X(_wfindfirst32), X(_wfindfirst32i64), X(_wfindnext32), X(_wfindnext32i64), A("_wfindfirsti64", ON64(_wfindfirst64, _wfindfirst32i64)), A("_wfindnexti64", ON64(_wfindnext64, _wfindnext32i64)), A("_wfindfirst", ON64(_wfindfirst64i32, _wfindfirst32)), A("_wfindnext", ON64(_wfindnext64i32, _wfindnext32)),
    X(_wfdopen), X(_wfsopen), X(_wsopen), X(_wsopen_s), X(_wsopen_dispatch), X(_sopen_dispatch), X(_wcreat), X(_getmaxstdio), X(_setmaxstdio),
    X(tmpnam), X(tmpnam_s), X(_tempnam), A("tempnam", _tempnam), X(_mktemp), X(_mktemp_s), A("mktemp", _mktemp),
    X(fgetwc), A("getwc", fgetwc), X(ungetwc), X(getwchar), X(fgetws), X(_getch), X(_getche), X(_getwch), X(_getwche), X(_kbhit), X(_ungetch), X(_ungetwch),
    X(_putch), X(_putwch), X(_cputs), X(_cputws), A("getch", _getch), A("kbhit", _kbhit), A("putch", _putch), A("_getch_nolock", _getch),
    X(_wsetlocale), X(_lock_locales), X(_unlock_locales), A("___lc_collate_cp_func", ___lc_collate_cp_func), A("___lc_locale_name_func", ___lc_locale_name_func),
    X(_Getdays), X(_Getmonths), X(_Gettnames), X(_Strftime), X(_W_Getdays), X(_W_Getmonths), A("_W_Gettnames", _Gettnames), X(_Wcsftime), X(_wcsftime_l),
    X(wcstok_s), X(__strncnt), X(__wcsncnt), X(_wsplitpath), X(_wsplitpath_s), X(_wmakepath), X(_wmakepath_s), X(_wputenv_s),
    X(_ftime64), X(_ftime64_s), X(_ftime32), A("_ftime", ON64(_ftime64, _ftime32)), X(_timespec64_get), X(_timespec32_get), X(_ldclass), X(lgammal), X(__fpe_flt_rounds), X(_heapmin), X(_heapchk), X(_get_heap_handle), X(__sys_errlist), X(__sys_nerr),
    { NULL, NULL }
};
USER_DLL(ucrt2, "ucrtbase.dll", ucrt2_exports);
