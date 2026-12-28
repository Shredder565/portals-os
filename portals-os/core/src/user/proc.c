/*
 * proc.c - CreateProcess, SearchPath and what goes with them: finding the
 * program the way Windows does, STARTUPINFO(EX), inherited handles, the
 * environment and the current directory of the new process.
 *
 * The program (when lpApplicationName is NULL): the first word of the
 * command line; without quotes "C:\Program Files\x" is tried as
 * C:\Program.exe, then C:\Program Files\x.exe. A name without a folder is
 * looked for in the folder of the calling program, the current directory,
 * the system folders and PATH; without a '.', ".exe" is added. Batch files
 * run through cmd.exe.
 */
#include "kio.h"
#include "files.h"

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
USER_SYSCALL(k_process, 0x1F0E);

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL fail(u32 e) { set_err(e); return 0; }
const char *env_get(const char *name);
u32 crtf_pack(u8 *out, u32 max);

static int is_file(const char *p)
{
    f_info i;
    u32 e = f_stat(p, &i);
    if (e) return 0;
    return !(i.attr & 0x10);
}
static int has_dir(const char *p) { for (; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') return 1; return 0; }
static const char *file_part(const char *p) { const char *b = p; for (; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') b = p + 1; return b; }

/* dir\name (+ ext if the name has no '.') -> out if it is a file */
static int try_file(const char *dir, const char *name, const char *ext, char *out, u32 size)
{
    char tmp[1100];
    size_t dl = strlen(dir), nl = strlen(name), el = ext && !strchr(file_part(name), '.') ? strlen(ext) : 0;
    if (dl + nl + el + 2 > sizeof tmp) return 0;
    memcpy(tmp, dir, dl);
    if (dl && dir[dl - 1] != '\\' && dir[dl - 1] != '/') tmp[dl++] = '\\';
    memcpy(tmp + dl, name, nl);
    memcpy(tmp + dl + nl, ext ? ext : "", el);
    tmp[dl + nl + el] = 0;
    if (!is_file(tmp)) return 0;
    u32 n = k32f_GetFullPathNameA(tmp, size, out, NULL);
    return n && n < size;
}
static int try_path_list(const char *list, const char *name, const char *ext, char *out, u32 size)
{
    char dir[600];
    while (list && *list) {
        size_t n = 0;
        int q = 0;
        for (; *list && (q || *list != ';'); list++) { if (*list == '"') q = !q; else if (n < sizeof dir - 1) dir[n++] = *list; }
        if (*list) list++;
        dir[n] = 0;
        if (n && try_file(dir, name, ext, out, size)) return 1;
    }
    return 0;
}
/* The Windows search order for programs. */
static int find_file(const char *name, const char *ext, char *out, u32 size)
{
    if (has_dir(name)) return try_file("", name, ext, out, size);
    char dir[600];
    strcpy(dir, cur->path);
    *(char *)file_part(dir) = 0;
    return try_file(dir, name, ext, out, size) || try_file(".", name, ext, out, size) || try_file("C:\\PORTALS\\SYSTEM", name, ext, out, size) ||
           try_file("C:\\PORTALS", name, ext, out, size) || try_path_list(env_get("PATH"), name, ext, out, size) ||
           try_file("C:\\PORTALS\\APPS", name, ext, out, size);
}

static DWORD WINAPI SearchPathA(const char *path, const char *name, const char *ext, DWORD size, char *out, char **part)
{
    char p[1100];
    if (!name) { set_err(87); return 0; }
    if (!(path && !has_dir(name) ? try_path_list(path, name, ext, p, sizeof p) : find_file(name, ext, p, sizeof p))) { set_err(2); return 0; }
    u32 n = (u32)strlen(p);
    if (n + 1 > size || !out) return n + 1;
    strcpy(out, p);
    if (part) *part = (char *)file_part(out);
    return n;
}
static char *w2a(const wchar *w)                                /* proc_alloc'd, NULL for NULL */
{
    if (!w) return NULL;
    size_t l = wcslen(w), n = utf16_to_utf8(w, l, NULL, 0);
    char *a = proc_alloc(n + 1);
    if (a) { utf16_to_utf8(w, l, a, n); a[n] = 0; }
    return a;
}
static wchar *a2w(const char *a)
{
    if (!a) return NULL;
    size_t l = strlen(a), n = utf8_to_utf16(a, l, NULL, 0);
    wchar *w = proc_alloc((n + 1) * 2);
    if (w) { utf8_to_utf16(a, l, w, n); w[n] = 0; }
    return w;
}
static DWORD WINAPI SearchPathW(const wchar *path, const wchar *name, const wchar *ext, DWORD size, wchar *out, wchar **part)
{
    char *p = w2a(path), *n = w2a(name), *e = w2a(ext), r[1100], *rp;
    DWORD k = SearchPathA(p, n, e, sizeof r, r, &rp);
    proc_free(p); proc_free(n); proc_free(e);
    if (!k) return 0;
    k = (DWORD)utf8_to_utf16(r, strlen(r), NULL, 0);
    if (k + 1 > size || !out) return k + 1;
    utf8_to_utf16(r, strlen(r), out, size);
    out[k] = 0;
    if (part) { *part = out; for (wchar *q = out; *q; q++) if (*q == '\\') *part = q + 1; }
    return k;
}

/* The program a command line names -> its full path in out: 0, or an error. */
static u32 program_of(const char *cmd, char *out, u32 size)
{
    char word[1100];
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    if (*cmd == '"') {
        size_t n = 0;
        for (cmd++; *cmd && *cmd != '"' && n < sizeof word - 1; cmd++) word[n++] = *cmd;
        word[n] = 0;
        return n && find_file(word, ".exe", out, size) ? 0 : 2;
    }
    for (size_t n = 0; cmd[n] && n < sizeof word - 1; ) {          /* up to the first space, the second... */
        while (cmd[n] && cmd[n] != ' ' && cmd[n] != '\t' && n < sizeof word - 1) { word[n] = cmd[n]; n++; }
        word[n] = 0;
        if (find_file(word, ".exe", out, size)) return 0;
        while (cmd[n] == ' ' || cmd[n] == '\t') { if (n >= sizeof word - 1) return 2; word[n] = cmd[n]; n++; }
    }
    return 2;
}

typedef struct { HANDLE hProcess, hThread; DWORD dwProcessId, dwThreadId; } PROCESS_INFORMATION;
typedef struct {
    u32 cb; PAD64(pad0) wchar *reserved, *desktop, *title;
    u32 x, y, xs, ys, xc, yc, fill, flags;
    u16 show, cb2; PAD64(pad1) u8 *reserved2; HANDLE in, out, err;
    struct attr_list *attrs;                                      /* STARTUPINFOEXW */
} STARTUPINFOW_;
#define SI_BYTES __builtin_offsetof(STARTUPINFOW_, attrs)         /* STARTUPINFO */
_Static_assert(SI_BYTES == ON64(104, 68), "STARTUPINFO size");
typedef struct attr_list { u32 size, max, count, pad; struct { uptr attr, size; void *value; } a[]; } attr_list;

static BOOL WINAPI InitializeProcThreadAttributeList(attr_list *l, DWORD n, DWORD flags, uptr *size)
{
    uptr need = sizeof *l + n * sizeof l->a[0];
    (void)flags;
    if (!l || *size < need) { *size = need; return fail(122); }
    *size = need;
    l->size = (u32)need; l->max = n; l->count = 0;
    return 1;
}
static BOOL WINAPI UpdateProcThreadAttribute(attr_list *l, DWORD flags, uptr attr, void *value, uptr size, void *prev, uptr *ret)
{
    (void)flags; (void)prev; (void)ret;
    u32 i = 0;
    while (i < l->count && l->a[i].attr != attr) i++;
    if (i == l->max) return fail(24);
    l->a[i].attr = attr; l->a[i].value = value; l->a[i].size = size;
    if (i == l->count) l->count++;
    return 1;
}
static void WINAPI DeleteProcThreadAttributeList(attr_list *l) { (void)l; }
#define ATTR_HANDLE_LIST 0x20002
#define ATTR_JOB_LIST    0x2000D

int  se_sa_push(const void *sa);
void se_sa_pop(void);
static BOOL WINAPI CreateProcessW(const wchar *app, wchar *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags, void *env, const wchar *dir,
                                  STARTUPINFOW_ *si, PROCESS_INFORMATION *pi)
{
    char prog[1100], *a8 = w2a(app), *c8 = w2a(cmd), *d8 = w2a(dir);
    wchar *line = cmd, *own = NULL, *envw = NULL, *envfree = NULL;
    u32 e = 0;
    u8 *crt = NULL;
    proc_flush_stdout();
    if (a8 && *a8) {
        if (is_file(a8)) k32f_GetFullPathNameA(a8, sizeof prog, prog, NULL);
        else if (!strchr(file_part(a8), '.') && try_file("", a8, ".exe", prog, sizeof prog)) { }
        else { f_info i; e = f_stat(a8, &i); if (!e) e = 5; }     /* a folder: access denied */
        if (!e && !cmd) line = own = a2w(a8);
    } else if (c8 && *c8) e = program_of(c8, prog, sizeof prog);
    else e = 87;
    size_t pl = e ? 0 : strlen(prog);
    if (!e && pl > 4 && (!stricmp_(prog + pl - 4, ".bat") || !stricmp_(prog + pl - 4, ".cmd"))) {     /* cmd.exe /c "script arguments" */
        char *full = proc_alloc((c8 ? strlen(c8) : pl) + 32);
        if (full) {
            strcpy(full, "cmd.exe /c \""); strcat(full, c8 ? c8 : prog); strcat(full, "\"");
            proc_free(own);
            line = own = a2w(full);
            proc_free(full);
        }
        if (!find_file("cmd.exe", NULL, prog, sizeof prog)) e = 2;
    }
    kio_process *r = proc_alloc(sizeof *r);
    u64 *wide = NULL;                                          /* the handle list, 64 bits each */
    if (!r) e = 8;
    if (!e) {
        memset(r, 0, sizeof *r);
        r->cmd = U(line); r->cmd_len = (u32)wcslen(line);
        if (env && (flags & 0x400)) envw = env;                    /* CREATE_UNICODE_ENVIRONMENT */
        else if (env) {
            const char *q = env;
            size_t n = 0;
            while (q[n] || q[n + 1]) n++;
            size_t k = utf8_to_utf16(q, n + 1, NULL, 0);
            if ((envw = envfree = proc_alloc((k + 1) * 2))) { utf8_to_utf16(q, n + 1, envw, k); envw[k] = 0; }
        } else envw = envfree = env_wide();
        size_t en = 0;
        if (envw) { while (envw[en] || envw[en + 1]) en++; en += 2; }
        r->env = U(envw); r->env_len = (u32)en;
        r->app = U(prog); r->cwd = U(d8);
        r->flags = flags; r->inherit = inherit != 0;
        for (int i = 0; i < 3; i++) r->std[i] = KA((HANDLE)std_handle(i));
        if (si) {
            r->si_flags = si->flags; r->show = si->show;
            if (si->flags & 0x100) { r->use_std = 1; r->std[0] = U(si->in); r->std[1] = U(si->out); r->std[2] = U(si->err); }   /* STARTF_USESTDHANDLES */
            if (si->title) { r->title = U(si->title); r->title_len = (u32)wcslen(si->title); if (r->title_len > 1023) r->title_len = 1023; }
            if (si->cb2 && si->reserved2) { r->crt = U(si->reserved2); r->crt_len = si->cb2; }
            if ((flags & 0x80000) && si->cb >= sizeof(STARTUPINFOW_) && si->attrs)   /* EXTENDED_STARTUPINFO_PRESENT */
                for (u32 i = 0; i < si->attrs->count; i++) {
                    if (si->attrs->a[i].attr == ATTR_HANDLE_LIST) {
                        const HANDLE *hs = si->attrs->a[i].value;
                        r->n_hlist = (u32)(si->attrs->a[i].size / sizeof *hs);
                        if ((wide = proc_alloc(r->n_hlist * sizeof *wide + 8))) for (u32 k = 0; k < r->n_hlist; k++) wide[k] = KA(hs[k]); else e = 8;
                        r->hlist = U(wide);
                    }
                    if (si->attrs->a[i].attr == ATTR_JOB_LIST && si->attrs->a[i].size) r->job = KA(*(HANDLE *)si->attrs->a[i].value);
                }
        }
        int pushed = se_sa_push(psa);
        if (!e) e = (u32)KCALL(k_process, U(r));
        proc_free(wide);
        if (pushed) se_sa_pop();
        if (!e) {
            if (sa_inherits(psa)) kio_inherit(r->out[0]);
            if (sa_inherits(tsa)) kio_inherit(r->out[1]);
            if (pi) { pi->hProcess = (HANDLE)r->out[0]; pi->hThread = (HANDLE)r->out[1]; pi->dwProcessId = (DWORD)r->out[2]; pi->dwThreadId = (DWORD)r->out[3]; }
            else { sys_close(r->out[0]); sys_close(r->out[1]); }
        }
    }
    proc_free(r); proc_free(a8); proc_free(c8); proc_free(d8); proc_free(own); proc_free(envfree); proc_free(crt);
    set_err(e);
    return !e;
}
static BOOL WINAPI CreateProcessA(const char *app, char *cmd, void *psa, void *tsa, BOOL inherit, DWORD flags, void *env, const char *dir,
                                  STARTUPINFOW_ *si, PROCESS_INFORMATION *pi)
{
    wchar *a = a2w(app), *c = a2w(cmd), *d = a2w(dir), *t = NULL;
    STARTUPINFOW_ s;
    if (si) {
        memset(&s, 0, sizeof s);
        memcpy(&s, si, (flags & 0x80000) && si->cb >= sizeof s ? sizeof s : SI_BYTES);
        if (s.title) s.title = t = a2w((const char *)s.title);
    }
    BOOL r = CreateProcessW(a, c, psa, tsa, inherit, flags, env, d, si ? &s : NULL, pi);
    u32 e = TEB_LAST_ERROR(teb());
    proc_free(a); proc_free(c); proc_free(d); proc_free(t);
    set_err(e);
    return r;
}
static u32 WINAPI WinExec(const char *cmd, u32 show)
{
    STARTUPINFOW_ si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = SI_BYTES; si.flags = 1; si.show = (u16)show;
    if (!CreateProcessA(NULL, (char *)cmd, NULL, NULL, 0, 0, NULL, NULL, &si, &pi)) return TEB_LAST_ERROR(teb()) == 3 ? 3 : 2;
    sys_close(U(pi.hProcess)); sys_close(U(pi.hThread));
    return 33;
}

/* The C runtime's _spawn: the child gets our open descriptors. */
BOOL proc_spawn(const char *app, char *cmd, const char *env, u64 *process)
{
    STARTUPINFOW_ si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = SI_BYTES;
    u8 *fds = proc_alloc(4 + 256 * 9);
    if (fds) { si.cb2 = (u16)crtf_pack(fds, 4 + 256 * 9); si.reserved2 = fds; }
    BOOL r = CreateProcessA(app, cmd, NULL, NULL, 1, 0, (void *)env, NULL, &si, &pi);
    u32 e = TEB_LAST_ERROR(teb());
    proc_free(fds);
    if (r) { *process = U(pi.hProcess); sys_close(U(pi.hThread)); }
    set_err(e);
    return r;
}

#define E(f) { #f, (void *)f }
static const export_t proc_exports[] = {
    E(CreateProcessA), E(CreateProcessW), E(WinExec), E(SearchPathA), E(SearchPathW), E(InitializeProcThreadAttributeList),
    E(UpdateProcThreadAttribute), E(DeleteProcThreadAttributeList), { NULL, NULL }
};
USER_DLL(proc_k32, "kernel32.dll", proc_exports);
