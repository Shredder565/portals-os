/*
 * actions.c - msi.dll: the standard actions, custom actions, and the transaction. Actions between InstallInitialize and
 * InstallFinalize only write a script; it runs at InstallFinalize (or InstallExecute). Every step that is taken puts what
 * undoes it on a list; if a later one fails, or the user cancels, the list is walked backwards.
 */
#include "msi.h"
#include "engine.h"
#include "cab.h"
#include <shlobj.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winsvc.h>
#include <sddl.h>

enum { O_DIR = 1, O_FILES, O_DEL, O_RMDIR, O_REG, O_REGDEL, O_REGTREE, O_LNK, O_COPY, O_MOVE, O_CA, O_INI, O_ENV, O_SVC, O_SVCCTL, O_NESTED, U_FILE, U_RMDIR, U_REG, U_REGKEY, U_CA, U_SVC };
typedef struct op { struct op *next; int k, n, flags; WCHAR *a, *b, *c, *d, *e; HKEY root; DWORD type; BYTE *data; DWORD len; session *s; } op;
struct txn { op *head, **tail; op *undo, *commit; int total, done; };
static op *op_new(int k, const WCHAR *a, const WCHAR *b) { op *o = calloc(1, sizeof *o); if (!o) abort(); o->k = k; o->a = a ? wd(a) : NULL; o->b = b ? wd(b) : NULL; return o; }
static void op_free(op *o) { while (o) { op *n = o->next; free(o->a); free(o->b); free(o->c); free(o->d); free(o->e); free(o->data); if (o->s) o_drop(o->s); free(o); o = n; } }
txn *tx_new(void) { txn *t = calloc(1, sizeof *t); if (!t) abort(); t->tail = &t->head; return t; }
void tx_free(txn *t) { if (t) { op_free(t->head); op_free(t->undo); op_free(t->commit); free(t); } }
static void push(txn *t, op *o) { o->next = t->undo; t->undo = o; }
static UINT queue(session *s, op *o)                          /* onto the script; outside of a transaction it is done at once */
{
    if (!s->tx) { s->tx = tx_new(); s->own_tx = 1; }
    *s->tx->tail = o; s->tx->tail = &o->next; s->tx->total++;
    return s->inscript ? 0 : tx_run(s);
}
static WCHAR *errmsg(const WCHAR *what, const WCHAR *name, DWORD e) { WCHAR b[300] = L""; FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, b, 300, NULL); for (WCHAR *p = b; *p; p++) if (*p == '\r' || *p == '\n') { *p = 0; break; } return wfmt(L"%s: %s (error %u%s%s)", what, name, (unsigned)e, b[0] ? L": " : L"", b); }

/* ==== steps that can be undone ============================================================= */
static WCHAR *tmp_beside(const WCHAR *path, const WCHAR *tag) { static LONG n; const WCHAR *e = wcsrchr(path, '\\'); WCHAR *d = wdn(path, e ? (size_t)(e - path) + 1 : 0), *r = NULL; for (int i = 0; i < 1000; i++) { wset(&r, wfmt(L"%s~%s%x.tmp", d, tag, (unsigned)(GetCurrentProcessId() << 12 | (InterlockedIncrement(&n) & 0xFFF)))); if (GetFileAttributesW(r) == INVALID_FILE_ATTRIBUTES) break; } free(d); return r; }
static UINT do_mkdir(txn *t, const WCHAR *path)              /* with its parents */
{
    WCHAR *p = wd(path); size_t n = wcslen(p); UINT e = 0;
    while (n > 3 && p[n - 1] == '\\') p[--n] = 0;
    const DWORD at = GetFileAttributesW(p);
    if (n <= 3 || (at != INVALID_FILE_ATTRIBUTES && at & FILE_ATTRIBUTE_DIRECTORY)) { free(p); return 0; }
    WCHAR *c = wcsrchr(p, '\\');
    if (c) { *c = 0; e = do_mkdir(t, p); *c = '\\'; }
    if (!e) { if (CreateDirectoryW(p, NULL)) push(t, op_new(U_RMDIR, p, NULL)); else if ((e = GetLastError()) == ERROR_ALREADY_EXISTS) e = 0; }
    free(p);
    return e;
}
static UINT do_put(session *s, const WCHAR *tmp, const WCHAR *dest)            /* tmp takes dest's place; what was there is kept until the end */
{
    WCHAR *bak = NULL; const DWORD at = GetFileAttributesW(dest);
    if (at != INVALID_FILE_ATTRIBUTES) {
        if (at & FILE_ATTRIBUTE_DIRECTORY) return ERROR_DIRECTORY;
        bak = tmp_beside(dest, L"rb");
        SetFileAttributesW(dest, FILE_ATTRIBUTE_NORMAL);
        if (!MoveFileExW(dest, bak, 0)) {                     /* in use and not even to be renamed: at the next start */
            const DWORD e = GetLastError(); free(bak);
            if ((e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_USER_MAPPED_FILE) && is_admin() && MoveFileExW(tmp, dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_DELAY_UNTIL_REBOOT)) { s->reboot = 1; mlog(L"%s is in use: it will be replaced when the computer starts again", dest); return 0; }
            return e;
        }
    }
    if (!MoveFileExW(tmp, dest, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) { const DWORD e = GetLastError(); if (bak) MoveFileExW(bak, dest, 0); free(bak); return e; }
    op *u = op_new(U_FILE, dest, bak); u->type = at; push(s->tx, u); free(bak);
    return 0;
}
static UINT do_delete(session *s, const WCHAR *path)
{
    const DWORD at = GetFileAttributesW(path);
    if (at == INVALID_FILE_ATTRIBUTES || at & FILE_ATTRIBUTE_DIRECTORY) return 0;
    WCHAR *bak = tmp_beside(path, L"rb"); UINT e = 0;
    SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
    if (MoveFileExW(path, bak, 0)) { op *u = op_new(U_FILE, path, bak); u->type = at; push(s->tx, u); }
    else { e = GetLastError(); if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) e = 0; else if (is_admin() && MoveFileExW(path, NULL, MOVEFILE_DELAY_UNTIL_REBOOT)) { s->reboot = 1; mlog(L"%s is in use: it will be deleted when the computer starts again", path); e = 0; } }
    free(bak);
    return e;
}
static op *reg_save(HKEY root, const WCHAR *key, const WCHAR *name)
{
    HKEY h; op *u = op_new(U_REG, key, name);
    u->root = root; u->flags = 1;                             /* 1: was not there */
    if (!RegOpenKeyExW(root, key, 0, KEY_READ, &h)) { DWORD z = 0; if (!RegQueryValueExW(h, name, NULL, &u->type, NULL, &z)) { u->data = malloc(z + 2); if (u->data && !RegQueryValueExW(h, name, NULL, &u->type, u->data, &z)) { u->len = z; u->flags = 0; } } RegCloseKey(h); }
    return u;
}
static UINT do_regset(txn *t, HKEY root, const WCHAR *key, const WCHAR *name, DWORD type, const BYTE *d, DWORD n)
{
    HKEY h; WCHAR *k = wd(key);
    /* keys that this makes go again: the topmost one that is not there */
    for (WCHAR *p = k; ; ) { WCHAR *e = wcschr(p, '\\'); if (e) *e = 0; if (RegOpenKeyExW(root, k, 0, KEY_READ, &h)) { op *u = op_new(U_REGKEY, k, NULL); u->root = root; push(t, u); break; } RegCloseKey(h); if (!e) break; *e = '\\'; p = e + 1; }
    free(k);
    LONG e = RegCreateKeyExW(root, key, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &h, NULL);
    if (e) return (UINT)e;
    if (type != (DWORD)-1) { push(t, reg_save(root, key, name)); e = RegSetValueExW(h, name, 0, type, d, n); }      /* -1: only the key */
    RegCloseKey(h);
    return (UINT)e;
}
static void prune(txn *t, HKEY root, const WCHAR *key)         /* the key and the ones above it, as long as they are empty */
{
    WCHAR *k = wd(key); HKEY h;
    for (;;) {
        DWORD sub = 1, val = 1;
        if (!wcschr(k, '\\') || RegOpenKeyExW(root, k, 0, KEY_READ, &h)) break;
        RegQueryInfoKeyW(h, NULL, NULL, NULL, &sub, NULL, NULL, &val, NULL, NULL, NULL, NULL); RegCloseKey(h);
        if (sub || val || RegDeleteKeyW(root, k)) break;
        op *u = op_new(U_REG, k, NULL); u->root = root; u->flags = 2; push(t, u);          /* 2: the empty key comes back */
        *wcsrchr(k, '\\') = 0;
    }
    free(k);
}
static UINT do_regdel(txn *t, HKEY root, const WCHAR *key, const WCHAR *name)
{
    HKEY h;
    if (RegOpenKeyExW(root, key, 0, KEY_READ | KEY_WRITE, &h)) return 0;
    op *u = reg_save(root, key, name);
    if (u->flags) op_free(u); else { push(t, u); RegDeleteValueW(h, name); }
    RegCloseKey(h);
    return 0;
}
static UINT do_regtree(txn *t, HKEY root, const WCHAR *key, int depth)
{
    HKEY h; WCHAR n[16400]; DWORD z;
    if (depth > 100 || RegOpenKeyExW(root, key, 0, KEY_READ | KEY_WRITE, &h)) return 0;
    while (z = 256, !RegEnumKeyExW(h, 0, n, &z, NULL, NULL, NULL, NULL)) { WCHAR *k = wfmt(L"%s\\%s", key, n); const UINT e = do_regtree(t, root, k, depth + 1); free(k); if (e) { RegCloseKey(h); return e; } }
    while (z = 16383, !RegEnumValueW(h, 0, n, &z, NULL, NULL, NULL, NULL)) { op *u = reg_save(root, key, n); push(t, u); if (RegDeleteValueW(h, n)) break; }
    RegCloseKey(h);
    const LONG e = RegDeleteKeyW(root, key);
    if (!e) { op *u = op_new(U_REG, key, NULL); u->root = root; u->flags = 2; push(t, u); }
    return e == ERROR_FILE_NOT_FOUND ? 0 : (UINT)e;
}

/* ==== installing the files: the cabinets, or the folders beside the package ====================== */
typedef struct { session *s; file_t *f; HANDLE h; WCHAR *tmp; UINT err; int done, total; uint8_t *more[64]; int nmore; FILETIME ft; } unpack;
static int u_begin(void *x, const char *name, int utf8, uint32_t size, uint32_t dt, uint32_t attr)
{
    unpack *u = x; WCHAR w[300]; (void)attr; (void)size;
    MultiByteToWideChar(utf8 ? CP_UTF8 : CP_ACP, 0, name, -1, w, 300);
    if (ui_cancelled(u->s)) { u->err = ERROR_INSTALL_USEREXIT; return -1; }
    u->f = s_file(u->s, w);
    if (!u->f || u->f->need != 1) return 0;                    /* a file the package does not know, or not wanted */
    ui_text(u->f->dest);
    WCHAR *dir = wd(u->f->dest), *e = wcsrchr(dir, '\\'); if (e) *e = 0;
    UINT r = do_mkdir(u->s->tx, dir); free(dir);
    u->tmp = tmp_beside(u->f->dest, L"in");
    if (!r) { u->h = CreateFileW(u->tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (u->h == INVALID_HANDLE_VALUE) r = GetLastError(); }
    if (r) { u->err = s_fail(u->s, errmsg(L"The file cannot be written", u->f->dest, r)); free(u->tmp); u->tmp = NULL; return -1; }
    FILETIME l; DosDateTimeToFileTime((WORD)(dt >> 16), (WORD)dt, &l); LocalFileTimeToFileTime(&l, &u->ft);
    return 1;
}
static int u_data(void *x, const uint8_t *p, uint32_t n) { unpack *u = x; DWORD w; if (WriteFile(u->h, p, n, &w, NULL) && w == n) return 1; u->err = s_fail(u->s, errmsg(L"The file cannot be written", u->f->dest, GetLastError())); CloseHandle(u->h); DeleteFileW(u->tmp); return 0; }
static UINT put_file(session *s, file_t *f, const WCHAR *tmp)
{
    const UINT e = do_put(s, tmp, f->dest);
    if (e) { DeleteFileW(tmp); return s_fail(s, errmsg(L"The file cannot be put in place", f->dest, e)); }
    const DWORD a = (f->attr & 1 ? FILE_ATTRIBUTE_READONLY : 0) | (f->attr & 2 ? FILE_ATTRIBUTE_HIDDEN : 0) | (f->attr & 4 ? FILE_ATTRIBUTE_SYSTEM : 0);
    if (a) SetFileAttributesW(f->dest, a);
    f->need = 2; mlog(L"InstallFiles: %s", f->dest);
    return 0;
}
static int u_end(void *x) { unpack *u = x; SetFileTime(u->h, NULL, NULL, &u->ft); CloseHandle(u->h); u->err = put_file(u->s, u->f, u->tmp); free(u->tmp); u->tmp = NULL; ui_progress(++u->done, u->total); return !u->err; }
static uint8_t *load(const WCHAR *path, uint64_t *n)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); LARGE_INTEGER z; DWORD g; uint8_t *b = NULL;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileSizeEx(h, &z) && z.QuadPart < 0x7FF00000 && (b = malloc((size_t)z.QuadPart + 1))) for (LONGLONG at = 0; at < z.QuadPart; at += g) { const DWORD k = z.QuadPart - at > 1 << 24 ? 1 << 24 : (DWORD)(z.QuadPart - at); if (!ReadFile(h, b + at, k, &g, NULL) || !g) { free(b); b = NULL; break; } }
    CloseHandle(h);
    if (b) *n = (uint64_t)z.QuadPart;
    return b;
}
static int u_next(void *x, const char *name, const uint8_t **p, uint64_t *n)
{
    unpack *u = x; WCHAR *w = a2wd(name); uint8_t *b = NULL;
    if (u->nmore < 64) { char nm[128]; snprintf(nm, sizeof nm, "%s", name); if (!(b = db_stream(&u->s->db->d, nm, n)) && safe_name(w)) { WCHAR *q = wfmt(L"%s%s", p_get(u->s, L"SourceDir"), w); b = load(q, n); free(q); } }
    free(w);
    if (!b) return 0;
    u->more[u->nmore++] = b; *p = b;
    return 1;
}
static UINT do_files(session *s)
{
    unpack u; memset(&u, 0, sizeof u); u.s = s;
    db_table *m = db_get(&s->db->d, "Media"); const int packed = sum_int(s->db, 15, 0) & 2;
    for (int i = 0; i < s->nfile; i++) if (s->file[i].need == 1) u.total++;
    if (!u.total) return 0;
    int from = 0;
    for (;;) {                                                /* disk by disk, in the order of LastSequence */
        uint32_t *best = NULL; int last = 0x7FFFFFFF, any = 0;
        ROWS(m, r) { const int l = w_int(s->db, m, r, "LastSequence", 0); if (l > from && l < last) { last = l; best = r; } }
        if (!best) break;
        for (int i = 0; i < s->nfile; i++) if (s->file[i].need == 1 && s->file[i].seq > from && s->file[i].seq <= last && (s->file[i].attr & 0x4000 || (packed && !(s->file[i].attr & 0x2000)))) any = 1;
        const WCHAR *cab = w_cell(s->db, m, best, "Cabinet");
        if (any && cab[0]) {
            uint64_t n = 0; uint8_t *b = NULL;
            if (cab[0] == '#') { char *a = w2ad(cab + 1, CP_UTF8); b = db_stream(&s->db->d, a, &n); free(a); }
            else if (safe_name(cab)) { WCHAR *q = wfmt(L"%s%s", p_get(s, L"SourceDir"), cab); b = load(q, &n); free(q); }
            if (!b) return s_fail(s, wfmt(L"The cabinet %s cannot be read", cab));
            const cab_sink sink = { &u, u_begin, u_data, u_end, u_next };
            const int r = cab_extract(b, n, &sink);
            free(b); while (u.nmore) free(u.more[--u.nmore]);
            if (u.tmp) { CloseHandle(u.h); DeleteFileW(u.tmp); free(u.tmp); u.tmp = NULL; }
            if (u.err) return u.err;
            if (r) return s_fail(s, wfmt(r == CAB_METHOD ? L"The cabinet %s is packed in a way that is not known here (Quantum)" : r == CAB_NEXT ? L"The cabinet %s goes on in another one that is not there" : L"The cabinet %s is damaged", cab));
        }
        from = last;
    }
    const int shortn = sum_int(s->db, 15, 0) & 1;
    for (int i = 0; i < s->nfile; i++) {                       /* files that lie beside the package */
        file_t *f = &s->file[i];
        if (f->need != 1) continue;
        if (packed && !(f->attr & 0x2000)) return s_fail(s, wfmt(L"The file %s is in none of the package's cabinets", f->key));
        if (ui_cancelled(s)) return ERROR_INSTALL_USEREXIT;
        const dir_t *d = s_dir(s, f->c->dir); const WCHAR *b = wcschr(f->name, '|'); WCHAR *sn = b && shortn ? wdn(f->name, (size_t)(b - f->name)) : wd(b ? b + 1 : f->name), *src = wfmt(L"%s%s", d ? d->src : L"", sn), *t = tmp_beside(f->dest, L"in"), *dir = wd(f->dest), *e = wcsrchr(dir, '\\');
        if (e) *e = 0;
        ui_text(f->dest);
        UINT r = do_mkdir(s->tx, dir);
        if (!r && !CopyFileW(src, t, FALSE)) r = GetLastError();
        if (r) r = s_fail(s, errmsg(L"The file cannot be copied", src, r)); else { SetFileAttributesW(t, FILE_ATTRIBUTE_NORMAL); r = put_file(s, f, t); }
        free(sn); free(src); free(t); free(dir);
        if (r) return r;
        ui_progress(++u.done, u.total);
    }
    return 0;
}

/* ==== custom actions ================================================================================ */
static __thread int g_guard;
static DWORD g_crash;
static LONG WINAPI ca_crash(EXCEPTION_POINTERS *x) { if (g_guard) { g_crash = x->ExceptionRecord->ExceptionCode; ExitThread(ERROR_INSTALL_FAILURE); } return EXCEPTION_CONTINUE_SEARCH; }
typedef struct { UINT (WINAPI *f)(MSIHANDLE); MSIHANDLE h; } ca_call;
static DWORD WINAPI ca_thread(void *p) { ca_call *c = p; g_guard = 1; const UINT r = c->f(c->h); g_guard = 0; return r; }
static int machine_of(const WCHAR *path) { uint8_t h[4096]; DWORD n = 0; HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); int r = 0; if (f == INVALID_HANDLE_VALUE) return 0; if (ReadFile(f, h, sizeof h, &n, NULL) && n > 64 && h[0] == 'M' && h[1] == 'Z') { const uint32_t o = cfb32(h + 60); if (o + 6 <= n) r = (int)cfb16(h + o + 4); } CloseHandle(f); return r; }
static UINT run_exe(session *s, const WCHAR *app, const WCHAR *cl, const WCHAR *cwd, int wait, int hide, DWORD *code)
{
    STARTUPINFOW si = { .cb = sizeof si }; PROCESS_INFORMATION pi; WCHAR *c = wd(cl);
    if (hide) { si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE; }
    *code = 0; mlog(L"Running: %s", cl);
    if (!CreateProcessW(app, c, NULL, NULL, FALSE, hide ? CREATE_NO_WINDOW : 0, NULL, cwd && cwd[0] && GetFileAttributesW(cwd) != INVALID_FILE_ATTRIBUTES ? cwd : NULL, &si, &pi)) { const DWORD e = GetLastError(); free(c); return e ? e : 1; }
    free(c);
    if (wait) { while (MsgWaitForMultipleObjects(1, &pi.hProcess, FALSE, 200, QS_ALLINPUT) != WAIT_OBJECT_0) ui_cancelled(s); GetExitCodeProcess(pi.hProcess, code); }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 0;
}
/* Packages made with the WiX Toolset 3 carry its helper DLL, for x64 packages too as a 32-bit one. What its actions do is
 * documented (WixUtilExtension); those that stand on their own are done here instead. 0: not one of them */
static int wix_action(session *s, const WCHAR *fn, const WCHAR *data, UINT *err)
{
    *err = 0;
    static const struct { const WCHAR *fn, *prop; } q[] = { { L"CAQuietExec", L"QtExecCmdLine" }, { L"CAQuietExec64", L"QtExec64CmdLine" }, { L"WixQuietExec", L"WixQuietExecCmdLine" }, { L"WixQuietExec64", L"WixQuietExec64CmdLine" }, { L"WixSilentExec", L"WixSilentExecCmdLine" }, { L"WixSilentExec64", L"WixSilentExec64CmdLine" } };
    for (unsigned i = 0; i < sizeof q / sizeof *q; i++) if (!wcscmp(fn, q[i].fn)) {
        const WCHAR *cl = data ? data : p_get(s, q[i].prop); DWORD code;
        if (!cl[0]) { *err = ERROR_INSTALL_FAILURE; return 1; }
        const UINT e = run_exe(s, NULL, cl, NULL, 1, 1, &code);
        if (e || code) { mlog(L"%s: %s", fn, e ? L"the command cannot be started" : L"the command failed"); mlog(L"   error %d, exit code %d", (int)e, (int)code); *err = ERROR_INSTALL_FAILURE; }
        return 1;
    }
    if (!wcscmp(fn, L"WixCheckRebootRequired")) return 1;     /* only WiX's own DLL would have asked for one */
    if (!wcscmp(fn, L"WixShellExec")) { const HINSTANCE h = ShellExecuteW(NULL, NULL, p_get(s, L"WixShellExecTarget"), NULL, NULL, SW_SHOWNORMAL); if ((INT_PTR)h <= 32) *err = ERROR_INSTALL_FAILURE; return 1; }
    if (!wcscmp(fn, L"WixExitEarlyWithSuccess")) { *err = ERROR_NO_MORE_ITEMS; return 1; }
    if (!wcscmp(fn, L"WixCloseApplications") || !wcscmp(fn, L"WixCloseApplicationsDeferred")) {
        db_table *t = db_get(&s->db->d, "WixCloseApplication");
        if (data) return 1;                                  /* the deferred half: everything is done in the immediate one */
        ROWS(t, r) {
            const WCHAR *target = w_cell(s->db, t, r, "Target"); const int at = w_int(s->db, t, r, "Attributes", 0); int n = 0;
            if (s_cond(s, w_cell(s->db, t, r, "Condition")) != 1) continue;
            WCHAR *tn = s_format(s, target, NULL); PROCESSENTRY32W pe = { .dwSize = sizeof pe }; HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            for (BOOL k = Process32FirstW(sn, &pe); k; k = Process32NextW(sn, &pe)) if (!_wcsicmp(pe.szExeFile, tn)) {
                n++;
                if (at & 5) for (HWND w = NULL; (w = FindWindowExW(NULL, w, NULL, NULL)); ) { DWORD pid; GetWindowThreadProcessId(w, &pid); if (pid == pe.th32ProcessID) PostMessageW(w, WM_CLOSE, 0, 0); }
                HANDLE h = OpenProcess(SYNCHRONIZE | (at & 0x20 ? PROCESS_TERMINATE : 0), FALSE, pe.th32ProcessID);
                if (h) { if (WaitForSingleObject(h, (DWORD)w_int(s->db, t, r, "Timeout", 5000)) == WAIT_OBJECT_0) n--; else if (at & 0x20) { TerminateProcess(h, (UINT)w_int(s->db, t, r, "TerminateExitCode", 0)); n--; } CloseHandle(h); }
            }
            CloseHandle(sn);
            const WCHAR *pr = w_cell(s->db, t, r, "Property"); if (pr[0] && n) { WCHAR b[12]; swprintf(b, 12, L"%d", n); p_set(s, pr, b); }
            if (n) mlog(L"%s is still running", tn);
            free(tn);
        }
        return 1;
    }
    return 0;
}
static UINT run_dll(session *s, const WCHAR *path, const WCHAR *fn, const WCHAR *data)
{
    UINT e;
    const int m = machine_of(path);
    if (m != 0x8664) {
        if (m == 0x14C && wix_action(s, fn, data, &e)) return e;
        return s_fail(s, wfmt(L"This package runs a function (%s) from %s, which Portals cannot run", fn, m == 0x14C ? L"a 32-bit DLL" : m == 0xAA64 ? L"an ARM DLL" : L"a file that is not a DLL"));
    }
    HMODULE h = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h) return s_fail(s, errmsg(L"The DLL of a custom action cannot be loaded", fn, GetLastError()));
    char *a = w2ad(fn, CP_ACP); ca_call c = { (UINT (WINAPI *)(MSIHANDLE))(void *)GetProcAddress(h, a), 0 }; free(a);
    if (!c.f) { FreeLibrary(h); return s_fail(s, wfmt(L"The DLL of a custom action has no function %s", fn)); }
    WCHAR *old = s->onlydata; if (data) s->onlydata = wd(data);        /* a deferred action sees this and the product's code, nothing else */
    static PVOID veh; if (!veh) veh = AddVectoredExceptionHandler(0, ca_crash);
    o_ref(s); c.h = h_new(&s->o); g_crash = 0;
    HANDLE t = CreateThread(NULL, 0, ca_thread, &c, 0, NULL); DWORD r = ERROR_INSTALL_FAILURE;
    if (t) { while (MsgWaitForMultipleObjects(1, &t, FALSE, 200, QS_ALLINPUT) != WAIT_OBJECT_0) ui_cancelled(s); GetExitCodeThread(t, &r); CloseHandle(t); }
    MSIHANDLE q = c.h; extern UINT WINAPI MsiCloseHandle(MSIHANDLE); MsiCloseHandle(q);
    if (data) { free(s->onlydata); s->onlydata = old; }
    if (g_crash) mlog(L"The custom action %s crashed", fn); else FreeLibrary(h);
    return r;
}
/* A folder that only administrators and the system can write to: what an elevated installation runs or keeps must not lie where any
 * program of the user can put something else in its place. There already: its permissions are set again. */
void lock_dir(const WCHAR *dir, int all_read)
{
    SECURITY_ATTRIBUTES a = { sizeof a, NULL, FALSE }; WCHAR *up = wd(dir), *c = wcsrchr(up, '\\');
    if (c && c - up > 3) { *c = 0; CreateDirectoryW(up, NULL); }
    free(up);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(all_read ? L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)" : L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &a.lpSecurityDescriptor, NULL)) {
        if (!CreateDirectoryW(dir, &a) && GetLastError() == ERROR_ALREADY_EXISTS) SetFileSecurityW(dir, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, a.lpSecurityDescriptor);
        LocalFree(a.lpSecurityDescriptor);
    } else CreateDirectoryW(dir, NULL);
}
static WCHAR g_tmp[MAX_PATH];
static const WCHAR *own_temp(void)                              /* a folder of our own below the temporary one, new for each run */
{
    WCHAR d[MAX_PATH];
    if (g_tmp[0]) return g_tmp;
    if (!GetTempPathW(MAX_PATH - 40, d)) wcscpy(d, L"C:\\TEMP\\");
    CreateDirectoryW(d, NULL);
    for (int i = 0; i < 1000; i++) {
        swprintf(g_tmp, MAX_PATH, L"%lsMSI%x%x", d, (unsigned)GetCurrentProcessId(), (unsigned)GetTickCount() + (unsigned)i);
        if (GetFileAttributesW(g_tmp) != INVALID_FILE_ATTRIBUTES) continue;
        if (is_admin()) lock_dir(g_tmp, 0); else CreateDirectoryW(g_tmp, NULL);
        if (GetFileAttributesW(g_tmp) != INVALID_FILE_ATTRIBUTES) break;
    }
    return wcscat(g_tmp, L"\\");
}
void own_temp_done(void) { if (g_tmp[0]) { g_tmp[wcslen(g_tmp) - 1] = 0; RemoveDirectoryW(g_tmp); g_tmp[0] = 0; } }
static WCHAR *unbinary(session *s, const WCHAR *key, const WCHAR *ext)          /* a row of the Binary table as a file */
{
    uint64_t n; uint8_t *b = w_binary(s->db, "Binary", key, &n); WCHAR *p; static LONG no;
    if (!b) return NULL;
    p = wfmt(L"%sMSI%x_%u%s", own_temp(), (unsigned)GetCurrentProcessId(), (unsigned)InterlockedIncrement(&no), ext);
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); DWORD w; int ok = h != INVALID_HANDLE_VALUE;
    if (ok) { ok = WriteFile(h, b, (DWORD)n, &w, NULL) && w == n; CloseHandle(h); }
    free(b);
    if (!ok) { free(p); return NULL; }
    return p;
}
/* one custom action, now. target: formatted already; data: CustomActionData of a deferred one */
static UINT ca_now(session *s, const WCHAR *name, int type, const WCHAR *src, const WCHAR *target, const WCHAR *data)
{
    const int k = type & 63, wait = (type & 0xC0) != 0xC0; UINT e = 0; DWORD code = 0;
    mlog(L"Custom action %s, type %d", name, type);
    if (k == 1 || k == 17) {
        WCHAR *p = NULL;
        if (k == 1) p = unbinary(s, src, L".dll"); else { file_t *f = s_file(s, src); if (f && f->dest) p = wd(f->dest); }
        e = p ? run_dll(s, p, target, data) : s_fail(s, wfmt(L"The DLL of the custom action %s is not in the package", name));
        if (p && k == 1) DeleteFileW(p);
        free(p);
    } else if (k == 2 || k == 18 || k == 34 || k == 50) {
        WCHAR *p = NULL, *cl = NULL, *cwd = NULL;
        if (k == 2) p = unbinary(s, src, L".exe"); else if (k == 18) { file_t *f = s_file(s, src); if (f && f->dest) p = wd(f->dest); } else if (k == 50) p = wd(p_get(s, src));
        if (k == 34) { const dir_t *d = src[0] ? s_dir(s, src) : NULL; cl = wd(target); cwd = wd(d && d->path ? d->path : src[0] ? p_get(s, src) : L""); }
        else if (p && p[0]) cl = wfmt(L"\"%s\"%s%s", p, target[0] ? L" " : L"", target);
        if (!cl) e = s_fail(s, wfmt(L"The program of the custom action %s is not there", name));
        else {
            e = run_exe(s, k == 34 ? NULL : p, cl, cwd, wait, 0, &code);
            if (e) { const int m = p ? machine_of(p) : 0; e = s_fail(s, m == 0x14C ? wfmt(L"This package runs a 32-bit program (custom action %s), which Portals cannot run", name) : errmsg(L"A program that the package runs cannot be started", cl, e)); }
            else if (wait && code) { mlog(L"The program of %s ended with code %d", name, (int)code); e = s_fail(s, wfmt(L"A program that the package runs failed (%s, exit code %d)", name, (int)code)); }
        }
        if (p && k == 2 && wait) DeleteFileW(p);
        free(p); free(cl); free(cwd);
    } else if (k == 19) e = s_fail(s, wd(target));
    else if (k == 35 || k == 51) { if (k == 35) e = s_set_dir(s, src, target); else p_set(s, src, target); }
    else e = s_fail(s, wfmt(L"The custom action %s is %s, which is not supported", name, k == 5 || k == 21 || k == 37 || k == 53 ? L"a JScript" : k == 6 || k == 22 || k == 38 || k == 54 ? L"a VBScript" : k == 7 || k == 23 || k == 39 ? L"an installation within the installation" : L"of an unknown kind"));
    if (e && e != ERROR_NO_MORE_ITEMS && type & 0x40) { mlog(L"The failure of %s is not to stop the installation", name); free(s->errtext); s->errtext = NULL; e = 0; }
    return e;
}
UINT custom_action(session *s, const WCHAR *name, int type, const WCHAR *src, const WCHAR *target)
{
    WCHAR *t = s_format(s, target, NULL); UINT e;
    if (type & 0x400) {                                      /* deferred: into the script, with the property of its name as its data */
        if (!s->inscript) { free(t); return s_fail(s, wfmt(L"The custom action %s must be between InstallInitialize and InstallFinalize", name)); }
        op *o = op_new(O_CA, name, src); o->c = t; o->d = wd(p_get(s, name)); o->n = type; o_ref(s); o->s = s;
        return queue(s, o);
    }
    e = ca_now(s, name, type, src, t, NULL);
    free(t);
    return e;
}

/* ==== shortcuts ==================================================================================== */
static UINT do_link(session *s, const op *o)                   /* a: file, b: target, c: arguments, d: description, e: icon, data: folder to start in, n: icon number, flags: show */
{
    IShellLinkW *l = NULL; IPersistFile *p = NULL; WCHAR *t = tmp_beside(o->a, L"ln"), *dir = wd(o->a), *x = wcsrchr(dir, '\\');
    if (x) *x = 0;
    UINT e = do_mkdir(s->tx, dir); free(dir);
    const HRESULT ci = CoInitialize(NULL);
    HRESULT h = e ? S_OK : CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&l);
    if (l) {
        l->lpVtbl->SetPath(l, o->b); if (o->c[0]) l->lpVtbl->SetArguments(l, o->c); if (o->d[0]) l->lpVtbl->SetDescription(l, o->d);
        if (o->e[0]) l->lpVtbl->SetIconLocation(l, o->e, o->n);
        if (o->data) l->lpVtbl->SetWorkingDirectory(l, (WCHAR *)o->data);
        if (o->flags) l->lpVtbl->SetShowCmd(l, o->flags);
        h = l->lpVtbl->QueryInterface(l, &IID_IPersistFile, (void **)&p);
        if (p) { h = p->lpVtbl->Save(p, t, TRUE); p->lpVtbl->Release(p); }
        l->lpVtbl->Release(l);
    }
    if (SUCCEEDED(ci)) CoUninitialize();
    if (!e && FAILED(h)) e = (UINT)h;
    if (!e) e = do_put(s, t, o->a);
    if (e) { DeleteFileW(t); e = s_fail(s, errmsg(L"The shortcut cannot be made", o->a, e)); }
    free(t);
    return e;
}

/* ==== services ========================================================================================= */
static UINT svc_wait(SC_HANDLE h, DWORD want) { SERVICE_STATUS st; for (int i = 0; i < 300; i++) { if (!QueryServiceStatus(h, &st)) return GetLastError(); if (st.dwCurrentState == want) return 0; Sleep(100); } return ERROR_SERVICE_REQUEST_TIMEOUT; }
static UINT do_svcctl(session *s, const WCHAR *name, int ev, int wait, const WCHAR *args)      /* ev: 1 start, 2 stop, 8 delete */
{
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), h = m ? OpenServiceW(m, name, SERVICE_ALL_ACCESS) : NULL; UINT e = 0; SERVICE_STATUS st;
    if (!h) { e = GetLastError(); if (m) CloseServiceHandle(m); return ev == 1 ? s_fail(s, errmsg(L"The service cannot be started", name, e)) : 0; }
    (void)args;
    if (ev == 1) { if (!StartServiceW(h, 0, NULL) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) e = GetLastError(); else if (wait) e = svc_wait(h, SERVICE_RUNNING); op *u = op_new(U_SVC, name, NULL); u->n = 2; push(s->tx, u); if (e) e = s_fail(s, errmsg(L"The service cannot be started", name, e)); }
    else {
        const int ran = QueryServiceStatus(h, &st) && st.dwCurrentState != SERVICE_STOPPED;
        if (ran && ControlService(h, SERVICE_CONTROL_STOP, &st)) { svc_wait(h, SERVICE_STOPPED); op *u = op_new(U_SVC, name, NULL); u->n = 1; push(s->tx, u); }
        if (ev == 8) {
            DWORD z = 0; QueryServiceConfigW(h, NULL, 0, &z); QUERY_SERVICE_CONFIGW *q = malloc(z ? z : 1);
            if (q && QueryServiceConfigW(h, q, z, &z)) { op *u = op_new(U_SVC, name, q->lpBinaryPathName); u->c = wd(q->lpDisplayName); u->d = wd(q->lpServiceStartName); u->n = 9; u->type = q->dwStartType; u->flags = (int)q->dwServiceType; push(s->tx, u); }
            free(q);
            if (!DeleteService(h) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) e = s_fail(s, errmsg(L"The service cannot be removed", name, GetLastError()));
        }
    }
    CloseServiceHandle(h); CloseServiceHandle(m);
    return e;
}
static UINT do_svc(session *s, const op *o)
{
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE); UINT e = m ? 0 : GetLastError();
    if (m) {
        SC_HANDLE h = CreateServiceW(m, o->a, o->c[0] ? o->c : o->a, SERVICE_ALL_ACCESS, (DWORD)o->flags, o->type, (DWORD)o->n & 3, o->b, NULL, NULL, NULL, o->d[0] ? o->d : NULL, NULL);
        if (!h && GetLastError() == ERROR_SERVICE_EXISTS) { h = OpenServiceW(m, o->a, SERVICE_ALL_ACCESS); if (h && !ChangeServiceConfigW(h, (DWORD)o->flags, o->type, (DWORD)o->n & 3, o->b, NULL, NULL, NULL, o->d[0] ? o->d : NULL, NULL, o->c[0] ? o->c : NULL)) e = GetLastError(); }
        else if (h) { op *u = op_new(U_SVC, o->a, NULL); u->n = 8; push(s->tx, u); }
        if (!h) e = GetLastError(); else { if (o->e && o->e[0]) { SERVICE_DESCRIPTIONW d = { o->e }; ChangeServiceConfig2W(h, SERVICE_CONFIG_DESCRIPTION, &d); } CloseServiceHandle(h); }
        CloseServiceHandle(m);
    }
    return e ? s_fail(s, errmsg(L"The service cannot be installed", o->a, e)) : 0;
}

/* ==== running the script, undoing it ========================================================================== */
static UINT ini_edit(session *s, const op *o)                  /* a: file, b: section, c: key, d: value; n: 0 add line, 1 create line, 3 add tag, 2 remove line, 4 remove tag */
{
    WCHAR *t = tmp_beside(o->a, L"in"), *dir = wd(o->a), *x = wcsrchr(dir, '\\'), *old = calloc(8192, 2), *nw = NULL;
    if (x) *x = 0;
    UINT e = o->n == 2 || o->n == 4 ? 0 : do_mkdir(s->tx, dir);
    const int there = GetFileAttributesW(o->a) != INVALID_FILE_ATTRIBUTES;
    if (!there && (o->n == 2 || o->n == 4)) { free(t); free(dir); free(old); return 0; }
    if (!e && there && !CopyFileW(o->a, t, FALSE)) e = GetLastError();
    if (!e) {
        GetPrivateProfileStringW(o->b, o->c, L"", old, 8191, o->a);
        if (o->n == 1 && old[0]) nw = wd(old); else if (o->n == 3 && old[0]) nw = wcsstr(old, o->d) ? wd(old) : wfmt(L"%s,%s", old, o->d);
        else if (o->n == 4) { WCHAR *p = wcsstr(old, o->d); if (p && o->d[0]) { size_t k = wcslen(o->d); if (p[k] == ',') k++; else if (p > old && p[-1] == ',') { p--; k++; } memmove(p, p + k, (wcslen(p + k) + 1) * 2); } nw = old[0] ? wd(old) : NULL; }
        else if (o->n != 2) nw = wd(o->d);
        if (!WritePrivateProfileStringW(o->b, o->c, nw, t)) e = GetLastError();
        WritePrivateProfileStringW(NULL, NULL, NULL, t);
        if (!e && o->n >= 2 && o->n != 3) { WCHAR left[64]; if (!GetPrivateProfileSectionW(o->b, left, 64, t)) WritePrivateProfileStringW(o->b, NULL, NULL, t); }
    }
    if (!e) e = do_put(s, t, o->a);
    if (e) { DeleteFileW(t); e = s_fail(s, errmsg(L"The settings file cannot be changed", o->a, e)); }
    free(t); free(dir); free(old); free(nw);
    return e;
}
static UINT env_edit(session *s, const op *o)                  /* a: name, b: value ("\1" stands where the old one goes), n: 1 set, 2 remove, 3 only if not there; flags: machine */
{
    HKEY root = o->flags ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, h; const WCHAR *key = o->flags ? L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment" : L"Environment"; DWORD type = REG_EXPAND_SZ, z = 65534; WCHAR *old = calloc(33000, 2), *nw = NULL; int had = 0; UINT e = 0;
    if (!RegOpenKeyExW(root, key, 0, KEY_READ, &h)) { had = !RegQueryValueExW(h, o->a, NULL, &type, (BYTE *)old, &z); RegCloseKey(h); }
    WCHAR *m = wcschr(o->b, 1), *mine = m ? (m == o->b ? wd(m + 1) : wdn(o->b, (size_t)(m - o->b))) : wd(o->b);      /* our part, with the separator */
    WCHAR *p = m && mine[0] ? wcsstr(old, mine) : NULL;
    if (o->n == 2) {
        if (m) { if (p) memmove(p, p + wcslen(mine), (wcslen(p + wcslen(mine)) + 1) * 2); else { const size_t k = wcslen(mine); WCHAR *core = m == o->b ? wd(mine + 1) : wdn(mine, k ? k - 1 : 0); if (!wcscmp(old, core)) old[0] = 0; free(core); } if (old[0]) nw = wd(old); }
        else if (wcscmp(old, o->b) && o->b[0]) nw = wd(old);
        if (had) e = nw ? do_regset(s->tx, root, key, o->a, type, (BYTE *)nw, (DWORD)(wcslen(nw) + 1) * 2) : do_regdel(s->tx, root, key, o->a);
    } else if (!(o->n == 3 && had) && !p) {
        if (m) { WCHAR *a = wdn(o->b, (size_t)(m - o->b)); if (old[0]) nw = wfmt(L"%s%s%s", a, old, m + 1); else { nw = wfmt(L"%s%s", a, m + 1); const size_t k = wcslen(nw); if (m == o->b) memmove(nw, nw + 1, k * 2); else if (k) nw[k - 1] = 0; } free(a); } else nw = wd(o->b);
        e = do_regset(s->tx, root, key, o->a, had ? type : wcschr(nw, '%') ? REG_EXPAND_SZ : REG_SZ, (BYTE *)nw, (DWORD)(wcslen(nw) + 1) * 2);
    }
    if (!e) SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment");
    free(old); free(nw); free(mine);
    return e ? s_fail(s, errmsg(L"The environment variable cannot be set", o->a, e)) : 0;
}
static UINT exec(session *s, op *o)
{
    UINT e = 0;
    switch (o->k) {
    case O_DIR: if ((e = do_mkdir(s->tx, o->a))) e = s_fail(s, errmsg(L"The folder cannot be made", o->a, e)); break;
    case O_FILES: e = do_files(s); break;
    case O_DEL: ui_text(o->a); if ((e = do_delete(s, o->a))) e = s_fail(s, errmsg(L"The file cannot be removed", o->a, e)); break;
    case O_RMDIR: { WCHAR *p = wd(o->a); size_t n = wcslen(p); while (n > 3 && p[n - 1] == '\\') p[--n] = 0; if (n > 3 && RemoveDirectoryW(p)) { op *u = op_new(U_RMDIR, p, NULL); u->n = 1; push(s->tx, u); } free(p); break; }          /* only if it is empty */
    case O_REG: if ((e = do_regset(s->tx, o->root, o->a, o->b, o->type, o->data, o->len))) e = s_fail(s, errmsg(L"The registry key cannot be written", o->a, e)); break;
    case O_REGDEL: do_regdel(s->tx, o->root, o->a, o->b); prune(s->tx, o->root, o->a); break;
    case O_REGTREE: if ((e = do_regtree(s->tx, o->root, o->a, 0))) e = s_fail(s, errmsg(L"The registry key cannot be removed", o->a, e)); break;
    case O_LNK: e = do_link(s, o); break;
    case O_COPY: case O_MOVE: {
        WCHAR *t = tmp_beside(o->b, L"cp"), *dir = wd(o->b), *x = wcsrchr(dir, '\\'); if (x) *x = 0;
        e = do_mkdir(s->tx, dir);
        if (!e && !CopyFileW(o->a, t, FALSE)) e = GetLastError();
        if (!e) { SetFileAttributesW(t, FILE_ATTRIBUTE_NORMAL); e = do_put(s, t, o->b); }
        if (!e && o->k == O_MOVE) e = do_delete(s, o->a);
        if (e) { DeleteFileW(t); e = o->flags ? 0 : s_fail(s, errmsg(L"The file cannot be copied", o->a, e)); }              /* flags: it need not be there */
        free(t); free(dir); break;
    }
    case O_CA:
        if (o->n & 0x100 || o->n & 0x200) {                   /* rollback, commit: put aside */
            op *u = op_new(U_CA, o->a, o->b); u->c = wd(o->c); u->d = wd(o->d); u->n = o->n; o_ref(o->s); u->s = o->s;
            if (o->n & 0x100) push(s->tx, u); else { op **q = &s->tx->commit; while (*q) q = &(*q)->next; *q = u; }
        } else { ui_action(o->s, o->a); e = ca_now(o->s, o->a, o->n, o->b, o->c, o->d); if (e && o->s != s && o->s->errtext && !s->errtext) s->errtext = wd(o->s->errtext); }
        break;
    case O_INI: e = ini_edit(s, o); break;
    case O_ENV: e = env_edit(s, o); break;
    case O_SVC: e = do_svc(s, o); break;
    case O_SVCCTL: e = do_svcctl(s, o->a, o->n, o->flags, o->b ? o->b : L""); break;
    case O_NESTED: { extern UINT remove_nested(session *, const WCHAR *); e = remove_nested(s, o->a); break; }
    }
    return e;
}
UINT tx_run(session *s)
{
    txn *t = s->tx; UINT e = 0;
    while (t && t->head && !e) {
        op *o = t->head; t->head = o->next; if (!t->head) t->tail = &t->head; o->next = NULL;
        session *w = o->s && o->k != O_CA ? o->s : s;
        if (ui_cancelled(s)) e = ERROR_INSTALL_USEREXIT; else e = exec(w, o);
        if (w != s) { if (w->reboot) s->reboot = 1; if (e && w->errtext && !s->errtext) s->errtext = wd(w->errtext); }
        op_free(o); t->done++;
        if (!s->nested) ui_progress(t->done, t->total);
    }
    return e;
}
void tx_rollback(session *s)
{
    txn *t = s->tx;
    if (!t) return;
    mlog(L"Rolling back"); ui_text(L"Undoing the changes...");
    op_free(t->head); t->head = NULL; t->tail = &t->head;
    while (t->undo) {
        op *u = t->undo; t->undo = u->next; u->next = NULL; HKEY h;
        switch (u->k) {
        case U_FILE: SetFileAttributesW(u->a, FILE_ATTRIBUTE_NORMAL); DeleteFileW(u->a); if (u->b) { if (!MoveFileExW(u->b, u->a, MOVEFILE_REPLACE_EXISTING)) mlog(L"%s cannot be put back; it is %s", u->a, u->b); else if (u->type != INVALID_FILE_ATTRIBUTES) SetFileAttributesW(u->a, u->type); } break;
        case U_RMDIR: if (u->n) CreateDirectoryW(u->a, NULL); else RemoveDirectoryW(u->a); break;
        case U_REG: if (u->flags == 2) { if (!RegCreateKeyExW(u->root, u->a, 0, NULL, 0, KEY_WRITE, NULL, &h, NULL)) RegCloseKey(h); } else if (!RegCreateKeyExW(u->root, u->a, 0, NULL, 0, KEY_WRITE, NULL, &h, NULL)) { if (u->flags) RegDeleteValueW(h, u->b); else RegSetValueExW(h, u->b, 0, u->type, u->data, u->len); RegCloseKey(h); } break;
        case U_REGKEY: { txn x; memset(&x, 0, sizeof x); x.tail = &x.head; do_regtree(&x, u->root, u->a, 0); op_free(x.undo); break; }
        case U_CA: ca_now(u->s, u->a, u->n | 0x40, u->b, u->c, u->d); break;
        case U_SVC: { txn x, *k = s->tx; memset(&x, 0, sizeof x); x.tail = &x.head; s->tx = &x; WCHAR *et = s->errtext; s->errtext = NULL;
            if (u->n == 9) { op q; memset(&q, 0, sizeof q); q.a = u->a; q.b = u->b; q.c = u->c; q.d = u->d; q.type = u->type; q.flags = u->flags; q.n = 1; do_svc(s, &q); } else do_svcctl(s, u->a, u->n, 0, L"");
            wset(&s->errtext, et); op_free(x.undo); s->tx = k; break; }
        }
        op_free(u);
    }
    op_free(t->commit); t->commit = NULL;
}
void tx_commit(session *s)
{
    txn *t = s->tx;
    if (!t) return;
    while (t->commit) { op *c = t->commit; t->commit = c->next; c->next = NULL; ca_now(c->s, c->a, c->n, c->b, c->c, c->d); op_free(c); }
    for (op *u = t->undo; u; u = u->next) if (u->k == U_FILE && u->b && !DeleteFileW(u->b)) { SetFileAttributesW(u->b, FILE_ATTRIBUTE_HIDDEN); if (is_admin()) MoveFileExW(u->b, NULL, MOVEFILE_DELAY_UNTIL_REBOOT); }
    op_free(t->undo); t->undo = NULL;
}

/* the undo list of a product that was removed within this installation goes on top of ours, so that a later failure brings it back too */
void tx_join(txn *t, txn *q) { op **e = &q->undo; while (*e) e = &(*e)->next; *e = t->undo; t->undo = q->undo; q->undo = NULL; op **c = &t->commit; while (*c) c = &(*c)->next; *c = q->commit; q->commit = NULL; tx_free(q); }

/* ==== the standard actions ======================================================================================= */
UINT a_nothing(session *s) { (void)s; return 0; }
#define EACHC(t, r, c) ROWS(t, r) for (comp_t *c = s_comp(s, w_cell(s->db, t, r, "Component_")), *c##_1 = c; c##_1; c##_1 = NULL) if (c)
#define T(n) db_get(&s->db->d, n)
#define W(t, r, c) w_cell(s->db, t, r, c)
static int going(const comp_t *c) { return c->act == ST_ABSENT && c->on != 2 && !(c->attr & 0x10); }      /* its things are taken away (2: others still use it; 0x10 permanent) */

static UINT a_launch(session *s) { db_table *t = T("LaunchCondition"); ROWS(t, r) if (s_cond(s, W(t, r, "Condition")) == 0) { WCHAR *m = s_format(s, W(t, r, "Description"), NULL); const UINT e = s_fail(s, m); return e; } return 0; }
static WCHAR *reg_str(HKEY root, const WCHAR *key, const WCHAR *name, int prefix)
{
    HKEY h; DWORD type, z = 0; WCHAR *r = NULL;
    if (RegOpenKeyExW(root, key, 0, KEY_READ, &h)) return NULL;
    if (!RegQueryValueExW(h, name && name[0] ? name : NULL, NULL, &type, NULL, &z)) {
        BYTE *b = calloc(z + 4, 1);
        if (b && !RegQueryValueExW(h, name && name[0] ? name : NULL, NULL, &type, b, &z)) {
            if (type == REG_DWORD) r = wfmt(prefix ? L"#%d" : L"%d", *(int *)b);
            else if (type == REG_EXPAND_SZ) { WCHAR *x = calloc(33000, 2); ExpandEnvironmentStringsW((WCHAR *)b, x, 32999); r = prefix ? wfmt(L"#%%%s", (WCHAR *)b) : wd(x); if (prefix) wset(&r, wd(x)); free(x); }
            else if (type == REG_SZ) r = prefix && ((WCHAR *)b)[0] == '#' ? wfmt(L"#%s", (WCHAR *)b) : wd((WCHAR *)b);
            else if (type == REG_BINARY) { sbuf o = { 0 }; WCHAR t[4]; sb_puts(&o, L"#x"); for (DWORD i = 0; i < z && i < 4096; i++) { swprintf(t, 4, L"%02X", b[i]); sb_puts(&o, t); } r = o.s; }
        }
        free(b);
    }
    RegCloseKey(h);
    return r;
}
static HKEY root_of(session *s, int r, const WCHAR **pre) { *pre = L""; if (r == 0) { *pre = L"Software\\Classes\\"; return s->machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER; } return r == -1 ? s->machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER : r == 1 ? HKEY_CURRENT_USER : r == 3 ? HKEY_USERS : HKEY_LOCAL_MACHINE; }
/* AppSearch: the first signature of a property that is found gives its value */
static WCHAR *in_dir(session *s, const WCHAR *path, const WCHAR *sig)        /* the file of a signature in a folder; without a file: the folder */
{
    db_table *t = T("Signature"); uint32_t *r = w_find(s->db, t, sig); WCHAR *d = wd(path); size_t n = wcslen(d);
    while (n && d[n - 1] == '\\') d[--n] = 0;
    if (!r) { const DWORD a = GetFileAttributesW(d); if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) { wset(&d, wfmt(L"%s\\", d)); return d; } free(d); return NULL; }
    const WCHAR *f = W(t, r, "FileName"), *b = wcschr(f, '|'); if (b) f = b + 1;
    WCHAR *p = wfmt(L"%s\\%s", d, f); free(d);
    if (!safe_name(f) || GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) { free(p); return NULL; }
    const WCHAR *lo = W(t, r, "MinVersion"), *hi = W(t, r, "MaxVersion");
    if (lo[0] || hi[0]) { WCHAR v[64]; extern int file_version(const WCHAR *, WCHAR *); extern int ver_cmp(const WCHAR *, const WCHAR *); if (!file_version(p, v) || (lo[0] && ver_cmp(v, lo) < 0) || (hi[0] && ver_cmp(v, hi) > 0)) { free(p); return NULL; } }
    return p;
}
static WCHAR *find_sig(session *s, const WCHAR *sig, int depth);
static WCHAR *deep(session *s, const WCHAR *dir, const WCHAR *sig, int lvl)
{
    WCHAR *r = in_dir(s, dir, sig); if (r || lvl <= 0) return r;
    WCHAR *q = wfmt(L"%s%s*", dir, dir[0] && dir[wcslen(dir) - 1] == '\\' ? L"" : L"\\"); WIN32_FIND_DATAW f; HANDLE h = FindFirstFileW(q, &f);
    if (h != INVALID_HANDLE_VALUE) { do if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY && f.cFileName[0] != '.') { WCHAR *d = wdn(q, wcslen(q) - 1), *e = wfmt(L"%s%s", d, f.cFileName); r = deep(s, e, sig, lvl - 1); free(d); free(e); } while (!r && FindNextFileW(h, &f)); FindClose(h); }
    free(q);
    return r;
}
static WCHAR *find_sig(session *s, const WCHAR *sig, int depth)
{
    db_table *t; uint32_t *r; WCHAR *v = NULL;
    if (depth > 10) return NULL;
    if ((t = T("CompLocator")) && (r = w_find(s->db, t, sig))) { extern WCHAR *comp_path(const WCHAR *, const WCHAR *); v = comp_path(W(t, r, "ComponentId"), NULL); if (v && w_int(s->db, t, r, "Type", 1) == 0) { WCHAR *e = wcsrchr(v, '\\'); if (e) e[1] = 0; } if (v) return v; }
    if ((t = T("RegLocator")) && (r = w_find(s->db, t, sig))) {
        const int type = w_int(s->db, t, r, "Type", 1) & 15; const WCHAR *pre; HKEY root = root_of(s, w_int(s->db, t, r, "Root", 2), &pre); WCHAR *k0 = s_format(s, W(t, r, "Key"), NULL), *k = key32(root, wfmt(L"%s%s", pre, k0), w_int(s->db, t, r, "Type", 1) & 16), *n = s_format(s, W(t, r, "Name"), NULL);
        v = reg_str(root, k, n, type == 2); free(k0); free(k); free(n);
        if (v && type != 2) {                                 /* a folder (0) or a file (1) named by the value */
            WCHAR *p = v[0] == '"' ? wd(v + 1) : wd(v), *e; if (v[0] == '"' && (e = wcschr(p, '"'))) *e = 0;
            free(v); v = type == 1 && !w_find(s->db, T("Signature"), sig) ? (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES ? wd(p) : NULL) : NULL;
            if (!v) { if (type == 1 && (e = wcsrchr(p, '\\'))) *e = 0; v = in_dir(s, p, sig); }
            free(p);
        }
        if (v) return v;
    }
    if ((t = T("IniLocator")) && (r = w_find(s->db, t, sig))) { WCHAR b[2048] = L""; const WCHAR *f = W(t, r, "FileName"), *q = wcschr(f, '|'); GetPrivateProfileStringW(W(t, r, "Section"), W(t, r, "Key"), L"", b, 2048, q ? q + 1 : f); if (b[0]) return w_int(s->db, t, r, "Type", 1) == 2 ? wd(b) : in_dir(s, b, sig); }
    t = T("DrLocator");
    ROWS(t, q) if (!wcscmp(W(t, q, "Signature_"), sig)) {
        const WCHAR *par = W(t, q, "Parent"); WCHAR *path = s_format(s, W(t, q, "Path"), NULL), *base = par[0] ? find_sig(s, par, depth + 1) : NULL;
        if (par[0] && !base) { free(path); continue; }
        if (base) { WCHAR *e = wcsrchr(base, '\\'); if (e && e[1]) e[1] = 0; wset(&path, wfmt(L"%s%s", base, path)); free(base); }
        if (path[0]) v = deep(s, path, sig, w_int(s->db, t, q, "Depth", 0)); else for (WCHAR d = 'C'; d <= 'Z' && !v; d++) { WCHAR x[4] = { d, ':', '\\', 0 }; if (GetDriveTypeW(x) == DRIVE_FIXED) v = deep(s, x, sig, w_int(s->db, t, q, "Depth", 0)); }
        free(path);
        if (v) return v;
    }
    return NULL;
}
static UINT a_appsearch(session *s) { db_table *t = T("AppSearch"); ROWS(t, r) { const WCHAR *p = W(t, r, "Property"); WCHAR *v = find_sig(s, W(t, r, "Signature_"), 0); if (v && v[0]) { p_set(s, p, v); mlog(L"AppSearch: %s = %s", p, v); } free(v); } return 0; }
static UINT a_related(session *s)                              /* FindRelatedProducts */
{
    db_table *t = T("Upgrade"); extern int related(const WCHAR *up, int i, WCHAR code[40]); extern int ver_cmp(const WCHAR *, const WCHAR *);
    if (s->installed) return 0;                                /* only for a first installation */
    ROWS(t, r) {
        const int at = w_int(s->db, t, r, "Attributes", 0); const WCHAR *lo = W(t, r, "VersionMin"), *hi = W(t, r, "VersionMax"), *ap = W(t, r, "ActionProperty"); WCHAR code[40];
        for (int i = 0; related(W(t, r, "UpgradeCode"), i, code); i++) {
            WCHAR *v = product_info(code, L"DisplayVersion"); int in = v != NULL;
            if (in && lo[0]) { const int k = ver_cmp(v, lo); in = at & 0x100 ? k >= 0 : k > 0; }
            if (in && hi[0]) { const int k = ver_cmp(v, hi); in = at & 0x200 ? k <= 0 : k < 0; }
            free(v);
            if (!in || !_wcsicmp(code, s->code)) continue;
            const WCHAR *o = p_get(s, ap); WCHAR *n = wfmt(L"%s%s%s", o, o[0] ? L";" : L"", code); if (!wcsstr(o, code)) p_set(s, ap, n); free(n);
            mlog(L"FindRelatedProducts: %s in %s", code, ap);
        }
    }
    return 0;
}
static UINT a_removeold(session *s)                            /* RemoveExistingProducts */
{
    db_table *t = T("Upgrade");
    if (s->installed) return 0;
    ROWS(t, r) {
        const int at = w_int(s->db, t, r, "Attributes", 0);
        if (at & 2) continue;                                /* msidbUpgradeAttributesOnlyDetect */
        const WCHAR *p = p_get(s, W(t, r, "ActionProperty"));
        while (*p) { const WCHAR *e = wcschr(p, ';'); WCHAR *c = wdn(p, e ? (size_t)(e - p) : wcslen(p)); if (c[0] == '{') { op *o = op_new(O_NESTED, c, NULL); const UINT x = queue(s, o); if (x) { free(c); return at & 4 ? 0 : x; } } free(c); p = e ? e + 1 : L""; }
    }
    return 0;
}
static UINT a_validate(session *s)                             /* InstallValidate: decided now; is there room? */
{
    unsigned long long need = 0;
    if (!s->costed) return s_fail(s, wd(L"The package installs without having worked out where"));
    s_select(s);
    for (int i = 0; i < s->ncomp; i++) { comp_t *c = &s->comp[i]; if (c->act == ST_ABSENT && c->guid[0]) { extern int comp_clients(const WCHAR *, int); if (comp_clients(c->guid, s->machine) > 1) c->on = 2; } }
    for (int i = 0; i < s->nfile; i++) if (s->file[i].c->act == ST_LOCAL) need += s->file[i].size;
    ULARGE_INTEGER fr; const WCHAR *td = p_get(s, L"TARGETDIR"); WCHAR root[4] = { td[0] ? td[0] : 'C', ':', '\\', 0 };
    for (int i = 0; i < s->nfile; i++) if (s->file[i].c->act == ST_LOCAL && s->file[i].dest) { root[0] = s->file[i].dest[0]; break; }
    if (need && GetDiskFreeSpaceExW(root, &fr, NULL, NULL) && fr.QuadPart < need) return s_fail(s, wfmt(L"There is not enough room on drive %s (%u MB are needed)", root, (unsigned)(need >> 20) + 1));
    return 0;
}
static UINT a_init(session *s) { s->inscript = 1; if (!s->tx) { s->tx = tx_new(); s->own_tx = 1; } s->tx->total++; s->tx->done++; return 0; }
static UINT a_execute(session *s) { return tx_run(s); }
extern UINT unpublish(session *s);
static UINT a_final(session *s) { UINT e = 0; if (s->uninstalling) e = unpublish(s); if (!e) e = tx_run(s); if (!e && s->own_tx) tx_commit(s); s->inscript = 0; return e; }
/* ---- files ---- */
int ver_cmp(const WCHAR *a, const WCHAR *b) { for (int i = 0; i < 4; i++) { const long x = wcstol(a, (WCHAR **)&a, 10), y = wcstol(b, (WCHAR **)&b, 10); if (x != y) return x < y ? -1 : 1; if (*a == '.') a++; if (*b == '.') b++; } return 0; }
int file_version(const WCHAR *p, WCHAR *o)
{
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL); char mz[2] = ""; DWORD got = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ReadFile(h, mz, 2, &got, NULL); CloseHandle(h);
    if (got != 2 || mz[0] != 'M' || mz[1] != 'Z') return 0;          /* not a program: it has no version */
    typedef DWORD (WINAPI *sz)(const WCHAR *, DWORD *); typedef BOOL (WINAPI *gi)(const WCHAR *, DWORD, DWORD, void *), (WINAPI *qv)(const void *, const WCHAR *, void **, UINT *);
    static HMODULE m; if (!m) m = LoadLibraryW(L"version.dll");
    sz s = (sz)(void *)GetProcAddress(m, "GetFileVersionInfoSizeW"); gi g = (gi)(void *)GetProcAddress(m, "GetFileVersionInfoW"); qv q = (qv)(void *)GetProcAddress(m, "VerQueryValueW"); DWORD z, d; VS_FIXEDFILEINFO *f; UINT n; int r = 0;
    if (!s || !g || !q || !(z = s(p, &d))) return 0;
    void *b = malloc(z);
    if (b && g(p, 0, z, b) && q(b, L"\\", (void **)&f, &n) && n >= sizeof *f) { swprintf(o, 64, L"%u.%u.%u.%u", (unsigned)f->dwFileVersionMS >> 16, (unsigned)f->dwFileVersionMS & 0xFFFF, (unsigned)f->dwFileVersionLS >> 16, (unsigned)f->dwFileVersionLS & 0xFFFF); r = 1; }
    free(b);
    return r;
}
static int wanted(session *s, const file_t *f)                 /* the documented rules: a higher version stays, a file that was changed by hand stays */
{
    WCHAR v[64]; const DWORD at = GetFileAttributesW(f->dest); const WCHAR *mode = p_get(s, L"REINSTALLMODE");
    if (at == INVALID_FILE_ATTRIBUTES || f->c->attr & 0x80000000 || wcschr(mode, 'a')) return 1;
    if (f->c->attr & 0x80) return 0;                            /* msidbComponentAttributesNeverOverwrite */
    const int has = file_version(f->dest, v), new_ = f->ver[0] && iswdigit(f->ver[0]);
    if (has && new_) { const int k = ver_cmp(v, f->ver); return k < 0 || (k == 0 && (wcschr(mode, 'e') || s->installed)); }
    if (has) return 0;
    if (new_) return 1;
    WIN32_FILE_ATTRIBUTE_DATA d; if (!GetFileAttributesExW(f->dest, GetFileExInfoStandard, &d)) return 1;
    return !(CompareFileTime(&d.ftLastWriteTime, &d.ftCreationTime) > 0);
}
static UINT a_files(session *s)
{
    int n = 0;
    for (int i = 0; i < s->nfile; i++) { file_t *f = &s->file[i]; f->need = f->c->act == ST_LOCAL && f->dest ? wanted(s, f) : 0; if (f->need) n++; else if (f->c->act == ST_LOCAL) mlog(L"%s stays as it is", f->dest); }
    if (!n) return 0;
    op *o = op_new(O_FILES, NULL, NULL); o_ref(s); o->s = s;
    return queue(s, o);
}
static UINT del(session *s, const WCHAR *p) { return queue(s, op_new(O_DEL, p, NULL)); }
static UINT rmdirs(session *s, const WCHAR *key)               /* the folder and, upwards, those of the package that are empty then */
{
    for (int i = 0; i < 40; i++) {
        const dir_t *d = s_dir(s, key); uint32_t *r; db_table *t = T("Directory"); UINT e;
        if (!d || !d->path || !d->parent[0] || !wcscmp(d->parent, d->key) || !(r = w_find(s->db, t, key)) || !wcscmp(W(t, r, "DefaultDir"), L".")) return 0;
        const size_t n = wcslen(key); if (n > 6 && !wcscmp(key + n - 6, L"Folder") && s_dir(s, d->parent) && !wcscmp(d->parent, L"TARGETDIR")) return 0;           /* one of the system's */
        if ((e = queue(s, op_new(O_RMDIR, d->path, NULL)))) return e;
        key = d->parent;
    }
    return 0;
}
static const WCHAR *longname(const WCHAR *n) { const WCHAR *b = wcschr(n, '|'); return b ? b + 1 : n; }
static UINT a_removefiles(session *s)
{
    UINT e = 0; db_table *t = T("RemoveFile");
    for (int i = 0; i < s->nfile && !e; i++) if (going(s->file[i].c) && s->file[i].dest) e = del(s, s->file[i].dest);
    ROWS(t, r) {
        comp_t *c = s_comp(s, W(t, r, "Component_")); const int m = w_int(s->db, t, r, "InstallMode", 0); const WCHAR *f = longname(W(t, r, "FileName")), *dp = W(t, r, "DirProperty");
        if (e || !c || !((m & 1 && c->act == ST_LOCAL) || (m & 2 && going(c)))) continue;
        const WCHAR *d = p_get(s, dp); if (!d[0]) continue;
        if (!f[0]) { e = queue(s, op_new(O_RMDIR, d, NULL)); continue; }
        if (wcschr(f, '\\') || wcschr(f, '/') || wcschr(f, ':') || !wcscmp(f, L"..")) { e = s_fail(s, wfmt(L"The file name %s is not allowed", f)); continue; }
        WCHAR *p = wfmt(L"%s%s%s", d, d[wcslen(d) - 1] == '\\' ? L"" : L"\\", f); WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(p, &fd);
        if (h != INVALID_HANDLE_VALUE) { do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { WCHAR *q = wfmt(L"%s%s%s", d, d[wcslen(d) - 1] == '\\' ? L"" : L"\\", fd.cFileName); e = del(s, q); free(q); } while (!e && FindNextFileW(h, &fd)); FindClose(h); }
        free(p);
    }
    for (int i = 0; i < s->ncomp && !e; i++) if (going(&s->comp[i])) e = rmdirs(s, s->comp[i].dir);
    return e;
}
static UINT a_folders(session *s) { db_table *t = T("CreateFolder"); UINT e = 0; EACHC(t, r, c) if (!e && c->act == ST_LOCAL) { const WCHAR *d = p_get(s, W(t, r, "Directory_")); if (d[0]) e = queue(s, op_new(O_DIR, d, NULL)); } return e; }
static UINT a_unfolders(session *s) { db_table *t = T("CreateFolder"); UINT e = 0; EACHC(t, r, c) if (!e && going(c)) e = rmdirs(s, W(t, r, "Directory_")); return e; }
static UINT dup(session *s, int install)
{
    db_table *t = T("DuplicateFile"); UINT e = 0;
    EACHC(t, r, c) if (!e && (install ? c->act == ST_LOCAL : going(c))) {
        const file_t *f = s_file(s, W(t, r, "File_")); const WCHAR *n = longname(W(t, r, "DestName")), *d = p_get(s, W(t, r, "DestFolder")); WCHAR *dir = d[0] ? wd(d) : NULL, *x;
        if (!f || !f->dest) continue;
        if (!dir) { dir = wd(f->dest); if ((x = wcsrchr(dir, '\\'))) x[1] = 0; }
        if (n[0] && !safe_name(n)) { free(dir); return s_fail(s, wfmt(L"The file name %s is not allowed", n)); }
        WCHAR *p = wfmt(L"%s%s", dir, n[0] ? n : wcsrchr(f->dest, '\\') + 1); e = queue(s, install ? op_new(O_COPY, f->dest, p) : op_new(O_DEL, p, NULL)); free(p); free(dir);
    }
    return e;
}
static UINT a_dup(session *s) { return dup(s, 1); }
static UINT a_undup(session *s) { return dup(s, 0); }
static UINT a_move(session *s)
{
    db_table *t = T("MoveFile"); UINT e = 0;
    EACHC(t, r, c) if (!e && c->act == ST_LOCAL) {
        const WCHAR *sn = W(t, r, "SourceName"), *dn = longname(W(t, r, "DestName")), *sf = p_get(s, W(t, r, "SourceFolder")), *df = p_get(s, W(t, r, "DestFolder"));
        if (!sf[0] || !df[0] || wcschr(sn, '\\') || (dn[0] && !safe_name(dn))) continue;
        WCHAR *q = sn[0] ? wfmt(L"%s%s", sf, sn) : wd(sf); WIN32_FIND_DATAW f; HANDLE h = FindFirstFileW(q, &f);
        if (h != INVALID_HANDLE_VALUE) { do if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { WCHAR *a = sn[0] ? wfmt(L"%s%s", sf, f.cFileName) : wd(sf), *b = wfmt(L"%s%s", df, dn[0] ? dn : f.cFileName); op *o = op_new(w_int(s->db, t, r, "Options", 0) & 1 ? O_MOVE : O_COPY, a, b); o->flags = 1; e = queue(s, o); free(a); free(b); } while (!e && FindNextFileW(h, &f)); FindClose(h); }
        free(q);
    }
    return e;
}
/* ---- registry ---- */
UINT q_reg(session *s, HKEY root, const WCHAR *key, const WCHAR *name, DWORD type, const void *d, DWORD n)
{ op *o = op_new(O_REG, key, name); o->root = root; o->type = type; o->data = malloc(n + 2); if (!o->data) abort(); if (n) memcpy(o->data, d, n); o->len = n; return queue(s, o); }
UINT q_regsz(session *s, HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *v) { return q_reg(s, root, key, name, REG_SZ, v, (DWORD)(wcslen(v) + 1) * 2); }
UINT q_regtree(session *s, HKEY root, const WCHAR *key) { op *o = op_new(O_REGTREE, key, NULL); o->root = root; return queue(s, o); }
UINT q_regdel(session *s, HKEY root, const WCHAR *key, const WCHAR *name) { op *o = op_new(O_REGDEL, key, name); o->root = root; return queue(s, o); }
UINT q_copy(session *s, const WCHAR *a, const WCHAR *b) { return queue(s, op_new(O_COPY, a, b)); }
UINT q_del(session *s, const WCHAR *a) { return del(s, a); }
static BYTE *reg_value(session *s, HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *v, DWORD *type, DWORD *n)        /* the text of the Registry table: #1 #x.. #%.. [~] */
{
    if (v[0] == '#' && v[1] == 'x') { const WCHAR *p = v + 2; const size_t l = wcslen(p); BYTE *b = malloc(l / 2 + 2); *n = 0; WCHAR h[3] = L""; size_t i = 0; if (l & 1) { h[0] = *p; b[(*n)++] = (BYTE)wcstoul(h, NULL, 16); i = 1; } for (; i + 1 < l + 0 || i + 2 <= l; i += 2) { h[0] = p[i]; h[1] = p[i + 1]; b[(*n)++] = (BYTE)wcstoul(h, NULL, 16); } *type = REG_BINARY; return b; }
    if (v[0] == '#' && (iswdigit(v[1]) || v[1] == '-' || v[1] == '+')) { DWORD *d = malloc(4); *d = (DWORD)_wcstoi64(v + 1, NULL, 10); *type = REG_DWORD; *n = 4; return (BYTE *)d; }
    if (wcschr(v, 1)) {                                      /* a list; one at an end adds to what is there */
        sbuf o = { 0 }; const size_t l = wcslen(v); const int pre = v[0] == 1, post = v[l - 1] == 1; HKEY h; WCHAR *old = NULL; DWORD z = 0, t = 0;
        if (pre != post && !RegOpenKeyExW(root, key, 0, KEY_READ, &h)) { if (!RegQueryValueExW(h, name, NULL, &t, NULL, &z) && t == REG_MULTI_SZ) { old = calloc(z + 4, 1); RegQueryValueExW(h, name, NULL, &t, (BYTE *)old, &z); } RegCloseKey(h); }
        if (pre && !post) for (WCHAR *p = old; p && *p; p += wcslen(p) + 1) sb_add(&o, p, wcslen(p) + 1);
        for (const WCHAR *p = v; *p; ) { const WCHAR *e = wcschr(p, 1); const size_t k = e ? (size_t)(e - p) : wcslen(p); if (k) { sb_add(&o, p, k); sb_add(&o, L"", 1); } if (!e) break; p = e + 1; }
        if (post && !pre) for (WCHAR *p = old; p && *p; p += wcslen(p) + 1) sb_add(&o, p, wcslen(p) + 1);
        sb_add(&o, L"", 1); free(old); (void)s; *type = REG_MULTI_SZ; *n = (DWORD)o.n * 2;
        return (BYTE *)o.s;
    }
    *type = REG_SZ;
    if (v[0] == '#' && v[1] == '%') { v += 2; *type = REG_EXPAND_SZ; } else if (v[0] == '#' && v[1] == '#') v++;
    *n = (DWORD)(wcslen(v) + 1) * 2;
    return (BYTE *)wd(v);
}
WCHAR *key32(HKEY root, WCHAR *k, int is64)
{
    static const WCHAR *const shared[] = { L"WOW6432Node", L"Classes", L"Clients", L"Policies", L"RegisteredApplications", L"Microsoft\\Windows\\CurrentVersion\\App Paths",
        L"Microsoft\\Windows\\CurrentVersion\\Policies", L"Microsoft\\Windows NT\\CurrentVersion\\Fonts", L"Microsoft\\SystemCertificates", L"Microsoft\\EnterpriseCertificates" };
    if (is64 || root != HKEY_LOCAL_MACHINE || _wcsnicmp(k, L"SOFTWARE\\", 9)) return k;
    for (unsigned i = 0; i < sizeof shared / sizeof *shared; i++) { const size_t n = wcslen(shared[i]); if (!_wcsnicmp(k + 9, shared[i], n) && (!k[9 + n] || k[9 + n] == '\\')) return k; }
    WCHAR *o = wfmt(L"SOFTWARE\\WOW6432Node\\%s", k + 9);
    free(k);
    return o;
}
#define COMP_64 0x100                                         /* msidbComponentAttributes64bit */
static UINT a_regwrite(session *s)
{
    db_table *t = T("Registry"); UINT e = 0;
    EACHC(t, r, c) if (!e && c->act == ST_LOCAL) {
        const WCHAR *pre; HKEY root = root_of(s, w_int(s->db, t, r, "Root", 2), &pre); WCHAR *k0 = s_format(s, W(t, r, "Key"), NULL), *k = key32(root, wfmt(L"%s%s", pre, k0), c->attr & COMP_64), *n = s_format(s, W(t, r, "Name"), NULL), *v = s_format(s, W(t, r, "Value"), NULL); DWORD type, z;
        const int none = !W(t, r, "Value")[0];
        if (none && (!wcscmp(n, L"+") || !wcscmp(n, L"*"))) e = q_reg(s, root, k, NULL, (DWORD)-1, NULL, 0);
        else if (none && !wcscmp(n, L"-")) ;                  /* only for the removal */
        else { BYTE *b = reg_value(s, root, k, n[0] ? n : NULL, v, &type, &z); e = q_reg(s, root, k, n[0] ? n : NULL, type, b, z); free(b); }
        free(k0); free(k); free(n); free(v);
    }
    return e;
}
static UINT a_regremove(session *s)
{
    db_table *t = T("Registry"); UINT e = 0;
    EACHC(t, r, c) if (!e && going(c)) {
        const WCHAR *pre; HKEY root = root_of(s, w_int(s->db, t, r, "Root", 2), &pre); WCHAR *k0 = s_format(s, W(t, r, "Key"), NULL), *k = key32(root, wfmt(L"%s%s", pre, k0), c->attr & COMP_64), *n = s_format(s, W(t, r, "Name"), NULL); const int none = !W(t, r, "Value")[0];
        if (none && (!wcscmp(n, L"-") || !wcscmp(n, L"*"))) e = q_regtree(s, root, k); else if (!(none && !wcscmp(n, L"+"))) e = q_regdel(s, root, k, n[0] ? n : NULL); else e = q_regdel(s, root, k, L"\1");         /* (a value that cannot be: only the empty keys go) */
        free(k0); free(k); free(n);
    }
    t = T("RemoveRegistry");
    EACHC(t, r, c) if (!e && c->act == ST_LOCAL) {
        const WCHAR *pre; HKEY root = root_of(s, w_int(s->db, t, r, "Root", 2), &pre); WCHAR *k0 = s_format(s, W(t, r, "Key"), NULL), *k = key32(root, wfmt(L"%s%s", pre, k0), c->attr & COMP_64), *n = s_format(s, W(t, r, "Name"), NULL);
        e = !wcscmp(n, L"-") ? q_regtree(s, root, k) : q_regdel(s, root, k, n[0] ? n : NULL); free(k0); free(k); free(n);
    }
    return e;
}
/* ---- shortcuts, INI files, environment ---- */
static WCHAR *icon_file(session *s, const WCHAR *key)          /* icons live in the installer's folder, not in the program's */
{
    extern void cache_dir(int machine, WCHAR *out); WCHAR d[MAX_PATH]; const WCHAR *x = wcsrchr(key, '.');
    cache_dir(s->machine, d); return safe_name(key) ? wfmt(L"%s%s\\%s%s", d, s->code, key, x ? L"" : L".ico") : wd(L"");
}
UINT a_icons(session *s)                                       /* PublishProduct: the Icon table */
{
    db_table *t = T("Icon"); UINT e = 0;
    ROWS(t, r) { const WCHAR *k = W(t, r, "Name"); uint64_t n; uint8_t *b = e ? NULL : w_binary(s->db, "Icon", k, &n); if (!b) continue; WCHAR *tmp = wfmt(L"%sic%x_%s", own_temp(), (unsigned)GetCurrentProcessId(), safe_name(k) ? k : L"x"), *to = icon_file(s, k); HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); DWORD w; if (h != INVALID_HANDLE_VALUE) { WriteFile(h, b, (DWORD)n, &w, NULL); CloseHandle(h); if (to[0]) { op *o = op_new(O_MOVE, tmp, to); o->flags = 1; e = queue(s, o); } } free(b); free(tmp); free(to); }
    return e;
}
WCHAR *s_icon(session *s, const WCHAR *key) { return key[0] ? icon_file(s, key) : wd(L""); }
static WCHAR *lnk_path(session *s, db_table *t, uint32_t *r) { const WCHAR *d = p_get(s, W(t, r, "Directory_")), *n = longname(W(t, r, "Name")); return d[0] && safe_name(n) ? wfmt(L"%s%s%s", d, n, wcslen(n) > 4 && (!_wcsicmp(n + wcslen(n) - 4, L".lnk") || !_wcsicmp(n + wcslen(n) - 4, L".url")) ? L"" : L".lnk") : NULL; }
static UINT a_links(session *s)
{
    db_table *t = T("Shortcut"); UINT e = 0;
    EACHC(t, r, c) if (!e && c->act == ST_LOCAL) {
        WCHAR *p = lnk_path(s, t, r); const WCHAR *tg = W(t, r, "Target"), *w = W(t, r, "WkDir");
        if (!p) return s_fail(s, wfmt(L"The shortcut %s has no folder or a name that is not allowed", W(t, r, "Shortcut")));
        op *o = op_new(O_LNK, p, NULL); free(p);
        if (tg[0] == '[' || wcschr(tg, '[')) o->b = s_format(s, tg, NULL); else { const file_t *f = s_file(s, c->keypath); o->b = wd(f && f->dest ? f->dest : L""); }         /* an advertised one: the component's key file */
        o->c = s_format(s, W(t, r, "Arguments"), NULL); o->d = s_format(s, W(t, r, "Description"), NULL); o->e = s_icon(s, W(t, r, "Icon_")); o->n = w_int(s->db, t, r, "IconIndex", 0); o->flags = w_int(s->db, t, r, "ShowCmd", 0);
        if (w[0]) { WCHAR *q = wd(p_get(s, w)); size_t n = wcslen(q); while (n > 3 && q[n - 1] == '\\') q[--n] = 0; o->data = (BYTE *)q; }
        e = queue(s, o);
    }
    return e;
}
static UINT a_unlinks(session *s) { db_table *t = T("Shortcut"); UINT e = 0; EACHC(t, r, c) if (!e && going(c)) { WCHAR *p = lnk_path(s, t, r); if (p) { e = del(s, p); free(p); if (!e) e = rmdirs(s, W(t, r, "Directory_")); } } return e; }
static UINT ini(session *s, const char *tab, int install)
{
    db_table *t = T(tab); UINT e = 0;
    EACHC(t, r, c) if (!e && (install ? c->act == ST_LOCAL : going(c))) {
        const WCHAR *d = p_get(s, W(t, r, "DirProperty")), *f = longname(W(t, r, "FileName")); if (!d[0]) d = p_get(s, L"WindowsFolder");
        if (!safe_name(f)) return s_fail(s, wfmt(L"The file name %s is not allowed", f));
        WCHAR *p = wfmt(L"%s%s", d, f); op *o = op_new(O_INI, p, NULL); free(p); const int act = w_int(s->db, t, r, "Action", 0);
        o->b = s_format(s, W(t, r, "Section"), NULL); o->c = s_format(s, W(t, r, "Key"), NULL); o->d = s_format(s, W(t, r, "Value"), NULL); o->n = install ? act : act == 3 ? 4 : 2;
        e = queue(s, o);
    }
    return e;
}
static UINT a_ini(session *s) { return ini(s, "IniFile", 1); }
static UINT a_unini(session *s) { const UINT e = ini(s, "IniFile", 0); return e ? e : ini(s, "RemoveIniFile", 1); }
static UINT env(session *s, int install)
{
    db_table *t = T("Environment"); UINT e = 0;
    EACHC(t, r, c) if (!e && (install ? c->act == ST_LOCAL : going(c))) {
        const WCHAR *n = W(t, r, "Name"); int set = 0, cre = 0, rem = 0, no = 0, mach = 0;
        for (; *n && wcschr(L"=+-!*", *n); n++) { if (*n == '=') set = 1; else if (*n == '+') cre = 1; else if (*n == '-') rem = 1; else if (*n == '!') no = 1; else mach = 1; }
        WCHAR *v = s_format(s, W(t, r, "Value"), NULL); int k = 0;
        if (install) k = no ? 2 : cre && !set ? 3 : 1; else if (rem || (!set && !cre && !no)) k = 2;
        if (!install && !rem) k = 0;
        if (k) { op *o = op_new(O_ENV, n, v); o->n = k; o->flags = mach; e = queue(s, o); }
        free(v);
    }
    return e;
}
static UINT a_env(session *s) { return env(s, 1); }
static UINT a_unenv(session *s) { return env(s, 0); }
/* ---- file types ---- */
static UINT a_ext(session *s)                                  /* Extension, Verb, ProgId: as registry keys */
{
    db_table *t = T("Extension"), *v = T("Verb"), *p = T("ProgId"); UINT e = 0; const HKEY root = s->machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    EACHC(t, r, c) if (!e && (c->act == ST_LOCAL || going(c))) {
        const WCHAR *x = W(t, r, "Extension"), *pi = W(t, r, "ProgId_"); const file_t *f = s_file(s, c->keypath); WCHAR *k = wfmt(L"Software\\Classes\\.%s", x), *pk = wfmt(L"Software\\Classes\\%s", pi[0] ? pi : x);
        if (!safe_name(x) || (pi[0] && !safe_name(pi))) ;
        else if (going(c)) { e = q_regtree(s, root, k); if (!e && pi[0]) e = q_regtree(s, root, pk); }
        else {
            if (pi[0]) e = q_regsz(s, root, k, NULL, pi);
            uint32_t *q = w_find(s->db, p, pi); if (!e && q) { WCHAR *d = s_format(s, W(p, q, "Description"), NULL); e = q_regsz(s, root, pk, NULL, d); free(d); }
            if (!e && f && f->dest) { WCHAR *ik = wfmt(L"%s\\DefaultIcon", pk), *iv = wfmt(L"%s,%d", f->dest, q ? w_int(s->db, p, q, "IconIndex", 0) : 0); e = q_regsz(s, root, ik, NULL, iv); free(ik); free(iv); }
            ROWS(v, z) if (!e && !wcscmp(W(v, z, "Extension_"), x) && f && f->dest && safe_name(W(v, z, "Verb"))) { WCHAR *a = s_format(s, W(v, z, "Argument"), NULL), *ck = wfmt(L"%s\\shell\\%s\\command", pk, W(v, z, "Verb")), *cv = wfmt(L"\"%s\" %s", f->dest, a); e = q_regsz(s, root, ck, NULL, cv); free(a); free(ck); free(cv); }
        }
        free(k); free(pk);
    }
    return e;
}
/* ---- services ---- */
static UINT a_svc(session *s)
{
    db_table *t = T("ServiceInstall"); UINT e = 0;
    EACHC(t, r, c) if (!e && c->act == ST_LOCAL) {
        const file_t *f = s_file(s, c->keypath); WCHAR *n = s_format(s, W(t, r, "Name"), NULL), *a = s_format(s, W(t, r, "Arguments"), NULL); if (!f || !f->dest) return s_fail(s, wfmt(L"The service %s has no program", n));
        op *o = op_new(O_SVC, n, NULL); o->b = wfmt(a[0] ? L"\"%s\" %s" : L"\"%s\"", f->dest, a); o->c = s_format(s, W(t, r, "DisplayName"), NULL); o->d = s_format(s, W(t, r, "StartName"), NULL); o->e = s_format(s, W(t, r, "Description"), NULL);
        o->flags = w_int(s->db, t, r, "ServiceType", 0x10); o->type = (DWORD)w_int(s->db, t, r, "StartType", 3); o->n = w_int(s->db, t, r, "ErrorControl", 1); free(n); free(a);
        e = queue(s, o);
    }
    return e;
}
static UINT svcctl(session *s, int bit, int how)               /* Event bits: 1 start, 2 stop, 8 delete at installation; the same times 16 at removal */
{
    db_table *t = T("ServiceControl"); UINT e = 0;
    EACHC(t, r, c) if (!e) { const int ev = w_int(s->db, t, r, "Event", 0); if (!((c->act == ST_LOCAL && ev & bit) || (going(c) && ev & bit << 4))) continue; WCHAR *n = s_format(s, W(t, r, "Name"), NULL); op *o = op_new(O_SVCCTL, n, NULL); o->n = how; o->flags = w_int(s->db, t, r, "Wait", 1); free(n); e = queue(s, o); }
    return e;
}
static UINT a_svcstart(session *s) { return svcctl(s, 1, 1); }
static UINT a_svcstop(session *s) { return svcctl(s, 2, 2); }
static UINT a_svcdel(session *s) { return svcctl(s, 8, 8); }
/* ---- what is not done here: said clearly if the package needs it ---- */
static UINT refuse(session *s, const char *tab, const WCHAR *what)
{ db_table *t = T(tab); if (t && db_colno(&s->db->d, t, "Component_") < 0 && t->nr) return s_fail(s, wfmt(L"This package installs %s, which is not supported", what)); EACHC(t, r, c) if (c->act == ST_LOCAL) return s_fail(s, wfmt(L"This package installs %s (%s), which is not supported", what, W(t, r, "Component_"))); return 0; }
static UINT a_asm(session *s) { return refuse(s, "MsiAssembly", L"shared assemblies"); }
static UINT a_odbc(session *s) { UINT e = refuse(s, "ODBCDriver", L"ODBC drivers"); return e ? e : refuse(s, "ODBCDataSource", L"ODBC data sources"); }
static UINT a_tlb(session *s) { return refuse(s, "TypeLib", L"type libraries"); }
static UINT a_class(session *s) { return refuse(s, "Class", L"COM classes from the Class table"); }
static UINT a_com(session *s) { return refuse(s, "Complus", L"COM+ applications"); }
static UINT a_font(session *s) { return refuse(s, "Font", L"fonts"); }
static UINT a_patch(session *s) { return refuse(s, "Patch", L"patches"); }
static UINT a_self(session *s)                                 /* SelfReg: files that register themselves */
{
    db_table *t = T("SelfReg"); UINT e = 0;
    ROWS(t, r) { const file_t *f = s_file(s, W(t, r, "File_")); if (e || !f || !f->dest || f->c->act != ST_LOCAL) continue; op *o = op_new(O_CA, L"SelfRegModules", NULL); o->b = wd(f->key); o->c = wd(L"DllRegisterServer"); o->d = wd(L""); o->n = 0x400 | 17; o_ref(s); o->s = s; e = queue(s, o); }
    return e;
}
static UINT a_unself(session *s) { db_table *t = T("SelfReg"); UINT e = 0; ROWS(t, r) { const file_t *f = s_file(s, W(t, r, "File_")); if (e || !f || !f->dest || !going(f->c)) continue; op *o = op_new(O_CA, L"SelfUnregModules", NULL); o->b = wd(f->key); o->c = wd(L"DllUnregisterServer"); o->d = wd(L""); o->n = 0x440 | 17; o_ref(s); o->s = s; e = queue(s, o); } return e; }
static UINT a_reboot(session *s) { s->reboot = 1; return 0; }
extern UINT a_components(session *s), a_product(session *s), a_regproduct(session *s), a_features(session *s);

int std_action(session *s, const WCHAR *n, UINT *err)
{
    static const struct { const WCHAR *n; UINT (*f)(session *); } a[] = {
        { L"LaunchConditions", a_launch }, { L"AppSearch", a_appsearch }, { L"FindRelatedProducts", a_related }, { L"RemoveExistingProducts", a_removeold }, { L"InstallValidate", a_validate },
        { L"InstallInitialize", a_init }, { L"InstallExecute", a_execute }, { L"InstallExecuteAgain", a_execute }, { L"InstallFinalize", a_final }, { L"InstallFiles", a_files }, { L"RemoveFiles", a_removefiles }, { L"CreateFolders", a_folders }, { L"RemoveFolders", a_unfolders },
        { L"DuplicateFiles", a_dup }, { L"RemoveDuplicateFiles", a_undup }, { L"MoveFiles", a_move }, { L"WriteRegistryValues", a_regwrite }, { L"RemoveRegistryValues", a_regremove }, { L"CreateShortcuts", a_links }, { L"RemoveShortcuts", a_unlinks },
        { L"WriteIniValues", a_ini }, { L"RemoveIniValues", a_unini }, { L"WriteEnvironmentStrings", a_env }, { L"RemoveEnvironmentStrings", a_unenv }, { L"RegisterExtensionInfo", a_ext }, { L"UnregisterExtensionInfo", a_nothing }, { L"RegisterProgIdInfo", a_nothing }, { L"UnregisterProgIdInfo", a_nothing },
        { L"InstallServices", a_svc }, { L"StartServices", a_svcstart }, { L"StopServices", a_svcstop }, { L"DeleteServices", a_svcdel }, { L"ProcessComponents", a_components }, { L"PublishFeatures", a_features }, { L"UnpublishFeatures", a_nothing }, { L"PublishProduct", a_product }, { L"RegisterProduct", a_regproduct },
        { L"RegisterUser", a_nothing }, { L"PublishComponents", a_nothing }, { L"UnpublishComponents", a_nothing }, { L"SelfRegModules", a_self }, { L"SelfUnregModules", a_unself }, { L"MsiPublishAssemblies", a_asm }, { L"MsiUnpublishAssemblies", a_nothing }, { L"InstallODBC", a_odbc }, { L"RemoveODBC", a_nothing }, { L"RegisterTypeLibraries", a_tlb }, { L"UnregisterTypeLibraries", a_nothing },
        { L"RegisterClassInfo", a_class }, { L"UnregisterClassInfo", a_nothing }, { L"RegisterComPlus", a_com }, { L"UnregisterComPlus", a_nothing }, { L"RegisterMIMEInfo", a_nothing }, { L"UnregisterMIMEInfo", a_nothing }, { L"RegisterFonts", a_font }, { L"UnregisterFonts", a_nothing }, { L"BindImage", a_nothing }, { L"PatchFiles", a_patch }, { L"AllocateRegistrySpace", a_nothing }, { L"ValidateProductID", a_nothing },
        { L"SetODBCFolders", a_nothing }, { L"IsolateComponents", a_nothing }, { L"MigrateFeatureStates", a_nothing }, { L"RMCCPSearch", a_nothing }, { L"CCPSearch", a_nothing }, { L"ResolveSource", a_nothing }, { L"DisableRollback", a_nothing }, { L"ScheduleReboot", a_reboot }, { L"ForceReboot", a_reboot }, { L"MsiConfigureServices", a_nothing }, { L"InstallAdminPackage", a_nothing } };
    for (unsigned i = 0; i < sizeof a / sizeof *a; i++) if (!wcscmp(a[i].n, n)) { *err = a[i].f(s); return 1; }
    return 0;
}
