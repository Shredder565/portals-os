/*
 * engine.c - msi.dll: one installation, repair or removal: properties, formatted text, conditions, the sequence tables,
 * costing, feature and component states. The standard actions and the transaction are in actions.c.
 */
#include "msi.h"
#include "engine.h"
#include <shlobj.h>
#include <stdarg.h>

FILE *g_log;
void mlog(const WCHAR *f, ...)                               /* the log file: UTF-16, as Windows writes it */
{
    if (!g_log) return;
    WCHAR b[2048]; va_list ap; va_start(ap, f);
    sbuf o = { 0 }; WCHAR t[32];
    for (; *f; f++) { if (*f != '%') { sb_add(&o, f, 1); continue; } f++; if (*f == 's') sb_puts(&o, va_arg(ap, const WCHAR *)); else if (*f == 'd') { swprintf(t, 32, L"%d", va_arg(ap, int)); sb_puts(&o, t); } else sb_add(&o, f, 1); }
    va_end(ap); (void)b;
    sb_puts(&o, L"\r\n"); fwrite(o.s, 2, o.n, g_log); fflush(g_log); free(o.s);
}

/* ==== properties =================================================================== */
const WCHAR *p_get(session *s, const WCHAR *n) { for (prop *p = s->p; p; p = p->next) if (!wcscmp(p->n, n)) return p->v; return L""; }
void p_set(session *s, const WCHAR *n, const WCHAR *v)
{
    if (!n[0]) return;
    for (prop **q = &s->p; *q; q = &(*q)->next) if (!wcscmp((*q)->n, n)) {
        if (v && v[0]) { if (wcscmp((*q)->v, v)) wset(&(*q)->v, wd(v)); } else { prop *d = *q; *q = d->next; free(d->n); free(d->v); free(d); }
        return;
    }
    if (!v || !v[0]) return;
    prop *p = malloc(sizeof *p); if (!p) abort();
    p->n = wd(n); p->v = wd(v); p->next = s->p; s->p = p;
}

/* ==== formatted text: [Property] [#File] [!File] [$Component] [%ENV] [\x] [~] [1], {groups} ========================== */
file_t *s_file(session *s, const WCHAR *k) { for (int i = 0; i < s->nfile; i++) if (!wcscmp(s->file[i].key, k)) return &s->file[i]; return NULL; }
comp_t *s_comp(session *s, const WCHAR *k) { for (int i = 0; i < s->ncomp; i++) if (!wcscmp(s->comp[i].key, k)) return &s->comp[i]; return NULL; }
feat_t *s_feat(session *s, const WCHAR *k) { for (int i = 0; i < s->nfeat; i++) if (!wcscmp(s->feat[i].key, k)) return &s->feat[i]; return NULL; }
dir_t *s_dir(session *s, const WCHAR *k) { for (int i = 0; i < s->ndir; i++) if (!wcscmp(s->dir[i].key, k)) return &s->dir[i]; return NULL; }
static WCHAR *fmt_run(session *s, const WCHAR *t, size_t n, const rec *r, int depth, int *empty)
{
    sbuf o = { 0 };
    sb_add(&o, L"", 0);
    for (size_t i = 0; i < n; ) {
        const WCHAR c = t[i];
        if ((c == '[' || c == '{') && depth < 12) {
            const WCHAR e = c == '[' ? ']' : '}'; size_t k = i + 1; int d = 1;
            if (c == '[' && i + 3 < n && t[i + 1] == '\\' && t[i + 3] == ']') { sb_add(&o, t + i + 2, 1); i += 4; continue; }
            for (; k < n; k++) { if (c == '{' && t[k] == '[' && k + 3 < n && t[k + 1] == '\\') { k += 3; continue; } if (t[k] == c) d++; else if (t[k] == e && !--d) break; }
            if (k >= n) { sb_add(&o, t + i, 1); i++; continue; }
            if (c == '{') {                                  /* a group: nothing at all if a property in it is empty; without properties it stays as it is */
                int gone = 0, any = 0; for (size_t q = i + 1; q < k; q++) if (t[q] == '[' && t[q + 1] != '\\') any = 1;
                WCHAR *g = fmt_run(s, t + i + 1, k - i - 1, r, depth + 1, &gone);
                if (!any) sb_add(&o, t + i, k - i + 1); else if (!gone) sb_puts(&o, g);
                free(g); i = k + 1; continue;
            }
            int dummy = 0; WCHAR *key = fmt_run(s, t + i + 1, k - i - 1, r, depth + 1, &dummy), *val = NULL;     /* [[X]] works too */
            if (!key[0]) val = wd(L"[]");
            else if (key[0] == '~' && !key[1]) { sb_add(&o, L"\1", 1); free(key); i = k + 1; continue; }          /* a zero character: kept as \1 until it is used */
            else if (key[0] == '%') { WCHAR *b = malloc(65536); DWORD z = b ? GetEnvironmentVariableW(key + 1, b, 32767) : 0; val = wd(z ? b : L""); free(b); }
            else if (key[0] == '#' || key[0] == '!') { file_t *f = s_file(s, key + 1); val = wd(f && f->dest ? f->dest : L""); }
            else if (key[0] == '$') { comp_t *q = s_comp(s, key + 1); dir_t *y = q ? s_dir(s, q->dir) : NULL; val = wd(y && y->path ? y->path : L""); }
            else { WCHAR *e2; const long no = wcstol(key, &e2, 10); if (!*e2) val = r ? rec_get(r, (int)no) : wfmt(L"[%s]", key); else val = wd(p_get(s, key)); }
            if (!val[0]) *empty = 1;
            sb_puts(&o, val); free(val); free(key); i = k + 1;
            continue;
        }
        sb_add(&o, &c, 1); i++;
    }
    return o.s;
}
WCHAR *s_format(session *s, const WCHAR *t, const rec *r) { int e = 0; return fmt_run(s, t ? t : L"", t ? wcslen(t) : 0, r, 0, &e); }

/* ==== conditions ======================================================================== */
typedef struct { session *s; const WCHAR *p; int bad, depth; } cnd;
typedef struct { int num, i; WCHAR *t; } cval;                /* num: also a whole number */
static void sk(cnd *c) { while (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n') c->p++; }
static int word(cnd *c, const WCHAR *w) { sk(c); const size_t n = wcslen(w); if (_wcsnicmp(c->p, w, n) || iswalnum(c->p[n]) || c->p[n] == '_' || c->p[n] == '.') return 0; c->p += n; return 1; }
static cval mkval(WCHAR *t) { cval v = { 0, 0, t }; WCHAR *e; if (t[0] && (iswdigit(t[0]) || (t[0] == '-' && iswdigit(t[1])))) { v.i = (int)wcstol(t, &e, 10); v.num = !*e; } return v; }
static cval cterm(cnd *c)
{
    sk(c);
    const WCHAR *p = c->p;
    if (*p == '"') { const WCHAR *e = ++p; while (*e && *e != '"') e++; if (!*e) c->bad = 1; cval v = { 0, 0, wdn(p, (size_t)(e - p)) }; WCHAR *x; v.i = (int)wcstol(v.t, &x, 10); v.num = v.t[0] && !*x; c->p = *e ? e + 1 : e; return v; }
    if (iswdigit(*p) || (*p == '-' && iswdigit(p[1]))) { const WCHAR *e = p + 1; while (iswdigit(*e)) e++; c->p = e; return mkval(wdn(p, (size_t)(e - p))); }
    const WCHAR pre = *p == '%' || *p == '$' || *p == '?' || *p == '&' || *p == '!' ? *p++ : 0; const WCHAR *e = p;
    while (iswalnum(*e) || *e == '_' || *e == '.') e++;
    if (e == p || iswdigit(*p)) { c->bad = 1; return mkval(wd(L"")); }
    WCHAR *n = wdn(p, (size_t)(e - p)), *t = NULL; c->p = e;
    if (!pre) t = wd(p_get(c->s, n));
    else if (pre == '%') { WCHAR b[4096]; t = wd(GetEnvironmentVariableW(n, b, 4096) ? b : L""); }
    else { int st = ST_UNKNOWN; if (pre == '$' || pre == '?') { comp_t *q = s_comp(c->s, n); if (q) st = pre == '?' ? q->inst : q->act; } else { feat_t *q = s_feat(c->s, n); if (q) st = pre == '!' ? q->inst : q->act; } t = wfmt(L"%d", st); }
    free(n);
    return mkval(t);
}
static const WCHAR *istr(const WCHAR *a, const WCHAR *b, int ci) { const size_t n = wcslen(b); for (; ; a++) { if (!(ci ? _wcsnicmp(a, b, n) : wcsncmp(a, b, n))) return a; if (!*a) return NULL; } }
static int c_or(cnd *c);
static int c_prim(cnd *c)
{
    int r;
    if (++c->depth > 200) c->bad = 1;
    if (c->bad) return 0;
    sk(c);
    if (word(c, L"NOT")) { r = !c_prim(c); c->depth--; return r; }
    if (*c->p == '(') { c->p++; r = c_or(c); sk(c); if (*c->p != ')') c->bad = 1; else c->p++; c->depth--; return r; }
    cval a = cterm(c);
    sk(c);
    const WCHAR *p = c->p; int ci = 0, op = 0;
    if (*p == '~') { ci = 1; p++; }
    if (*p == '=') { op = '='; p++; } else if (*p == '<') { p++; op = '<'; if (*p == '>') { op = '!'; p++; } else if (*p == '=') { op = 'l'; p++; } else if (*p == '<') { op = 'b'; p++; } }
    else if (*p == '>') { p++; op = '>'; if (*p == '=') { op = 'g'; p++; } else if (*p == '<') { op = 'c'; p++; } else if (*p == '>') { op = 'e'; p++; } }
    if (!op) { if (ci) c->bad = 1; r = a.t[0] != 0; free(a.t); c->depth--; return r; }                    /* a property: is it set? */
    c->p = p;
    cval b = cterm(c);
    if (a.num && b.num && op != 'b' && op != 'e' && op != 'c') r = op == '=' ? a.i == b.i : op == '!' ? a.i != b.i : op == '<' ? a.i < b.i : op == '>' ? a.i > b.i : op == 'l' ? a.i <= b.i : a.i >= b.i;
    else if ((a.num || b.num) && !(a.t[0] && b.t[0] && op != 'x') && op != 'b' && op != 'e' && op != 'c') { const int k = wcscmp(a.t, b.t); r = op == '!' ? k != 0 : op == '=' ? !k : 0; }
    else if (op == 'b') r = !(ci ? _wcsnicmp(a.t, b.t, wcslen(b.t)) : wcsncmp(a.t, b.t, wcslen(b.t)));
    else if (op == 'e') { const size_t x = wcslen(a.t), y = wcslen(b.t); r = x >= y && !(ci ? _wcsicmp(a.t + x - y, b.t) : wcscmp(a.t + x - y, b.t)); }
    else if (op == 'c') r = istr(a.t, b.t, ci) != NULL;
    else { const int k = ci ? _wcsicmp(a.t, b.t) : wcscmp(a.t, b.t); r = op == '=' ? !k : op == '!' ? k != 0 : op == '<' ? k < 0 : op == '>' ? k > 0 : op == 'l' ? k <= 0 : k >= 0; }
    free(a.t); free(b.t); c->depth--;
    return r;
}
static int c_and(cnd *c) { int r = c_prim(c); while (!c->bad && word(c, L"AND")) r = c_prim(c) & r; return r; }
static int c_xor(cnd *c) { int r = c_and(c); for (;;) { if (c->bad) return r; if (word(c, L"OR")) r = c_and(c) | r; else if (word(c, L"XOR")) r = c_and(c) ^ r; else return r; } }
static int c_or(cnd *c) { int r = c_xor(c); for (;;) { if (c->bad) return r; if (word(c, L"EQV")) r = c_xor(c) == r; else if (word(c, L"IMP")) r = c_xor(c) | !r; else return r; } }
int s_cond(session *s, const WCHAR *t)
{
    cnd c = { s, t ? t : L"", 0, 0 };
    sk(&c); if (!*c.p) return 1;
    const int r = c_or(&c); sk(&c);
    return c.bad || *c.p ? -1 : r;
}

/* ==== messages ============================================================================ */
int g_ui = 5; HWND g_owner;
int (WINAPI *g_extw)(void *, UINT, const WCHAR *); int (WINAPI *g_exta)(void *, UINT, const char *); DWORD g_extmask; void *g_extctx;
int s_message(session *s, int type, rec *r)
{
    WCHAR *t;
    if (r && r->n && r->f[0].t != F_STR && (type >> 24 == 1 || type >> 24 == 2 || type >> 24 == 4)) {       /* a numbered message of the Error table */
        WCHAR *no = rec_get(r, 1), *f = NULL; db_table *e = db_get(&s->db->d, "Error"); ROWS(e, q) if ((int)q[0] == _wtoi(no)) f = wd(w_cell(s->db, e, q, "Message"));
        t = f && f[0] ? s_format(s, f, r) : wfmt(L"Error %s", no);
        free(no); free(f);
    } else { WCHAR *f = r ? rec_get(r, 0) : wd(L""); t = s_format(s, f, r); free(f); }
    if (type >> 24 != 0x0A && type >> 24 != 0x09) mlog(L"%s", t);
    int k = 0;
    if (g_extmask >> (type >> 24 & 31) & 1) { if (g_extw) k = g_extw(g_extctx, (UINT)type, t); else if (g_exta) { char *a = w2ad(t, CP_ACP); k = g_exta(g_extctx, (UINT)type, a); free(a); } }
    if (!k && type >> 24 == 1) { s_error(s, t); k = ui_error(s, t, (UINT)type); }
    free(t);
    return k ? k : IDOK;
}
void s_error(session *s, const WCHAR *t) { mlog(L"Error: %s", t); if (!s->errtext) s->errtext = wd(t); }
UINT s_fail(session *s, WCHAR *t) { s_error(s, t); free(t); return ERROR_INSTALL_FAILURE; }     /* takes t */

/* ==== a new installation ==================================================================== */
int is_admin(void)
{
    static int k = -1; HANDLE t; TOKEN_ELEVATION e = { 0 }; DWORD n;
    if (k >= 0) return k;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return 0;
    k = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(t);
    return k;
}
static void folder(session *s, const WCHAR *n, int id, const WCHAR *def)
{
    WCHAR p[MAX_PATH + 2] = L"";
    if (id < 0 || SHGetFolderPathW(NULL, id, NULL, 0, p) != S_OK || !p[0]) lstrcpynW(p, def, MAX_PATH);
    const size_t l = wcslen(p); if (l && p[l - 1] != '\\') wcscat(p, L"\\");
    p_set(s, n, p);
}
void s_folders(session *s)                                    /* the folders that depend on for whom it is */
{
    const int all = s->machine;
    folder(s, L"DesktopFolder", all ? 0x19 : 0x10, L"C:\\Users\\Public\\Desktop"); folder(s, L"ProgramMenuFolder", all ? 0x17 : 2, L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs");
    folder(s, L"StartMenuFolder", all ? 0x16 : 0x0B, L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu"); folder(s, L"StartupFolder", all ? 0x18 : 7, L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\StartUp");
    folder(s, L"TemplateFolder", all ? 0x2D : 0x15, L"C:\\ProgramData\\Microsoft\\Windows\\Templates"); folder(s, L"AdminToolsFolder", all ? 0x2F : 0x30, L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Administrative Tools");
}
static void s_kill(obj *o)
{
    session *s = (session *)o;
    while (s->p) { prop *p = s->p; s->p = p->next; free(p->n); free(p->v); free(p); }
    for (int i = 0; i < s->ndir; i++) { free(s->dir[i].path); free(s->dir[i].src); }
    for (int i = 0; i < s->nfile; i++) free(s->file[i].dest);
    free(s->dir); free(s->feat); free(s->comp); free(s->file); free(s->stream_src); free(s->errtext); free(s->onlydata);
    if (s->last) o_drop(s->last);
    o_drop(s->db);
}
/* PROPERTY=value PROPERTY="a value with ""quotes""" ... */
static UINT cmdline(session *s, const WCHAR *c)
{
    for (; c; ) {
        while (*c == ' ' || *c == '\t') c++;
        if (!*c) break;
        const WCHAR *e = c; while (iswalnum(*e) || *e == '_' || *e == '.') e++;
        if (e == c || *e != '=') return ERROR_INVALID_COMMAND_LINE;                      /* 1639 */
        WCHAR *n = wdn(c, (size_t)(e - c)); sbuf v = { 0 }; int q = 0; sb_add(&v, L"", 0);
        for (c = e + 1; *c && (q || (*c != ' ' && *c != '\t')); c++) { if (*c == '"') { if (q && c[1] == '"') { sb_add(&v, c, 1); c++; } else q = !q; continue; } sb_add(&v, c, 1); }
        if (q) { free(n); free(v.s); return ERROR_INVALID_COMMAND_LINE; }
        _wcsupr(n); p_set(s, n, v.s); free(n); free(v.s);
    }
    return 0;
}
session *s_new(wdb *db, const WCHAR *cl, UINT *err)            /* takes over db */
{
    session *s = calloc(1, sizeof *s);
    if (!s) abort();
    s->o.kind = K_SESSION; s->o.refs = 1; s->o.kill = s_kill; s->db = db; s->ui = g_ui & 7; *err = 0;
    WCHAR *tpl = sum_str(db, 7), t[600]; const int x64 = s->x64 = tpl && (istr(tpl, L"x64", 1) || istr(tpl, L"Intel64", 1)), arm = tpl && istr(tpl, L"Arm", 1) != NULL;
    if (arm && !x64) { mlog(L"The package is for %s: not this processor", tpl); *err = ERROR_INSTALL_PLATFORM_UNSUPPORTED; }          /* 1633 */
    if (sum_int(db, 14, 200) > 500) *err = ERROR_INSTALL_PACKAGE_VERSION;
    free(tpl);
    static const WCHAR *const fixed[][2] = { { L"VersionNT", L"603" }, { L"VersionNT64", L"603" }, { L"WindowsBuild", L"9600" }, { L"ServicePackLevel", L"0" }, { L"ServicePackLevelMinor", L"0" }, { L"MsiNTProductType", L"1" }, { L"VersionMsi", L"5.00" }, { L"Intel", L"6" }, { L"Intel64", L"" }, { L"Msix64", L"6" },
        { L"MsiAMD64", L"6" }, { L"MsiWin32AssemblySupport", L"6.3.0.0" }, { L"RedirectedDllSupport", L"2" }, { L"TextHeight", L"16" }, { L"ColorBits", L"32" }, { L"INSTALLLEVEL", L"1" }, { L"MsiTrueAdminUser", L"1" }, { L"MsiRunningElevated", L"" } };
    /* VersionNT is 603 for packages on every Windows since 8.1: that is what the documentation promises them */
    for (unsigned i = 0; i < sizeof fixed / sizeof *fixed; i++) p_set(s, fixed[i][0], fixed[i][1]);
    if (is_admin()) { p_set(s, L"AdminUser", L"1"); p_set(s, L"Privileged", L"1"); p_set(s, L"MsiRunningElevated", L"1"); } else p_set(s, L"MsiTrueAdminUser", L"");
    db_table *pt = db_get(&db->d, "Property"); ROWS(pt, r) p_set(s, w_cell(db, pt, r, "Property"), w_cell(db, pt, r, "Value"));
    if (!*err) { *err = cmdline(s, cl); }
    DWORD z = 300; if (GetUserNameW(t, &z)) p_set(s, L"LogonUser", t); z = 300; if (GetComputerNameW(t, &z)) p_set(s, L"ComputerName", t);
    if (GetEnvironmentVariableW(L"USERDOMAIN", t, 300)) p_set(s, L"ComputerName", p_get(s, L"ComputerName"));
    MEMORYSTATUSEX ms = { .dwLength = sizeof ms }; if (GlobalMemoryStatusEx(&ms)) { swprintf(t, 300, L"%u", (unsigned)(ms.ullTotalPhys >> 20)); p_set(s, L"PhysicalMemory", t); }
    swprintf(t, 300, L"%d", GetSystemMetrics(0)); p_set(s, L"ScreenX", t); swprintf(t, 300, L"%d", GetSystemMetrics(1)); p_set(s, L"ScreenY", t);
    swprintf(t, 300, L"%d", GetUserDefaultLangID()); p_set(s, L"UserLanguageID", t); swprintf(t, 300, L"%d", GetSystemDefaultLangID()); p_set(s, L"SystemLanguageID", t);
    SYSTEMTIME st; GetLocalTime(&st); swprintf(t, 300, L"%d/%d/%d", st.wMonth, st.wDay, st.wYear); p_set(s, L"Date", t); swprintf(t, 300, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond); p_set(s, L"Time", t);
    /* for whom: ALLUSERS=1 the machine; 2: the machine if the user may, unless MSIINSTALLPERUSER=1 */
    const WCHAR *au = p_get(s, L"ALLUSERS"); const int per = !wcscmp(p_get(s, L"MSIINSTALLPERUSER"), L"1");
    if (!wcscmp(au, L"2")) { if (per || !is_admin()) p_set(s, L"ALLUSERS", NULL); else p_set(s, L"ALLUSERS", L"1"); }
    s->machine = !wcscmp(p_get(s, L"ALLUSERS"), L"1");
    lstrcpynW(s->code, p_get(s, L"ProductCode"), 40);
    int mach; if ((s->installed = product_state(s->code, &mach))) { s->machine = mach; p_set(s, L"ALLUSERS", mach ? L"1" : NULL); SYSTEMTIME q; GetLocalTime(&q); swprintf(t, 300, L"%02d:%02d:%02d", q.wHour, q.wMinute, q.wSecond); p_set(s, L"Installed", t); p_set(s, L"ProductState", L"5"); } else p_set(s, L"ProductState", L"-1");
    p_set(s, L"DATABASE", db->path); p_set(s, L"OriginalDatabase", db->path);
    { WCHAR *d = wd(db->path), *e = wcsrchr(d, '\\'); if (e) e[1] = 0; else d[0] = 0; if (!p_get(s, L"SourceDir")[0]) p_set(s, L"SourceDir", d); p_set(s, L"SOURCEDIR", p_get(s, L"SourceDir")); free(d); }
    swprintf(t, 300, L"%d", s->ui); p_set(s, L"UILevel", t);
    folder(s, L"ProgramFiles64Folder", sizeof(void *) == 8 ? 0x26 : -1, L"C:\\Program Files"); folder(s, L"ProgramFilesFolder", -1, L"C:\\Program Files (x86)"); folder(s, L"CommonFiles64Folder", sizeof(void *) == 8 ? 0x2B : -1, L"C:\\Program Files\\Common Files"); folder(s, L"CommonFilesFolder", -1, L"C:\\Program Files (x86)\\Common Files");
    folder(s, L"System64Folder", 0x25, L"C:\\Windows\\System32"); folder(s, L"SystemFolder", 0x29, L"C:\\Windows\\System32"); folder(s, L"System16Folder", -1, L"C:\\Windows\\System"); folder(s, L"WindowsFolder", 0x24, L"C:\\Windows"); p_set(s, L"WindowsVolume", L"C:\\");
    folder(s, L"AppDataFolder", 0x1A, L"C:\\Users\\Default\\AppData\\Roaming"); folder(s, L"LocalAppDataFolder", 0x1C, L"C:\\Users\\Default\\AppData\\Local"); folder(s, L"CommonAppDataFolder", 0x23, L"C:\\ProgramData"); folder(s, L"FontsFolder", 0x14, L"C:\\Windows\\Fonts");
    folder(s, L"PersonalFolder", 5, L"C:\\Users\\Default\\Documents"); folder(s, L"FavoritesFolder", 6, L"C:\\Users\\Default\\Favorites"); folder(s, L"SendToFolder", 9, L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\SendTo"); folder(s, L"MyPicturesFolder", 0x27, L"C:\\Users\\Default\\Pictures");
    if (GetTempPathW(300, t)) p_set(s, L"TempFolder", t);
    if (per && !s->installed) { folder(s, L"ProgramFiles64Folder", -1, p_get(s, L"LocalAppDataFolder")); wcscpy(t, p_get(s, L"ProgramFiles64Folder")); wcscat(t, L"Programs\\"); p_set(s, L"ProgramFiles64Folder", t); p_set(s, L"ProgramFilesFolder", t); }
    s_folders(s);
    return s;
}

/* ==== directories =============================================================================== */
static const WCHAR *part(const WCHAR *s, int which, WCHAR *o, int n)          /* DefaultDir "target:source", each "short|long": which 0 target, 1 source */
{
    WCHAR t[600]; lstrcpynW(t, s, 600);
    WCHAR *c = wcschr(t, ':'); const WCHAR *p = t;
    if (c) { *c = 0; if (which) p = c + 1; }
    const WCHAR *b = wcschr(p, '|');
    lstrcpynW(o, b ? b + 1 : p, n);
    return o;
}
/* one name inside a folder: nothing that leads out of it */
int safe_name(const WCHAR *n) { if (!n[0] || !wcscmp(n, L".") || !wcscmp(n, L"..") || wcslen(n) > 255) return 0; for (; *n; n++) if (*n < 32 || wcschr(L"\\/:*?\"<>|", *n)) return 0; return 1; }
static UINT dir_resolve(session *s, dir_t *d, int depth)
{
    if (d->state == 2) return 0;
    if (depth > 60) return s_fail(s, wfmt(L"The folder table goes round in a circle at %s", d->key));
    db_table *t = db_get(&s->db->d, "Directory"); uint32_t *r = w_find(s->db, t, d->key); WCHAR nm[300];
    dir_t *p = d->parent[0] && wcscmp(d->parent, d->key) ? s_dir(s, d->parent) : NULL;
    if (d->parent[0] && wcscmp(d->parent, d->key) && !p) return s_fail(s, wfmt(L"The folder %s has no parent %s", d->key, d->parent));
    if (p) { const UINT e = dir_resolve(s, p, depth + 1); if (e) return e; }
    const WCHAR *def = r ? w_cell(s->db, t, r, "DefaultDir") : L"";
    if (!d->src) { part(def, 1, nm, 300); if (!p) d->src = wd(p_get(s, L"SourceDir")); else if (!wcscmp(nm, L".")) d->src = wd(p->src); else d->src = wfmt(L"%s%s\\", p->src, safe_name(nm) ? nm : L"_"); }
    const WCHAR *v = p_get(s, d->key); WCHAR *path;
    if (v[0]) { path = wfmt(v[wcslen(v) - 1] == '\\' ? L"%s" : L"%s\\", v); if (path[1] != ':' && !(path[0] == '\\' && path[1] == '\\')) { WCHAR *q = wfmt(L"The folder %s is not a full path: %s", d->key, path); free(path); return s_fail(s, q); } if (wcsstr(path, L"\\..\\") || wcsstr(path, L"\\.\\")) { WCHAR f[1024]; if (GetFullPathNameW(path, 1024, f, NULL)) wset(&path, wd(f)); } }
    else if (!p) path = wd(p_get(s, L"ROOTDRIVE")[0] ? p_get(s, L"ROOTDRIVE") : L"C:\\");
    else { part(def, 0, nm, 300); if (!wcscmp(nm, L".")) path = wd(p->path); else if (!safe_name(nm)) return s_fail(s, wfmt(L"The folder name \"%s\" (%s) is not allowed", nm, d->key)); else path = wfmt(L"%s%s\\", p->path, nm); }
    wset(&d->path, path); d->state = 2;
    p_set(s, d->key, path);
    return 0;
}
static int below(session *s, const dir_t *d, const WCHAR *key) { for (int i = 0; d && i < 60; i++) { if (!wcscmp(d->parent, key)) return 1; d = s_dir(s, d->parent); } return 0; }
UINT s_set_dir(session *s, const WCHAR *key, const WCHAR *path)
{
    dir_t *d = s_dir(s, key);
    if (!d) { p_set(s, key, path); return s->costed ? ERROR_DIRECTORY : 0; }
    p_set(s, key, path); d->state = 0;
    /* the folders below it that were made from it move along; those set by a property of their own stay */
    for (int i = 0; i < s->ndir; i++) { dir_t *q = &s->dir[i]; if (q != d && q->path && d->path && below(s, q, key) && !_wcsnicmp(q->path, d->path, wcslen(d->path))) { q->state = 0; p_set(s, q->key, NULL); } }
    if (s->costed) for (int i = 0; i < s->ndir; i++) { const UINT e = dir_resolve(s, &s->dir[i], 0); if (e) return e; }
    if (s->costed) s_dests(s);
    return 0;
}
void s_dests(session *s)                                      /* where each file goes */
{
    for (int i = 0; i < s->nfile; i++) { file_t *f = &s->file[i]; dir_t *d = f->c ? s_dir(s, f->c->dir) : NULL; const WCHAR *b = wcschr(f->name, '|'); wset(&f->dest, d && d->path ? wfmt(L"%s%s", d->path, b ? b + 1 : f->name) : NULL); }
}

/* ==== costing: folders, features, components, files =================================================== */
static UINT a_costinit(session *s)
{
    if (s->dir || s->comp) return 0;
    db_table *t = db_get(&s->db->d, "Directory");
    if (t) { s->dir = calloc(t->nr + 1, sizeof *s->dir); ROWS(t, r) { dir_t *d = &s->dir[s->ndir++]; d->key = w_cell(s->db, t, r, "Directory"); d->parent = w_cell(s->db, t, r, "Directory_Parent"); } }
    if ((t = db_get(&s->db->d, "Component"))) { s->comp = calloc(t->nr + 1, sizeof *s->comp); ROWS(t, r) { comp_t *c = &s->comp[s->ncomp++]; c->key = w_cell(s->db, t, r, "Component"); c->guid = w_cell(s->db, t, r, "ComponentId"); c->dir = w_cell(s->db, t, r, "Directory_"); c->attr = w_int(s->db, t, r, "Attributes", 0); c->cond = w_cell(s->db, t, r, "Condition"); c->keypath = w_cell(s->db, t, r, "KeyPath"); c->inst = ST_ABSENT; c->act = ST_UNKNOWN; } }
    if ((t = db_get(&s->db->d, "Feature"))) { s->feat = calloc(t->nr + 1, sizeof *s->feat); ROWS(t, r) { feat_t *f = &s->feat[s->nfeat++]; f->key = w_cell(s->db, t, r, "Feature"); f->parent = w_cell(s->db, t, r, "Feature_Parent"); f->level = w_int(s->db, t, r, "Level", 0); f->inst = ST_ABSENT; f->act = ST_UNKNOWN; } }
    if ((t = db_get(&s->db->d, "File"))) {
        s->file = calloc(t->nr + 1, sizeof *s->file);
        ROWS(t, r) { file_t *f = &s->file[s->nfile++]; f->key = w_cell(s->db, t, r, "File"); f->c = s_comp(s, w_cell(s->db, t, r, "Component_")); f->name = w_cell(s->db, t, r, "FileName"); f->ver = w_cell(s->db, t, r, "Version"); f->size = (uint32_t)w_int(s->db, t, r, "FileSize", 0); f->attr = w_int(s->db, t, r, "Attributes", 0); f->seq = w_int(s->db, t, r, "Sequence", 0);
            const WCHAR *b = wcschr(f->name, '|'); if (!f->c || !safe_name(b ? b + 1 : f->name)) return s_fail(s, wfmt(L"The file %s has a name that is not allowed or no component", f->key)); }
    }
    return 0;
}
/* what is there already of this product */
static void inst_states(session *s)
{
    WCHAR k[400], sq[40];
    if (!s->installed) return;
    product_key(s->code, s->machine, k, 400);
    HKEY root = s->machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, h; WCHAR *e = wcsrchr(k, '\\');
    if (e) wcscpy(e, L"\\Features");
    if (!RegOpenKeyExW(root, k, 0, KEY_READ, &h)) { for (int i = 0; i < s->nfeat; i++) { WCHAR v[600]; DWORD z = sizeof v - 2; if (!RegQueryValueExW(h, s->feat[i].key, NULL, NULL, (BYTE *)v, &z)) s->feat[i].inst = ST_LOCAL; } RegCloseKey(h); }
    squash(s->code, sq);
    for (int i = 0; i < s->ncomp; i++) { comp_t *c = &s->comp[i]; if (!c->guid[0]) continue; WCHAR ck[400]; comp_key(c->guid, s->machine, ck, 400); if (!RegOpenKeyExW(root, ck, 0, KEY_READ, &h)) { if (!RegQueryValueExW(h, sq, NULL, NULL, NULL, NULL)) c->inst = ST_LOCAL; RegCloseKey(h); } }
}
static int listed(const WCHAR *l, const WCHAR *f) { const size_t n = wcslen(f); for (const WCHAR *p = l; *p; ) { while (*p == ' ' || *p == ',') p++; const WCHAR *e = p; while (*e && *e != ',') e++; if ((size_t)(e - p) == n && !wcsncmp(p, f, n)) return 1; p = e; } return !_wcsicmp(l, L"ALL"); }
void s_select(session *s)                                     /* features and components: what is to happen to them */
{
    const WCHAR *rm = p_get(s, L"REMOVE"), *add = p_get(s, L"ADDLOCAL"), *re = p_get(s, L"REINSTALL"), *adv = p_get(s, L"ADDDEFAULT"), *src = p_get(s, L"ADDSOURCE");
    const int lvl = _wtoi(p_get(s, L"INSTALLLEVEL")), chosen = add[0] || adv[0] || src[0]; db_table *ct = db_get(&s->db->d, "Condition"), *fc = db_get(&s->db->d, "FeatureComponents");
    if (!s->costed) for (int i = 0; i < s->nfeat; i++) ROWS(ct, r) if (!wcscmp(w_cell(s->db, ct, r, "Feature_"), s->feat[i].key) && s_cond(s, w_cell(s->db, ct, r, "Condition")) == 1) s->feat[i].level = w_int(s->db, ct, r, "Level", 0);
    for (int i = 0; i < s->nfeat; i++) {
        feat_t *f = &s->feat[i]; int a = ST_UNKNOWN;
        if (listed(rm, f->key)) a = f->inst == ST_LOCAL || !s->installed ? ST_ABSENT : ST_UNKNOWN;
        else if (f->level > 0 && f->level <= 32767 && (listed(add, f->key) || listed(adv, f->key) || listed(src, f->key))) a = ST_LOCAL;
        else if (s->installed && f->inst == ST_LOCAL && listed(re, f->key)) a = ST_LOCAL;
        else if (!s->installed && !chosen && !rm[0] && f->level > 0 && f->level <= lvl) a = ST_LOCAL;
        f->act = a;
    }
    for (int n = 0; n < s->nfeat; n++) {                       /* a feature comes with its parents and does not come without them */
        int more = 0;
        for (int i = 0; i < s->nfeat; i++) { feat_t *f = &s->feat[i], *p = f->parent[0] && wcscmp(f->parent, f->key) ? s_feat(s, f->parent) : NULL; if (!p) continue;
            if (f->act == ST_LOCAL && p->act != ST_LOCAL && p->inst != ST_LOCAL) { if (chosen && p->level > 0) p->act = ST_LOCAL; else f->act = ST_UNKNOWN; more = 1; }
            if (p->act == ST_ABSENT && f->inst == ST_LOCAL && f->act != ST_ABSENT) { f->act = ST_ABSENT; more = 1; } }
        if (!more) break;
    }
    int left = 0; for (int i = 0; i < s->nfeat; i++) if (s->feat[i].act == ST_LOCAL || (s->feat[i].inst == ST_LOCAL && s->feat[i].act != ST_ABSENT)) left = 1;
    s->uninstalling = s->installed && !left && rm[0];
    if (s->uninstalling) p_set(s, L"REMOVE", L"ALL");          /* the last feature goes: conditions look for exactly this */
    for (int i = 0; i < s->ncomp; i++) {
        comp_t *c = &s->comp[i]; int want = 0, again = 0;
        ROWS(fc, r) if (!wcscmp(w_cell(s->db, fc, r, "Component_"), c->key)) { feat_t *f = s_feat(s, w_cell(s->db, fc, r, "Feature_")); if (!f) continue; if (f->act == ST_LOCAL) want = again = 1; else if (f->inst == ST_LOCAL && f->act != ST_ABSENT) want = 1; }
        if (!s->costed || c->attr & 0x40) c->on = s_cond(s, c->cond) != 0;                                        /* msidbComponentAttributesTransitive: asked again */
        if (want && !c->on && c->inst != ST_LOCAL) want = 0;
        if (want && c->attr & 0x40 && !c->on) want = 0;
        c->act = want ? (again || c->inst != ST_LOCAL ? ST_LOCAL : ST_UNKNOWN) : c->inst == ST_LOCAL ? ST_ABSENT : ST_UNKNOWN;
    }
}
UINT s_feature(session *s, const WCHAR *k, int st)
{
    feat_t *f = s_feat(s, k); if (!f) return ERROR_UNKNOWN_FEATURE;
    const WCHAR *n = st == ST_ABSENT ? L"REMOVE" : L"ADDLOCAL", *o = p_get(s, n);
    if (!s->costed) return ERROR_INSTALL_FAILURE;
    if (!s->installed && !p_get(s, L"ADDLOCAL")[0]) { WCHAR *l = wd(L""); for (int i = 0; i < s->nfeat; i++) if (s->feat[i].act == ST_LOCAL && &s->feat[i] != f) wset(&l, wfmt(L"%s%s%s", l, l[0] ? L"," : L"", s->feat[i].key)); if (st != ST_ABSENT) wset(&l, wfmt(L"%s%s%s", l, l[0] ? L"," : L"", k)); p_set(s, L"ADDLOCAL", l); free(l); }
    else if (!listed(o, k)) { WCHAR *l = wfmt(L"%s%s%s", o, o[0] ? L"," : L"", k); p_set(s, n, l); free(l); }
    s_select(s);
    return 0;
}
static UINT a_costfinal(session *s)
{
    UINT e = a_costinit(s);
    if (e || s->costed) return e;
    s_folders_unless_set(s);
    inst_states(s);
    if (s->installed) for (int i = 0; i < s->ncomp; i++) {     /* a product that is here has its folders where its components are, whatever the package would choose */
        comp_t *c = &s->comp[i]; if (c->inst != ST_LOCAL || c->attr & 4 || p_get(s, c->dir)[0]) continue;
        const file_t *f = c->attr & 0x20 ? NULL : s_file(s, c->keypath); WCHAR *k = comp_path(c->guid, s->code), *e_ = k && f ? wcsrchr(k, '\\') : NULL;
        if (k && k[0] && k[1] == ':' && (e_ || !c->keypath[0])) { if (e_) e_[1] = 0; p_set(s, c->dir, k); }
        free(k);
    }
    for (int i = 0; i < s->ndir && !e; i++) e = dir_resolve(s, &s->dir[i], 0);
    if (e) return e;
    s_dests(s); s_select(s); s->costed = 1;
    p_set(s, L"CostingComplete", L"1");
    return 0;
}
void s_folders_unless_set(session *s) { (void)s; }             /* (the standard folders are properties already) */

/* ==== the sequences ================================================================================== */
typedef struct { const WCHAR *a, *c; int n; } seq;
static int cmp_seq(const void *a, const void *b) { return ((const seq *)a)->n - ((const seq *)b)->n; }
UINT s_action(session *s, const WCHAR *n)
{
    static const struct { const WCHAR *n; UINT (*f)(session *); } own[] = { { L"CostInitialize", a_costinit }, { L"CostFinalize", a_costfinal }, { L"FileCost", a_nothing } };
    db_table *t = db_get(&s->db->d, "CustomAction"); uint32_t *r = w_find(s->db, t, n); UINT e = 0; int known = 1;
    if (++s->depth > 40) return s_fail(s, wd(L"The actions call each other without end"));
    mlog(L"Action start: %s.", n);
    ui_action(s, n);
    if (ui_cancelled(s)) e = ERROR_INSTALL_USEREXIT;
    else if (r) e = custom_action(s, n, w_int(s->db, t, r, "Type", 0), w_cell(s->db, t, r, "Source"), w_cell(s->db, t, r, "Target"));
    else {
        known = 0;
        for (unsigned i = 0; i < sizeof own / sizeof *own && !known; i++) if (!wcscmp(own[i].n, n)) { e = own[i].f(s); known = 1; }
        if (!known && std_action(s, n, &e)) known = 1;
        if (!known && !wcscmp(n, L"INSTALL")) { e = s_sequence(s, "InstallExecuteSequence"); known = 1; }
        if (!known && !wcscmp(n, L"ExecuteAction")) { e = s_sequence(s, "InstallExecuteSequence"); known = 1; }
    }
    mlog(L"Action ended: %s. Return value %d.%s", n, e == 0 ? 1 : e == ERROR_INSTALL_USEREXIT ? 2 : 3, known ? L"" : L" (a dialog, or not known here: nothing done)");
    s->depth--;
    return e;
}
UINT s_sequence(session *s, const char *table)
{
    db_table *t = db_get(&s->db->d, table); UINT e = 0; int n = 0;
    if (!t) { mlog(L"The package has no %s", !strcmp(table, "InstallExecuteSequence") ? L"InstallExecuteSequence" : L"InstallUISequence"); return !strcmp(table, "InstallExecuteSequence") ? ERROR_INSTALL_PACKAGE_INVALID : s_sequence(s, "InstallExecuteSequence"); }
    seq *q = calloc(t->nr + 1, sizeof *q); if (!q) abort();
    ROWS(t, r) { const int k = w_int(s->db, t, r, "Sequence", 0); if (k > 0) { q[n].a = w_cell(s->db, t, r, "Action"); q[n].c = w_cell(s->db, t, r, "Condition"); q[n++].n = k; } }
    qsort(q, (size_t)n, sizeof *q, cmp_seq);
    for (int i = 0; i < n && !e; i++) {
        const int k = s_cond(s, q[i].c);
        if (k < 0) mlog(L"The condition of %s is not one: %s", q[i].a, q[i].c);
        if (k != 1) { mlog(L"Skipping action: %s (condition is false)", q[i].a); continue; }
        e = s_action(s, q[i].a);
        if (e == ERROR_NO_MORE_ITEMS) { e = 0; break; }       /* a custom action: enough, all is well (259) */
    }
    free(q);
    return e;
}
