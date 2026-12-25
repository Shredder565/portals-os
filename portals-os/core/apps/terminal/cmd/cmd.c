/*
 * cmd.exe - the command interpreter of Portals Core. terminal.exe starts it; it also runs on the kernel's text
 * console, and programs (npm, pip, make, ninja, build tools) run their command lines through "cmd /d /s /c ...".
 *
 * How a line is worked on, in the order Windows does it:
 *   1. %VAR%, %VAR:~2,3%, %VAR:a=b%, %1, %*, %~dp0 ... are replaced in the text as it is read (expand);
 *   2. the parser (parse_*) makes a tree of it: & && || | ( ) if for, redirections, ^ escapes, quotes. An open
 *      parenthesis or a ^ at the end reads the next line. So %VAR% inside a block has the value from before the block;
 *   3. run() walks the tree: the variables of "for" are put in, then !VAR! if delayed expansion is on, then the
 *      command is a built-in one, a batch file or a program (CreateProcess, waited for).
 * Batch files have labels, goto, call (also call :label), shift, exit /b, setlocal / endlocal. The two sides of a
 * pipe run in processes of their own. Not there: file associations (a document's name does not start a program), mklink, assoc,
 * ftype, dir's sorting and column switches. Text is UTF-8.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <io.h>
#include <fcntl.h>

#define PMAX 1100                            /* a path */
#define LMAX 32768                           /* a command line */

static int rc;                              /* ERRORLEVEL */
static int in_window;                       /* attached to a terminal window (VT sequences work) */
static int echo_on = 1, leaving, delayed, jump;      /* jump: goto or exit /b: the rest of the current line does not run */

typedef struct batch { struct batch *up; char *text, *at; char *arg[128]; char *all, *own; char file[PMAX]; int shift, quit, sub; } batch;
static batch *bat;
static char *for_val[128];                   /* the variables of the loops that run (by letter) */

static char *skip(const char *s) { while (*s == ' ' || *s == '\t') s++; return (char *)s; }
static char *skipd(const char *s) { while (*s && strchr(" \t,;=", *s)) s++; return (char *)s; }
static void trim(char *s) { size_t n = strlen(s); while (n && strchr(" \t\r\n", s[n - 1])) s[--n] = 0; }
static char *unquote(char *s) { s = skip(s); trim(s); size_t n = strlen(s); if (n >= 2 && s[0] == '"' && s[n - 1] == '"') { s[n - 1] = 0; s++; } return s; }
static void strip_quotes(char *s) { char *o = s; for (; *s; s++) if (*s != '"') *o++ = *s; *o = 0; }
static void *need(void *p) { if (!p) { fprintf(stderr, "Out of memory.\n"); exit(8); } return p; }
static char *sdup(const char *s) { return need(_strdup(s)); }
static void complain(const char *text) { fflush(stdout); fprintf(stderr, "%s\n", text); }
static int syntax(void) { complain("The syntax of the command is incorrect."); return rc = 1; }
static int last_error(const char *what)
{
    DWORD e = GetLastError();
    const char *m = e == 2 ? "The system cannot find the file specified." : e == 3 ? "The system cannot find the path specified." :
                    e == 5 ? "Access is denied." : e == 183 || e == 80 ? "A file with that name already exists." :
                    e == 145 ? "The directory is not empty." : e == 32 ? "The process cannot access the file because it is being used by another process." :
                    e == 112 ? "There is not enough space on the disk." : NULL;
    fflush(stdout);
    if (m) fprintf(stderr, "%s\n", m); else fprintf(stderr, "%s failed (error %lu).\n", what, e);
    return rc = 1;
}

/* ==== growing text ==== */
typedef struct { char *p; size_t n, cap; } text;
static void add_n(text *t, const char *s, size_t n)
{
    if (t->n + n + 1 > t->cap) { t->cap = (t->n + n + 64) * 2; t->p = need(realloc(t->p, t->cap)); }
    memcpy(t->p + t->n, s, n); t->n += n; t->p[t->n] = 0;
}
static void add(text *t, const char *s) { add_n(t, s, strlen(s)); }
static void add_c(text *t, char c) { add_n(t, &c, 1); }
static char *done(text *t) { if (!t->p) add_n(t, "", 0); return t->p; }

/* ==== step 1: %...% ==== */
static const char *var_value(const char *name, char *num)          /* num: 2 * PMAX bytes for the computed ones */
{
    static char big[LMAX];
    DWORD n = GetEnvironmentVariableA(name, big, sizeof big);
    if (n || GetLastError() == ERROR_SUCCESS) return big;
    SYSTEMTIME st;
    if (!_stricmp(name, "ERRORLEVEL")) sprintf(num, "%d", rc);
    else if (!_stricmp(name, "CD")) GetCurrentDirectoryA(PMAX, num);
    else if (!_stricmp(name, "RANDOM")) sprintf(num, "%d", rand() & 32767);
    else if (!_stricmp(name, "CMDEXTVERSION")) strcpy(num, "2");
    else if (!_stricmp(name, "CMDCMDLINE")) snprintf(num, 2 * PMAX, "%s", GetCommandLineA());
    else if (!_stricmp(name, "DATE")) { GetLocalTime(&st); if (!GetDateFormatA(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, NULL, num, 64)) sprintf(num, "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay); }
    else if (!_stricmp(name, "TIME")) { GetLocalTime(&st); sprintf(num, "%2d:%02d:%02d.%02d", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds / 10); }
    else return NULL;
    return num;
}
/* the inside of %...% or !...!: NAME, NAME:~from,length, NAME:old=new, NAME:*old=new. 0: no such variable */
static int var_text(const char *in, size_t len, text *o)
{
    char *spec = need(malloc(len + 1)), num[2 * PMAX];
    memcpy(spec, in, len); spec[len] = 0;
    char *c = strchr(spec, ':');
    const char *v = var_value(spec, num);
    if (v || !c || c == spec) { if (v) add(o, v); free(spec); return v != NULL; }
    *c++ = 0;
    v = var_value(spec, num);
    if (!v) { free(spec); return 0; }
    char *val = sdup(v);
    long L = (long)strlen(val);
    if (*c == '~') {
        char *e;
        long from = strtol(c + 1, &e, 0), n = L;
        if (*e == ',') n = strtol(e + 1, &e, 0);
        if (from < 0) from += L;
        if (from < 0) from = 0;
        if (from > L) from = L;
        if (n < 0) n = L - from + n;
        if (n < 0) n = 0;
        if (n > L - from) n = L - from;
        add_n(o, val + from, (size_t)n);
    } else {
        char *eq = strchr(c + 1, '=');
        int star = *c == '*';
        if (!eq) add(o, val);
        else {
            *eq++ = 0;
            c += star;
            size_t cl = strlen(c);
            char *p = val;
            while (*p && cl) {
                char *hit = NULL;
                for (char *q = p; *q; q++) if (!_strnicmp(q, c, cl)) { hit = q; break; }
                if (!hit) break;
                if (!star) add_n(o, p, (size_t)(hit - p));
                add(o, eq);
                p = hit + cl;
                if (star) break;
            }
            add(o, p);
        }
    }
    free(val); free(spec);
    return 1;
}
static const char *batch_arg(char c);
/* %~fdpnxsatz$PATH:v : a file name's parts. s is just after the '~'; val finds the variable's value */
static const char *with_mods(const char *s, const char *(*val)(char), text *o)
{
    const char *m = s, *v = NULL, *path = NULL, *path_end = NULL;
    while (*s && strchr("fdpnxsatzFDPNXSATZ", *s)) s++;
    if (*s == '$') { const char *c = strchr(s, ':'); if (c) { path = s + 1; path_end = c; s = c + 1; } }
    const char *mods_end = path ? path - 1 : s;
    if (*s) v = val(*s);
    while (!v && !path && s > m) { s--; v = val(*s); mods_end = s; }          /* the last letter was the variable */
    if (!v) return NULL;
    char *t = sdup(v), full[PMAX] = "", *u = unquote(t);
    int f = 0, d = 0, p = 0, n = 0, x = 0, a = 0, tm = 0, z = 0;
    for (const char *k = m; k < mods_end; k++) switch (*k | 32) { case 'f': f = 1; break; case 'd': d = 1; break; case 'p': p = 1; break; case 'n': n = 1; break; case 'x': x = 1; break; case 'a': a = 1; break; case 't': tm = 1; break; case 'z': z = 1; break; }
    if (path) {
        char name[128], list[LMAX];
        size_t l = (size_t)(path_end - path);
        if (l > 127) l = 127;
        memcpy(name, path, l); name[l] = 0;
        if (!GetEnvironmentVariableA(name, list, sizeof list) || !SearchPathA(list, u, NULL, PMAX, full, NULL)) { free(t); return s + 1; }
        if (!(d || p || n || x)) f = 1;
    }
    if (!f && !d && !p && !n && !x && !a && !tm && !z) { add(o, u); free(t); return s + 1; }
    if (val == batch_arg && *s == '0' && !bat->shift) snprintf(full, sizeof full, "%s", bat->file);      /* the file, also in a called :label */
    if (!full[0] && (!*u || !GetFullPathNameA(u, PMAX, full, NULL))) snprintf(full, sizeof full, "%s", u);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    int have = (a || tm || z) && GetFileAttributesExA(full, GetFileExInfoStandard, &fa);
    char b[64];
    if (have && a) { sprintf(b, "%c%c%c%c%c------", fa.dwFileAttributes & 16 ? 'd' : '-', fa.dwFileAttributes & 1 ? 'r' : '-', fa.dwFileAttributes & 32 ? 'a' : '-', fa.dwFileAttributes & 2 ? 'h' : '-', fa.dwFileAttributes & 4 ? 's' : '-'); add(o, b); if (tm || z || f || d || p || n || x) add(o, " "); }
    if (have && tm) { FILETIME l; SYSTEMTIME st; FileTimeToLocalFileTime(&fa.ftLastWriteTime, &l); FileTimeToSystemTime(&l, &st); sprintf(b, "%02d/%02d/%04d %02d:%02d", st.wMonth, st.wDay, st.wYear, st.wHour, st.wMinute); add(o, b); if (z || f || d || p || n || x) add(o, " "); }
    if (have && z) { sprintf(b, "%llu", (unsigned long long)fa.nFileSizeHigh << 32 | fa.nFileSizeLow); add(o, b); if (f || d || p || n || x) add(o, " "); }
    char *base = strrchr(full, '\\'), *dot;
    base = base ? base + 1 : full;
    dot = strrchr(base, '.');
    if (f) add(o, full);
    else {
        if (d && full[1] == ':') add_n(o, full, 2);
        if (p) { char *from = full[1] == ':' ? full + 2 : full; add_n(o, from, (size_t)(base - from)); }
        if (n) add_n(o, base, dot ? (size_t)(dot - base) : strlen(base));
        if (x && dot) add(o, dot);
    }
    free(t);
    return s + 1;
}
static const char *batch_arg(char c)
{
    if (c < '0' || c > '9' || !bat) return NULL;
    int i = c - '0' + (c == '0' && !bat->shift ? 0 : bat->shift);
    return i < 128 && bat->arg[i] ? bat->arg[i] : "";
}
static const char *loop_var(char c) { return c > 32 && c < 127 ? for_val[(int)c] : NULL; }

static char *expand(const char *s)
{
    text o = { 0 };
    while (*s) {
        if (*s != '%') { const char *e = strchr(s, '%'); size_t n = e ? (size_t)(e - s) : strlen(s); add_n(&o, s, n); s += n; continue; }
        if (bat) {
            if (s[1] == '%') { add_c(&o, '%'); s += 2; continue; }
            if (s[1] == '*') { add(&o, bat->all); s += 2; continue; }
            if (isdigit((unsigned char)s[1])) { add(&o, batch_arg(s[1])); s += 2; continue; }
            if (s[1] == '~') { const char *e = with_mods(s + 2, batch_arg, &o); if (e) { s = e; continue; } }
        }
        const char *e = strchr(s + 1, '%');
        if (!e || e == s + 1) { add_c(&o, '%'); s++; if (!bat && *s == '%') { add_c(&o, '%'); s++; } continue; }
        if (var_text(s + 1, (size_t)(e - s - 1), &o)) { s = e + 1; continue; }
        if (bat) { const char *c = memchr(s + 1, ':', (size_t)(e - s - 1)); s = c && c > s + 1 ? c + 1 : e + 1; if (c && c[1] == '~') s = e + 1; }     /* undefined: nothing */
        else { add_c(&o, '%'); s++; }                        /* on the command line it stays */
    }
    return done(&o);
}
/* step 3: the loops' variables, then !VAR! */
static char *fill(const char *s)
{
    text o = { 0 };
    while (*s) {
        if (*s == '%' && s[1] == '~') { const char *e = with_mods(s + 2, loop_var, &o); if (e) { s = e; continue; } }
        else if (*s == '%' && s[1] && loop_var(s[1])) { add(&o, loop_var(s[1])); s += 2; continue; }
        add_c(&o, *s++);
    }
    char *t = done(&o);
    if (!delayed || !strchr(t, '!')) return t;
    text d = { 0 };
    for (char *p = t; *p; ) {
        if (*p == '^' && p[1]) { add_c(&d, p[1]); p += 2; continue; }
        if (*p != '!') { add_c(&d, *p++); continue; }
        char *e = strchr(p + 1, '!');
        if (!e) { p++; continue; }
        if (e > p + 1) var_text(p + 1, (size_t)(e - p - 1), &d);
        p = e + 1;
    }
    free(t);
    return done(&d);
}

/* ==== step 2: the parser ==== */
enum { N_CMD, N_BLOCK, N_SEQ, N_AND, N_OR, N_PIPE, N_IF, N_FOR };
typedef struct redir_node { struct redir_node *next; int fd, mode; char *name; } redir_node;    /* mode: '<' '>' 'a' (append) '&' (name = the other descriptor) */
typedef struct node {
    int type, quiet;
    char *s;                                 /* N_CMD: the command; N_FOR: the text in ( ) */
    size_t r0, r1;                           /* where it is in the line (a pipe gives that text to another cmd) */
    redir_node *redir;
    struct node *a, *b;
    int ic, neg; char *op, *x, *y;           /* N_IF: x op y; op "exist", "defined", "errorlevel": x only */
    char kind, var; char *opts;              /* N_FOR: 0, 'l', 'f', 'd', 'r' */
} node;
typedef struct { text t; size_t at; int depth, bad; char *(*more)(int); void *mem[4096]; int nmem; } parser;
static void *keep(parser *p, void *m) { if (p->nmem < 4096) p->mem[p->nmem++] = m; return m; }
static node *mk(parser *p, int type) { node *n = keep(p, need(calloc(1, sizeof *n))); n->type = type; n->r0 = p->at; return n; }
#define CH(p) ((p)->t.p[(p)->at])
#define CH1(p) ((p)->t.p[(p)->at + 1])
static int more_line(parser *p)                             /* the next line belongs to this one */
{
    char *l = p->more ? p->more(1) : NULL;
    if (!l) return 0;
    add_c(&p->t, '\n');
    add(&p->t, l);
    free(l);
    return 1;
}
static void blanks(parser *p, int lines)
{
    for (;;) {
        char c = CH(p);
        if (c == ' ' || c == '\t' || (lines && c == '\n')) { p->at++; continue; }
        if (!c && lines && more_line(p)) continue;
        if (c == '^' && !CH1(p) && more_line(p)) { p->at += 2; continue; }
        return;
    }
}
static int is_word(parser *p, const char *w)                /* the word w, then no letter */
{
    size_t l = strlen(w);
    return !_strnicmp(p->t.p + p->at, w, l) && !isalnum((unsigned char)p->t.p[p->at + l]) && p->t.p[p->at + l] != '_' && p->t.p[p->at + l] != '.' && p->t.p[p->at + l] != '\\';
}
/* one word, quotes kept, ^ removed; ends at a blank, an operator, or "==" */
static char *word(parser *p, int cond)
{
    text o = { 0 };
    int q = 0;
    for (;;) {
        char c = CH(p);
        if (!c || c == '\n') break;
        if (c == '^' && !q) { p->at++; if (!CH(p)) { if (!more_line(p)) break; p->at++; } add_c(&o, CH(p)); p->at++; continue; }
        if (c == '"') q = !q;
        if (!q && (strchr(" \t&|<>", c) || (c == ')' && p->depth) || (cond && c == '=' && CH1(p) == '=') || (!cond && strchr(",;=", c)))) break;
        add_c(&o, c);
        p->at++;
    }
    return keep(p, done(&o));
}
static int parse_redir(parser *p, node *n, int fd)           /* at < or > */
{
    redir_node *r = keep(p, need(calloc(1, sizeof *r))), **e = &n->redir;
    char c = CH(p);
    r->fd = fd >= 0 ? fd : c == '<' ? 0 : 1;
    r->mode = c;
    p->at++;
    if (c == '>' && CH(p) == '>') { r->mode = 'a'; p->at++; }
    if (CH(p) == '&') { p->at++; r->mode = '&'; char t[2] = { CH(p), 0 }; if (!isdigit((unsigned char)t[0])) return p->bad = 1; p->at++; r->name = keep(p, sdup(t)); }
    else { blanks(p, 0); r->name = word(p, 0); if (!r->name[0]) return p->bad = 1; }
    while (*e) e = &(*e)->next;
    *e = r;
    return 0;
}
static node *parse_line(parser *p);
static node *parse_cmd(parser *p);
static node *body(parser *p)                                /* of if and for: ( ... ), or the rest of the line */
{
    blanks(p, 0);
    if (CH(p) == '(' || (CH(p) == '@' && CH1(p) == '(')) return parse_cmd(p);
    return parse_line(p);
}
static node *parse_if(parser *p)
{
    node *n = mk(p, N_IF);
    p->at += 2;
    blanks(p, 0);
    if (!_strnicmp(p->t.p + p->at, "/i", 2)) { n->ic = 1; p->at += 2; blanks(p, 0); }
    if (is_word(p, "not")) { n->neg = 1; p->at += 3; blanks(p, 0); }
    char *w = word(p, 1);
    blanks(p, 0);
    if (!_stricmp(w, "exist") || !_stricmp(w, "defined") || !_stricmp(w, "errorlevel") || !_stricmp(w, "cmdextversion")) { n->op = w; n->x = word(p, 1); }
    else {
        n->x = w;
        if (CH(p) == '=' && CH1(p) == '=') { p->at += 2; while (CH(p) == '=') p->at++; n->op = "=="; blanks(p, 0); }
        else { n->op = word(p, 1); static const char *const ops[] = { "equ", "neq", "lss", "leq", "gtr", "geq" }; int ok = 0; for (int i = 0; i < 6; i++) ok |= !_stricmp(n->op, ops[i]); if (!ok) { p->bad = 1; return n; } blanks(p, 0); }
        n->y = word(p, 1);
    }
    blanks(p, 0);
    if (!CH(p) || CH(p) == '\n' || CH(p) == ')') { p->bad = 1; return n; }
    int paren = CH(p) == '(' || (CH(p) == '@' && CH1(p) == '(');
    n->a = body(p);
    if (p->bad) return n;
    size_t was = p->at;
    blanks(p, 0);
    if (is_word(p, "else") && (paren || p->depth)) { p->at += 4; n->b = body(p); if (!n->b) p->bad = 1; }
    else p->at = was;
    n->r1 = p->at;
    return n;
}
static node *parse_for(parser *p)
{
    node *n = mk(p, N_FOR);
    p->at += 3;
    blanks(p, 0);
    n->opts = "";
    while (CH(p) == '/') {
        n->kind = (char)tolower((unsigned char)CH1(p));
        p->at += 2;
        blanks(p, 0);
        if (!strchr("lfdr", n->kind)) { p->bad = 1; return n; }
        if ((n->kind == 'f' || n->kind == 'r') && CH(p) != '%') { n->opts = word(p, 1); blanks(p, 0); }
    }
    if (CH(p) != '%' || !CH1(p)) { p->bad = 1; return n; }
    p->at++;
    if (CH(p) == '%') p->at++;
    n->var = CH(p); p->at++;
    blanks(p, 0);
    if (!is_word(p, "in")) { p->bad = 1; return n; }
    p->at += 2;
    blanks(p, 0);
    if (CH(p) != '(') { p->bad = 1; return n; }
    p->at++;
    text o = { 0 };
    int q = 0;
    for (;;) {
        char c = CH(p);
        if (!c) { if (!more_line(p)) { p->bad = 1; break; } continue; }
        if (c == '^' && !q && CH1(p)) { if (n->kind == 'f') { add_c(&o, c); } p->at++; add_c(&o, CH(p)); p->at++; continue; }
        if (c == '"') q = !q;
        if (c == '\n') { q = 0; c = ' '; }
        if (c == ')' && !q) break;
        add_c(&o, c);
        p->at++;
    }
    n->s = keep(p, done(&o));
    if (p->bad) return n;
    p->at++;
    blanks(p, 0);
    if (!is_word(p, "do")) { p->bad = 1; return n; }
    p->at += 2;
    n->a = body(p);
    if (!n->a) p->bad = 1;
    n->r1 = p->at;
    return n;
}
static void take_redirs(parser *p, node *n)                  /* after ( ... ) */
{
    while (!p->bad) {
        blanks(p, 0);
        char c = CH(p);
        if (isdigit((unsigned char)c) && (CH1(p) == '<' || CH1(p) == '>')) { p->at++; parse_redir(p, n, c - '0'); }
        else if (c == '<' || c == '>') parse_redir(p, n, -1);
        else return;
    }
}
static node *parse_cmd(parser *p)
{
    blanks(p, 0);
    int quiet = 0;
    while (CH(p) == '@') { quiet = 1; p->at++; blanks(p, 0); }
    char c = CH(p);
    if (!c || c == '\n' || c == '&' || c == '|' || (c == ')' && p->depth)) { if (c == '&' || c == '|') p->bad = 1; return NULL; }
    node *n;
    if (c == '(') {
        n = mk(p, N_BLOCK);
        n->quiet = quiet;
        p->at++;
        p->depth++;
        node **tail = &n->a;
        for (;;) {
            blanks(p, 1);
            if (p->bad || !CH(p)) { p->bad = 1; return n; }
            if (CH(p) == ')') break;
            if (CH(p) == ':') { while (CH(p) && CH(p) != '\n') p->at++; continue; }      /* a label or a :: remark */
            node *l = parse_line(p);
            if (p->bad) return n;
            if (l) { node *s = mk(p, N_SEQ); s->a = l; *tail = s; tail = &s->b; }
        }
        p->at++;
        p->depth--;
        take_redirs(p, n);
        n->r1 = p->at;
        return n;
    }
    if (is_word(p, "if") && p->t.p[p->at + 2] != '=') { n = parse_if(p); n->quiet = quiet; return n; }
    if (is_word(p, "for") && p->t.p[p->at + 3] != '=') { n = parse_for(p); n->quiet = quiet; return n; }
    n = mk(p, N_CMD);
    n->quiet = quiet;
    if (is_word(p, "rem")) { while (CH(p) && CH(p) != '\n') p->at++; n->s = "rem"; n->r1 = p->at; return n; }
    text o = { 0 };
    int q = 0;
    while (!p->bad) {
        c = CH(p);
        if (!c || c == '\n') break;
        if (c == '^' && !q) {
            p->at++;
            if (!CH(p)) { if (!more_line(p)) break; p->at++; if (!CH(p)) break; }
            if (delayed && CH(p) == '!') add_c(&o, '^');
            add_c(&o, CH(p)); p->at++;
            continue;
        }
        if (c == '"') q = !q;
        if (!q) {
            if (c == '&' || c == '|' || (c == ')' && p->depth)) break;
            if (c == '<' || c == '>') {
                int fd = -1;
                if (o.n && isdigit((unsigned char)o.p[o.n - 1]) && p->t.p[p->at - 1] == o.p[o.n - 1] && (o.n == 1 || strchr(" \t", o.p[o.n - 2]))) { fd = o.p[--o.n] - '0'; o.p[o.n] = 0; }
                parse_redir(p, n, fd);
                continue;
            }
        }
        add_c(&o, c);
        p->at++;
    }
    n->s = keep(p, done(&o));
    n->r1 = p->at;
    return n;
}
static node *join(parser *p, int type, node *a, node *b) { node *n = mk(p, type); n->a = a; n->b = b; n->r0 = a->r0; n->r1 = p->at; if (!b) p->bad = 1; return n; }
static node *parse_pipe(parser *p)
{
    node *a = parse_cmd(p);
    while (a && !p->bad) { blanks(p, 0); if (CH(p) != '|' || CH1(p) == '|') break; p->at++; a = join(p, N_PIPE, a, parse_cmd(p)); }
    return a;
}
static node *parse_and(parser *p)
{
    node *a = parse_pipe(p);
    while (a && !p->bad) { blanks(p, 0); if (CH(p) != '&' || CH1(p) != '&') break; p->at += 2; a = join(p, N_AND, a, parse_pipe(p)); }
    return a;
}
static node *parse_or(parser *p)
{
    node *a = parse_and(p);
    while (a && !p->bad) { blanks(p, 0); if (CH(p) != '|' || CH1(p) != '|') break; p->at += 2; a = join(p, N_OR, a, parse_and(p)); }
    return a;
}
static node *parse_line(parser *p)                          /* up to the end of the line (or the closing parenthesis) */
{
    node *a = parse_or(p);
    while (a && !p->bad) {
        blanks(p, 0);
        if (CH(p) != '&') break;
        p->at++;
        node *b = parse_or(p), *n = mk(p, N_SEQ);            /* "a &" is allowed */
        n->a = a; n->b = b; n->r0 = a->r0; n->r1 = p->at;
        a = n;
    }
    return a;
}

/* ==== step 3: running it ==== */
typedef struct { int fd, save; HANDLE old; } redir;
static const DWORD std_id[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
static void put_std(int fd, int from, redir *r)            /* descriptor from becomes 0, 1 or 2 for us and the programs we start */
{
    fflush(stdout); fflush(stderr);
    r->fd = fd; r->old = GetStdHandle(std_id[fd]);
    r->save = _dup(fd);
    _dup2(from, fd);
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetStdHandle(std_id[fd], h);
}
static void undo_std(redir *r, int n)
{
    fflush(stdout); fflush(stderr);
    while (n--) { if (r[n].save >= 0) { _dup2(r[n].save, r[n].fd); _close(r[n].save); } else _close(r[n].fd); SetStdHandle(std_id[r[n].fd], r[n].old); }
}
static int redirect(const redir_node *l, redir *r, int max)   /* how many were done, or -1 */
{
    int n = 0;
    for (; l; l = l->next) {
        if (l->fd > 2 || n >= max) { undo_std(r, n); syntax(); return -1; }
        if (l->mode == '&') { int from = l->name[0] - '0'; if (from != l->fd) put_std(l->fd, from, &r[n++]); continue; }
        char *name = fill(l->name);
        strip_quotes(name);
        int f = _open(name, l->mode == '<' ? _O_RDONLY | _O_BINARY : _O_WRONLY | _O_CREAT | _O_BINARY | (l->mode == 'a' ? _O_APPEND : _O_TRUNC), 0600);
        if (f < 0) { undo_std(r, n); last_error(name); free(name); return -1; }
        free(name);
        put_std(l->fd, f, &r[n++]);
        _close(f);
    }
    return n;
}

static int spawn(const char *app, char *line, HANDLE *proc, DWORD flags, const char *dir)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    fflush(stdout);
    if (!CreateProcessA(app, line, NULL, NULL, TRUE, flags, NULL, dir, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    *proc = pi.hProcess;
    return 1;
}
static const char *self(void) { static char me[PMAX]; if (!me[0]) GetModuleFileNameA(NULL, me, PMAX); return me; }

static int is_file(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static int kind_of(const char *path) { size_t l = strlen(path); return l > 4 && (!_stricmp(path + l - 4, ".bat") || !_stricmp(path + l - 4, ".cmd")) ? 2 : 1; }
static int try_name(const char *dir, const char *name, char *path)       /* the name itself if it has an extension, then with those of PATHEXT */
{
    char ext[1024], base[PMAX];
    size_t dl = strlen(dir);
    snprintf(base, sizeof base - 16, "%s%s%s", dir, dl && dir[dl - 1] != '\\' && dir[dl - 1] != '/' ? "\\" : "", name);
    for (char *c = base; *c; c++) if (*c == '/') *c = '\\';
    const char *b = strrchr(base, '\\');
    if (strchr(b ? b : base, '.') && is_file(base)) { snprintf(path, PMAX, "%s", base); return kind_of(path); }
    if (!GetEnvironmentVariableA("PATHEXT", ext, sizeof ext)) strcpy(ext, ".COM;.EXE;.BAT;.CMD");
    size_t l = strlen(base);
    for (char *e = strtok(ext, ";"); e; e = strtok(NULL, ";")) {
        if (strlen(e) > 8 || (_stricmp(e, ".com") && _stricmp(e, ".exe") && _stricmp(e, ".bat") && _stricmp(e, ".cmd"))) continue;       /* what we can start */
        strcpy(base + l, e);
        if (is_file(base)) { snprintf(path, PMAX, "%s", base); return kind_of(path); }
    }
    return 0;
}
/* the program a command line names: 1 = a program (path), 2 = a batch file (path) */
static int find_command(const char *line, char *path, char **rest)
{
    char name[PMAX];
    int n = 0;
    const char *p = line;
    for (int q = 0; *p && (q || !strchr(" \t,;=", *p)) && n < PMAX - 1; p++) {
        if (*p == '"') { q = !q; continue; }
        if (*p == '/' && !q && n) {                          /* a switch right after the name, or a path with slashes? */
            char t[PMAX];
            size_t m = strcspn(p, " \t\"");
            int k = snprintf(t, sizeof t, "%.*s%.*s", n, name, (int)m, p);
            if (k > 0 && k < PMAX && try_name("", t, path)) { *rest = (char *)p + m; return kind_of(path); }
            if (name[n - 1] != ':' && name[n - 1] != '.' && !memchr(name, '\\', (size_t)n)) break;
        }
        name[n++] = *p;
    }
    name[n] = 0;
    *rest = (char *)p;
    if (!n) return 0;
    if (strpbrk(name, "\\/:")) return try_name("", name, path);
    char cur[PMAX] = "";
    GetCurrentDirectoryA(PMAX, cur);
    int r = try_name(cur, name, path);
    if (r) return r;
    static char dirs[LMAX];
    if (GetEnvironmentVariableA("PATH", dirs, sizeof dirs))
        for (char *d = dirs, *e; d && *d; d = e) {
            e = strchr(d, ';');
            if (e) *e++ = 0;
            strip_quotes(d);
            if (*d && (r = try_name(d, name, path))) return r;
        }
    snprintf(cur, sizeof cur, "%s", self());                 /* Portals' own programs, whatever PATH says */
    char *b = strrchr(cur, '\\');
    if (b) *b = 0;
    return try_name(cur, name, path);
}
static int run_batch(const char *file, const char *args);
static int run_program(char *line, int wait, const char *dir)
{
    char path[PMAX], *rest;
    HANDLE h;
    int kind = find_command(line, path, &rest);
    if (kind == 2 && wait) return run_batch(path, skip(rest));
    if (kind == 2) {                                         /* start x.bat */
        char *l = need(malloc(strlen(line) + PMAX + 32));
        sprintf(l, "\"%s\" /c \"%s\"", self(), line);
        BOOL ok = spawn(self(), l, &h, 0, dir);
        free(l);
        if (ok) { CloseHandle(h); return 0; }
        return last_error(path);
    }
    if (!kind) {
        char name[PMAX];
        int n = 0, q = *line == '"';
        for (char *p = line + q; *p && (q ? *p != '"' : *p != ' ') && n < PMAX - 1; p++) name[n++] = *p;
        name[n] = 0;
        fflush(stdout);
        fprintf(stderr, "'%s' is not recognized as an internal or external command,\noperable program or batch file.\n", name);
        return 9009;
    }
    if (!spawn(path, line, &h, wait ? 0 : CREATE_NEW_CONSOLE, dir) && (wait || !spawn(path, line, &h, 0, dir))) return last_error(path);
    DWORD code = 0;
    if (wait) { WaitForSingleObject(h, INFINITE); GetExitCodeProcess(h, &code); }
    CloseHandle(h);
    return (int)code;
}

/* ---- setlocal / endlocal ---- */
typedef struct scope { struct scope *up; batch *owner; char *env, dir[PMAX]; int delayed; } scope;
static scope *scopes;
static char *env_copy(void)
{
    char *e = GetEnvironmentStringsA(), *p = e;
    if (!e) return calloc(1, 2);
    while (*p) p += strlen(p) + 1;
    char *c = need(malloc((size_t)(p - e) + 2));
    memcpy(c, e, (size_t)(p - e)); c[p - e] = 0; c[p - e + 1] = 0;
    FreeEnvironmentStringsA(e);
    return c;
}
static void each_env(char *e, void (*f)(char *name, char *val)) { while (*e) { size_t l = strlen(e); char *q = strchr(e + 1, '='); if (q) { *q = 0; f(e, q + 1); *q = '='; } e += l + 1; } }
static void env_unset(char *n, char *v) { (void)v; SetEnvironmentVariableA(n, NULL); }
static void env_set(char *n, char *v) { SetEnvironmentVariableA(n, v); }
static void set_local(const char *arg)
{
    scope *s = need(calloc(1, sizeof *s));
    s->up = scopes; s->owner = bat; s->env = env_copy(); s->delayed = delayed;
    GetCurrentDirectoryA(PMAX, s->dir);
    scopes = s;
    for (char *a = strtok((char *)arg, " \t"); a; a = strtok(NULL, " \t")) { if (!_stricmp(a, "enabledelayedexpansion")) delayed = 1; if (!_stricmp(a, "disabledelayedexpansion")) delayed = 0; }
}
static void end_local(void)
{
    scope *s = scopes;
    if (!s || s->owner != bat) return;
    char *now = env_copy();
    each_env(now, env_unset);
    each_env(s->env, env_set);
    SetCurrentDirectoryA(s->dir);
    delayed = s->delayed;
    scopes = s->up;
    free(now); free(s->env); free(s);
}

/* ---- files ---- */
static void delete_tree(const char *dir)
{
    char p[PMAX];
    WIN32_FIND_DATAA fd;
    snprintf(p, sizeof p, "%s\\*", dir);
    HANDLE h = FindFirstFileA(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { delete_tree(p); continue; }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileA(p)) last_error(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!RemoveDirectoryA(dir)) last_error("rmdir");
}
/* take the switches ("/s /q", "/a:d") out of a command's arguments, wherever they are; which of the letters were there */
static unsigned switches(char *a, char *detail)
{
    unsigned m = 0;
    char *o = a;
    int q = 0;
    for (char *s = a; *s; ) {
        if (*s == '"') q = !q;
        if (!q && *s == '/' && (isalpha((unsigned char)s[1]) || s[1] == '-') && (s == a || strchr(" \t,;=", s[-1]) || (o > a && o[-1] == ' ') || o == a)) {
            s++;
            if (*s == '-') s++;                              /* /-y */
            m |= 1u << (tolower((unsigned char)*s) - 'a');
            char k = (char)tolower((unsigned char)*s);
            s++;
            while (*s && !strchr(" \t/,;=", *s)) { if (k == 'a' && detail && strlen(detail) < 6 && *s != ':') { size_t l = strlen(detail); detail[l] = (char)tolower((unsigned char)*s); detail[l + 1] = 0; } s++; }
            continue;
        }
        *o++ = *s++;
    }
    *o = 0;
    trim(a);
    return m;
}
/* the next argument (without its quotes) of a list, or NULL */
static char *next_arg(char **s)
{
    char *p = skipd(*s), *a = p, *o = p;
    int q = 0;
    if (!*p) return NULL;
    for (; *p && (q || !strchr(" \t,;=", *p)); p++) { if (*p == '"') q = !q; else *o++ = *p; }
    *s = *p ? p + 1 : p;
    *o = 0;
    for (char *c = a; *c; c++) if (*c == '/') *c = '\\';
    return a;
}
static const char *leaf(const char *p) { const char *b = strrchr(p, '\\'), *c = strrchr(p, ':'); return b ? b + 1 : c ? c + 1 : p; }
static int is_dir(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
/* f for every file (dirs: folder) that a pattern names; how many */
static int each_file(const char *pat, int dirs, int (*f)(const char *path, void *ctx), void *ctx)
{
    WIN32_FIND_DATAA fd;
    char p[PMAX];
    int n = 0;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..") || !!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != dirs) continue;
        snprintf(p, sizeof p, "%.*s%s", (int)(leaf(pat) - pat), pat, fd.cFileName);
        n++;
        if (f && f(p, ctx)) break;
    } while (FindNextFileA(h, &fd) && !leaving && !jump);
    FindClose(h);
    return n;
}
static int del_one(const char *p, void *ctx) { if (*(unsigned *)ctx & 1u << ('f' - 'a')) SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); if (!DeleteFileA(p)) { fprintf(stderr, "%s\n", p); last_error("del"); } return 0; }
static void cmd_del(char *arg)
{
    unsigned sw = switches(arg, NULL);
    char *a;
    int any = 0;
    while ((a = next_arg(&arg))) {
        char pat[PMAX];
        snprintf(pat, sizeof pat, is_dir(a) ? "%s\\*" : "%s", a);
        any = 1;
        if (!each_file(pat, 0, del_one, &sw)) { fflush(stdout); fprintf(stderr, "Could Not Find %s\n", a); }
    }
    if (!any) syntax();
}
static int make_dirs(char *d)                              /* mkdir a\b\c makes all of them */
{
    for (char *p = strchr(d, '\\'); p; p = strchr(p + 1, '\\')) if (p > d && p[-1] != ':' && p[1]) { *p = 0; CreateDirectoryA(d, NULL); *p = '\\'; }
    size_t l = strlen(d);
    if (l > 3 && d[l - 1] == '\\') d[l - 1] = 0;
    return CreateDirectoryA(d, NULL);
}
typedef struct { const char *to; int count, move, bad; } copying;
static int copy_one(const char *p, void *ctx)
{
    copying *c = ctx;
    char dst[PMAX];
    snprintf(dst, sizeof dst, is_dir(c->to) ? "%s\\%s" : "%s", c->to, leaf(p));
    if (c->move ? MoveFileExA(p, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) : CopyFileA(p, dst, FALSE)) c->count++;
    else { last_error(c->move ? "move" : "copy"); c->bad = 1; }
    return 0;
}
static void cmd_copy(char *arg, int move)
{
    switches(arg, NULL);
    if (!move && strchr(arg, '+')) {                         /* copy a+b c */
        char *plus = sdup(arg), *s = plus, *src[32], *to;
        int n = 0;
        for (char *p = s; *p; p++) if (*p == '+') *p = ',';
        while (n < 32 && (to = next_arg(&s))) src[n++] = to;
        FILE *o = n >= 3 ? fopen(src[n - 1], "wb") : NULL;
        if (!o) syntax();
        for (int i = 0; o && i < n - 1; i++) { FILE *f = fopen(src[i], "rb"); char b[4096]; size_t k; if (!f) { last_error(src[i]); continue; } while ((k = fread(b, 1, sizeof b, f))) fwrite(b, 1, k, o); fclose(f); }
        if (o) { fclose(o); printf("        1 file(s) copied.\n"); }
        free(plus);
        return;
    }
    char *a = next_arg(&arg), *b = next_arg(&arg), cur[] = ".";
    if (!a) { syntax(); return; }
    copying c = { b ? b : cur, 0, move, 0 };
    char pat[PMAX];
    size_t bl = b ? strlen(b) : 0;
    if (bl > 3 && b[bl - 1] == '\\') b[bl - 1] = 0;
    if (!_stricmp(a, "nul")) { HANDLE h = CreateFileA(b ? b : cur, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); if (h == INVALID_HANDLE_VALUE) last_error("copy"); else { CloseHandle(h); printf("        1 file(s) copied.\n"); } return; }
    if (move && is_dir(a)) copy_one(a, &c);
    else {
        snprintf(pat, sizeof pat, is_dir(a) ? "%s\\*" : "%s", a);
        if (!each_file(pat, 0, copy_one, &c)) { SetLastError(2); last_error("copy"); c.bad = 1; }
    }
    if (move ? c.count > 0 : 1) printf("%9d %s(s) %s.\n", c.count, move && is_dir(c.to) && c.count == 1 ? "dir" : "file", move ? "moved" : "copied");
    if (!c.bad) rc = 0;
}
static unsigned long long total_bytes;
static unsigned dir_list(const char *pat, unsigned sw, const char *det, unsigned *ndirs)
{
    WIN32_FIND_DATAA fd;
    char full[PMAX], sub[PMAX];
    int bare = sw >> ('b' - 'a') & 1, deep = sw >> ('s' - 'a') & 1, only_d = strstr(det, "d") && !strstr(det, "-d"), no_d = strstr(det, "-d") != NULL, hidden = sw & 1;
    unsigned files = 0, dirs = 0;
    unsigned long long bytes = 0;
    if (!GetFullPathNameA(pat, PMAX, full, NULL)) snprintf(full, sizeof full, "%s", pat);
    int fl = (int)(leaf(full) - full);
    HANDLE h = FindFirstFileA(full, &fd);
    int shown = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            int d = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, dots = !strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..");
            if ((only_d && !d) || (no_d && d) || (!hidden && (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))) continue;
            if (!bare && !shown++) printf(" Directory of %.*s\n\n", fl > 3 ? fl - 1 : fl, full);
            if (bare) { if (!dots) { if (deep) printf("%.*s", fl, full); printf("%s\n", fd.cFileName); files++; } continue; }
            SYSTEMTIME st; FILETIME lt;
            FileTimeToLocalFileTime(&fd.ftLastWriteTime, &lt);
            FileTimeToSystemTime(&lt, &st);
            unsigned long long size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            printf("%04d-%02d-%02d  %02d:%02d    ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
            if (d) { printf("<DIR>          %s\n", fd.cFileName); dirs++; } else { printf("%14llu %s\n", size, fd.cFileName); files++; bytes += size; }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!bare && shown) printf("%16u File(s) %14llu bytes\n", files, bytes);
    total_bytes += bytes;
    *ndirs += dirs;
    if (deep) {
        snprintf(sub, sizeof sub, "%.*s*", fl, full);
        h = FindFirstFileA(sub, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..")) { snprintf(sub, sizeof sub, "%.*s%s\\%s", fl, full, fd.cFileName, full + fl); if (!bare) printf("\n"); files += dir_list(sub, sw, det, ndirs); } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    return files;
}
static void cmd_dir(char *arg)
{
    char det[8] = "", pat[PMAX], *a;
    unsigned sw = switches(arg, det), n = 0, dirs = 0;
    int first = 1;
    total_bytes = 0;
    while ((a = next_arg(&arg)) || first) {
        first = 0;
        if (!a) a = ".";
        size_t l = strlen(a);
        snprintf(pat, sizeof pat, is_dir(a) ? (a[l - 1] == '\\' ? "%s*" : "%s\\*") : "%s", a);
        n += dir_list(pat, sw, det, &dirs);
    }
    if (!n && !dirs) { complain("File Not Found"); rc = 1; return; }
    if (!(sw & 2)) printf("%16u Dir(s)\n", dirs);
}
static int type_one(const char *p, void *ctx)
{
    (void)ctx;
    HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { last_error("type"); return 0; }
    char buf[4096];
    DWORD n;
    while (ReadFile(f, buf, sizeof buf, &n, NULL) && n) fwrite(buf, 1, n, stdout);
    CloseHandle(f);
    return 0;
}

/* ---- set /a : C's expressions on 32-bit numbers ---- */
static char *ax; static int abad;
static int a_expr(int level);
static void a_blank(void) { while (*ax == ' ' || *ax == '\t' || *ax == '"') ax++; }
static int a_prim(void)
{
    a_blank();
    char c = *ax;
    if (c == '(') { ax++; int v = a_expr(0); a_blank(); if (*ax == ')') ax++; else abad = 1; return v; }
    if (c == '-') { ax++; return (int)(0u - (unsigned)a_prim()); }
    if (c == '+') { ax++; return a_prim(); }
    if (c == '~') { ax++; return ~a_prim(); }
    if (c == '!') { ax++; return !a_prim(); }
    if (isdigit((unsigned char)c)) { char *e; int v = (int)strtoul(ax, &e, 0); ax = e; return v; }
    char name[128], val[64];
    int k = 0;
    while (*ax && !strchr(" \t()!~*/%+-<>&^|=,\"", *ax) && k < 127) name[k++] = *ax++;
    name[k] = 0;
    if (!k) { abad = 1; return 0; }
    a_blank();
    static const char *const as[] = { "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=" };
    int now = GetEnvironmentVariableA(name, val, sizeof val) ? (int)strtoul(val, NULL, 0) : 0;
    for (int i = 0; i < 11; i++) {
        size_t l = strlen(as[i]);
        if (strncmp(ax, as[i], l) || (i == 0 && ax[1] == '=')) continue;
        ax += l;
        int v = a_expr(1);
        if ((i == 4 || i == 5) && !v) { abad = 2; return 0; }
        unsigned u = (unsigned)now, w = (unsigned)v;
        v = i == 0 ? v : i == 1 ? (int)(u + w) : i == 2 ? (int)(u - w) : i == 3 ? (int)(u * w) : i == 4 ? (v == -1 ? (int)(0u - u) : now / v) : i == 5 ? (v == -1 ? 0 : now % v) : i == 6 ? now & v : i == 7 ? now | v : i == 8 ? now ^ v : i == 9 ? (int)(u << (w & 31)) : now >> (w & 31);
        sprintf(val, "%d", v);
        SetEnvironmentVariableA(name, val);
        return v;
    }
    return now;
}
static int a_expr(int level)                                 /* 0 , 1 | 2 ^ 3 & 4 << >> 5 + - 6 * / % */
{
    if (level == 7) return a_prim();
    int v = a_expr(level + 1);
    for (;;) {
        a_blank();
        char c = *ax;
        int two = 1, ok = level == 0 ? c == ',' : level == 1 ? c == '|' : level == 2 ? c == '^' : level == 3 ? c == '&' : level == 5 ? c == '+' || c == '-' : level == 6 ? c && strchr("*/%", c) != NULL : 0;
        if (level == 4 && (c == '<' || c == '>') && ax[1] == c) ok = 1, two = 2;
        if (!ok || abad) return v;
        ax += two;
        int w = a_expr(level + 1);
        unsigned u = (unsigned)v, x = (unsigned)w;
        if ((c == '/' || c == '%') && !w) { abad = 2; return 0; }
        v = c == ',' ? w : c == '|' ? v | w : c == '^' ? v ^ w : c == '&' ? v & w : c == '<' ? (int)(u << (x & 31)) : c == '>' ? v >> (x & 31) : c == '+' ? (int)(u + x) : c == '-' ? (int)(u - x) : c == '*' ? (int)(u * x) : c == '/' ? (w == -1 ? (int)(0u - u) : v / w) : (w == -1 ? 0 : v % w);
    }
}
static void cmd_set(char *arg)
{
    if (!_strnicmp(arg, "/p", 2)) {                          /* set /p name=question */
        char *a = skip(arg + 2), *e, in[4096];
        if (*a == '"' && (e = strrchr(a + 1, '"'))) { *e = 0; a++; }
        char *q = strchr(a, '=');
        if (!q) { syntax(); return; }
        *q++ = 0;
        if (*q == '"' && (e = strrchr(q + 1, '"'))) { *e = 0; q++; }
        printf("%s", q);
        fflush(stdout);
        if (fgets(in, sizeof in, stdin)) { size_t l = strlen(in); while (l && strchr("\r\n", in[l - 1])) in[--l] = 0; if (l) SetEnvironmentVariableA(a, in); else rc = 1; } else rc = 1;
        return;
    }
    if (!_strnicmp(arg, "/a", 2)) {
        ax = arg + 2; abad = 0;
        int v = a_expr(0);
        a_blank();
        if (abad == 2) { complain("Divide by zero error."); rc = 1073750993; }
        else if (abad || *ax) { complain("Missing operand."); rc = 1073750989; }
        else if (!bat) printf("%d", v);
        return;
    }
    char *e;
    if (*arg == '"') { arg++; if ((e = strrchr(arg, '"'))) *e = 0; }      /* set "name=value" */
    char *eq = *arg ? strchr(arg + 1, '=') : NULL;
    if (eq) { *eq = 0; SetEnvironmentVariableA(arg, eq[1] ? eq + 1 : NULL); return; }
    trim(arg);
    char *env = env_copy();
    size_t al = strlen(arg);
    int any = 0;
    for (char *x = env; *x; x += strlen(x) + 1) if (*x != '=' && (!al || !_strnicmp(x, arg, al))) { printf("%s\n", x); any = 1; }
    free(env);
    if (!any && al) { fflush(stdout); fprintf(stderr, "Environment variable %s not defined\n", arg); rc = 1; }
}

/* ---- batch files ---- */
static void run_batch_lines(batch *b);
static void split_args(batch *b, const char *args)
{
    b->all = sdup(args);
    trim(b->all);
    b->own = sdup(b->all);
    char *q = b->own;
    for (int i = 1; i < 128 && *(q = skipd(q)); i++) {
        b->arg[i] = q;
        int in = 0;
        while (*q && (in || !strchr(" \t,;=", *q))) { if (*q == '"') in = !in; q++; }
        if (*q) *q++ = 0;
    }
}
static int goto_label(char *name)
{
    if (*name == ':') name++;
    name = skip(name);
    size_t l = strcspn(name, " \t:+,;=");
    if (l == 3 && !_strnicmp(name, "eof", 3)) { bat->quit = jump = 1; return 1; }
    char *from = bat->at;
    for (int turn = 0; turn < 2; turn++) {                   /* down from here, then from the top */
        for (char *p = turn ? bat->text : from; *p && (!turn || p < from); ) {
            char *s = skipd(p), *e = strchr(p, '\n');
            if (*s == ':') { s = skip(s + 1); if (!_strnicmp(s, name, l) && (!s[l] || strchr(" \t\n:+,;=&|<>", s[l]))) { bat->at = e ? e + 1 : p + strlen(p); jump = 1; return 1; } }
            if (!e) break;
            p = e + 1;
        }
    }
    fflush(stdout);
    fprintf(stderr, "The system cannot find the batch label specified - %.*s\n", (int)l, name);
    bat->quit = 1; rc = 1;                                   /* the file ends here, but the rest of this line still runs (npm's .cmd files use that) */
    return 0;
}
static int run_file(batch *b)
{
    batch *was = bat;
    int e = echo_on;
    b->up = was;
    bat = b;
    if (!b->sub && was) { }                                  /* (a file run without "call" does not come back: see run_command) */
    run_batch_lines(b);
    while (scopes && scopes->owner == b) end_local();
    jump = 0;
    bat = was;
    if (!was) echo_on = e;
    return rc;
}
static int run_batch(const char *file, const char *args)
{
    batch *b = need(calloc(1, sizeof *b));
    FILE *f = fopen(file, "rb");
    if (!f) { free(b); return last_error(file); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    b->text = need(calloc((size_t)(n > 0 ? n : 0) + 2, 1));
    if (n > 0 && fread(b->text, 1, (size_t)n, f) != (size_t)n) n = 0;
    fclose(f);
    char *o = b->text, *p = b->text;
    if (!strncmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    for (; *p && *p != 26; p++) if (*p != '\r') *o++ = *p;
    *o = 0;
    if (!GetFullPathNameA(file, PMAX, b->file, NULL)) snprintf(b->file, PMAX, "%s", file);
    split_args(b, args);
    b->arg[0] = b->file;
    b->at = b->text;
    run_file(b);
    free(b->own); free(b->all); free(b->text); free(b);
    return rc;
}

static int run_text(const char *line);
static int run(node *n);
static void prompt(void)
{
    char cur[PMAX];
    GetCurrentDirectoryA(PMAX, cur);
    printf("\n%s>", cur);
}

/* one simple command, everything filled in. Sets rc; returns 0 if it worked (for && and ||) */
static int run_command(char *line, int called)
{
    line = skipd(line);
    if (!*line || *line == ':') return 0;
    char cmd[32];
    int n = 0;
    char *p = line;
    while (*p && !strchr(" \t\\./:,;=(+[]\"", *p) && n < 31) cmd[n++] = (char)tolower((unsigned char)*p++);
    cmd[n] = 0;
    if (n == 31 || *p == '"' || (*p == '\\' && strcmp(cmd, "cd") && strcmp(cmd, "echo")) || (*p == ':' && n == 1)) cmd[0] = 0;       /* a path: a program */
    if (*p == '.' && strcmp(cmd, "echo") && strcmp(cmd, "cd")) cmd[0] = 0;
    char *arg = skip(p);
    if (isalpha((unsigned char)line[0]) && line[1] == ':' && !*skip(line + 2)) {                   /* "D:" */
        char root[4] = { line[0], ':', 0 };
        if (SetCurrentDirectoryA(root) || (root[2] = '\\', SetCurrentDirectoryA(root))) return 0;
        complain("The system cannot find the drive specified.");
        return rc = 1;
    }
#define IS(w) (!strcmp(cmd, w))
    if (!cmd[0]) goto program;
    if (IS("rem")) return 0;
    if (IS("echo")) {
        char t[8];
        if (*p && strchr(".:(/\\+[],;=", *p)) printf("%s\n", p + 1);
        else {
            snprintf(t, sizeof t, "%s", arg); trim(t);
            if (!*arg) printf("ECHO is %s.\n", echo_on ? "on" : "off");
            else if (!_stricmp(t, "off") || !_stricmp(t, "on")) echo_on = (t[1] | 32) == 'n';
            else printf("%s\n", *p ? p + 1 : p);
        }
        return 0;
    }
    if (IS("set")) { int was = rc; rc = 0; cmd_set(arg); int bad = rc; if (!bad) rc = was; return bad; }
    trim(line);
    if (IS("exit")) {
        int b = arg[0] == '/' && (arg[1] | 32) == 'b';
        if (b) arg = skip(arg + 2);
        if (*arg) rc = atoi(arg);
        if (b && bat) { bat->quit = jump = 1; return rc; }
        leaving = 1;
        return rc;
    }
    if (IS("goto")) { if (!bat) return 0; return !goto_label(arg); }
    if (IS("shift")) { if (bat) { if (arg[0] == '/' && isdigit((unsigned char)arg[1])) { for (int i = arg[1] - '0'; i < 127; i++) bat->arg[i] = bat->arg[i + 1]; } else if (bat->shift < 117) bat->shift++; } return 0; }
    if (IS("setlocal")) { if (bat) set_local(arg); return 0; }
    if (IS("endlocal")) { if (bat) end_local(); return 0; }
    if (IS("call")) {
        char *again = strchr(arg, '%') ? expand(arg) : sdup(arg);
        if (*again == ':' && bat) {
            batch *b = need(calloc(1, sizeof *b));
            char *rest = again + strcspn(again, " \t,;=");
            b->sub = 1;
            b->text = bat->text; b->at = bat->at;
            memcpy(b->file, bat->file, sizeof b->file);
            split_args(b, rest);
            char *name = sdup(again);
            name[rest - again] = 0;
            b->arg[0] = name;
            batch *was = bat;
            b->up = was;
            bat = b;
            int found = goto_label(name);
            jump = 0;
            bat = was;
            if (found) { b->quit = b->quit && !_stricmp(name, ":eof"); run_file(b); }
            free(name); free(b->own); free(b->all); free(b);
        } else run_command(again, 1);
        free(again);
        return rc;
    }
    if (IS("pause")) { printf("Press any key to continue . . . \n"); fflush(stdout); char b[8]; if (fgets(b, sizeof b, stdin)) { } return 0; }
    if (IS("title")) { if (in_window) printf("\x1b]0;%s\x07", arg); return 0; }
    if (IS("cls")) { if (in_window) printf("\x1b[2J\x1b[H"); else printf("\n"); return 0; }
    if (IS("color") || IS("break") || IS("verify") || IS("prompt")) return 0;
    if (IS("path")) { if (*arg) SetEnvironmentVariableA("PATH", *arg == ';' ? NULL : arg); else { char *v = getenv("PATH"); printf("PATH=%s\n", v ? v : "(null)"); } return 0; }
    static char dirs[32][PMAX]; static int ndirs;
    if (IS("pushd")) { char c[PMAX]; GetCurrentDirectoryA(PMAX, c); if (!SetCurrentDirectoryA(unquote(arg))) return last_error("pushd"); if (ndirs < 32) strcpy(dirs[ndirs++], c); return 0; }
    if (IS("popd")) { if (!ndirs) return 1; SetCurrentDirectoryA(dirs[--ndirs]); return 0; }
    if (IS("cd") || IS("chdir")) {
        char cur[PMAX];
        if (*p == '.' || *p == '\\') arg = p;
        int d = !_strnicmp(arg, "/d", 2) && (!arg[2] || arg[2] == ' ');
        if (d) arg = skip(arg + 2);
        arg = unquote(arg);
        if (!*arg) { GetCurrentDirectoryA(PMAX, cur); printf("%s\n", cur); return 0; }
        for (char *c = arg; *c; c++) if (*c == '/') *c = '\\';
        if (!SetCurrentDirectoryA(arg)) return last_error("cd");
        return 0;
    }
    if (IS("dir")) { rc = 0; cmd_dir(arg); return rc; }
    if (IS("type")) {
        char *a;
        rc = 0;
        if (!*arg) return syntax();
        while ((a = next_arg(&arg))) if (!_stricmp(a, "nul")) { } else if (!strpbrk(a, "*?")) type_one(a, NULL); else if (!each_file(a, 0, type_one, NULL)) { SetLastError(2); last_error("type"); }
        return rc;
    }
    if (IS("mkdir") || IS("md")) { char *a; int bad = 0; if (!*arg) return syntax(); while ((a = next_arg(&arg))) if (!make_dirs(a)) { fflush(stdout); if (GetLastError() == 183) fprintf(stderr, "A subdirectory or file %s already exists.\n", a); else last_error("mkdir"); bad = 1; } return rc = bad; }
    if (IS("rmdir") || IS("rd")) { unsigned sw = switches(arg, NULL); char *a; rc = 0; if (!*arg) return syntax(); while ((a = next_arg(&arg))) { if (!is_dir(a)) { SetLastError(2); last_error("rmdir"); } else if (sw & 1u << ('s' - 'a')) delete_tree(a); else if (!RemoveDirectoryA(a)) last_error("rmdir"); } return rc; }
    if (IS("del") || IS("erase")) { rc = 0; cmd_del(arg); return rc; }
    if (IS("copy") || IS("move")) { rc = 0; cmd_copy(arg, IS("move")); return rc; }
    if (IS("ren") || IS("rename")) {
        char *a = next_arg(&arg), *b = next_arg(&arg), dst[PMAX];
        if (!a || !b) return syntax();
        snprintf(dst, sizeof dst, "%.*s%s", (int)(leaf(a) - a), a, leaf(b));
        return MoveFileA(a, dst) ? (rc = 0) : last_error("ren");
    }
    if (IS("ver") || IS("vol")) {
        OSVERSIONINFOA v;
        v.dwOSVersionInfoSize = sizeof v;
        GetVersionExA(&v);
        printf("\nPortals Core [Windows compatibility %lu.%lu.%lu]\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
        return rc = 0;
    }
    if (IS("date") || IS("time")) {
        char num[2 * PMAX];
        const char *v = var_value(cmd, num);
        int only = !_strnicmp(arg, "/t", 2);
        if (only && cmd[0] == 't') { char t[16]; snprintf(t, 6, "%s", v); v = strcpy(num, t); }
        printf(only ? "%s\n" : cmd[0] == 'd' ? "The current date is: %s\n" : "The current time is: %s\n", v ? v : "");
        return 0;
    }
    if (IS("start")) {
        int wait = 0;
        char dir[PMAX] = "";
        if (*arg == '"') { char *e = strchr(arg + 1, '"'); if (e) arg = skip(e + 1); }        /* a title */
        while (*arg == '/') {
            char *e = arg + strcspn(arg, " \t");
            if (!_strnicmp(arg, "/wait", 5) || (!_strnicmp(arg, "/w", 2) && e == arg + 2)) wait = 1;
            if ((arg[1] | 32) == 'd') { char *a = arg[2] && arg[2] != ' ' ? arg + 2 : skip(e); char *w = next_arg(&a); snprintf(dir, sizeof dir, "%s", w ? w : ""); e = a; }
            arg = skip(e);
        }
        if (!*arg) return 0;
        return rc = run_program(arg, wait, dir[0] ? dir : NULL);
    }
    if (IS("tasklist") || IS("taskkill")) {
        /* tasklist; taskkill /pid N | /im name.exe */
        typedef HANDLE (WINAPI *snap_fn)(DWORD, DWORD);
        typedef struct { DWORD dwSize, cntUsage, th32ProcessID; ULONG_PTR th32DefaultHeapID; DWORD th32ModuleID, cntThreads, th32ParentProcessID; LONG pcPriClassBase; DWORD dwFlags; char szExeFile[260]; } PE32;
        typedef BOOL (WINAPI *next_fn)(HANDLE, PE32 *);
        HMODULE k = GetModuleHandleA("kernel32.dll");
        snap_fn snap = (snap_fn)(void *)GetProcAddress(k, "CreateToolhelp32Snapshot");
        next_fn first = (next_fn)(void *)GetProcAddress(k, "Process32First"), next = (next_fn)(void *)GetProcAddress(k, "Process32Next");
        char *a = NULL, *b = NULL;
        int kill = cmd[4] == 'k', na = 0, done = 0;
        if (kill) { char *w; while ((w = next_arg(&arg))) { if (!_stricmp(w, "\\f") || !_stricmp(w, "\\t")) continue; if (na == 0) a = w; else if (na == 1) b = w; na++; } if (a && *a == '\\') *a = '/'; }
        DWORD want_pid = kill && na == 2 && !_stricmp(a, "/pid") ? (DWORD)atoi(b) : 0;
        const char *want_name = kill && na == 2 && !_stricmp(a, "/im") ? b : NULL;
        if (kill && !want_pid && !want_name) { printf("Usage: TASKKILL /PID number | /IM name.exe\n"); return rc = 1; }
        HANDLE s = snap && first && next ? snap(2 /* TH32CS_SNAPPROCESS */, 0) : INVALID_HANDLE_VALUE;
        if (s == INVALID_HANDLE_VALUE) { printf("The process list is not available.\n"); return rc = 1; }
        PE32 pe;
        pe.dwSize = sizeof pe;
        if (!kill) printf("Image Name                     PID  Threads\n========================= ======== ========\n");
        for (BOOL ok = first(s, &pe); ok; ok = next(s, &pe)) {
            if (!kill) { printf("%-25s %8lu %8lu\n", pe.szExeFile, pe.th32ProcessID, pe.cntThreads); continue; }
            if ((want_pid && pe.th32ProcessID == want_pid) || (want_name && !_stricmp(pe.szExeFile, want_name))) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (h && TerminateProcess(h, 1)) { printf("SUCCESS: The process \"%s\" with PID %lu has been terminated.\n", pe.szExeFile, pe.th32ProcessID); done++; }
                else printf("ERROR: The process \"%s\" with PID %lu could not be terminated.\n", pe.szExeFile, pe.th32ProcessID);
                if (h) CloseHandle(h);
            }
        }
        CloseHandle(s);
        rc = kill && !done ? 128 : 0;
        if (rc) complain("ERROR: The process was not found.");
        return rc;
    }
    if (IS("help")) {
        printf("Built-in commands:\n"
               "  CD [dir]      DIR [path]     TYPE file      ECHO text      CLS\n"
               "  COPY a b      MOVE a b       REN a b        DEL file\n"
               "  MKDIR dir     RMDIR dir      SET [n=v]      VER   DATE   TIME\n"
               "  TITLE text    START program  HELP           EXIT\n"
               "  TASKLIST      TASKKILL /PID n | /IM name.exe\n"
               "  IF  FOR  CALL  GOTO  SHIFT  SETLOCAL  ENDLOCAL  PUSHD  POPD  PAUSE  REM\n"
               "a & b, a && b, a || b, a | b, ( ... ), > >> < 2>&1, %%VAR:~1,2%% and .bat files work as usual.\n"
               "Anything else runs a program from the current folder, PATH or C:\\PORTALS\\APPS.\n");
        return rc = 0;
    }
program:
    trim(line);
    rc = run_program(line, 1, NULL);
    /* a batch file started by another one without "call" takes its place */
    char path[PMAX], *rest;
    if (bat && !called && !bat->quit && find_command(line, path, &rest) == 2) bat->quit = jump = 1;
    return rc;
}

static int run_if(node *n)
{
    char *x = fill(n->x), *y = n->y ? fill(n->y) : NULL;
    int yes = 0;
    if (!_stricmp(n->op, "exist")) {
        WIN32_FIND_DATAA fd;
        strip_quotes(x);
        size_t l = strlen(x);
        if (l > 1 && (x[l - 1] == '\\' || x[l - 1] == '/') && x[l - 2] != ':') x[l - 1] = 0;
        if (strpbrk(x, "*?")) { HANDLE h = FindFirstFileA(x, &fd); yes = h != INVALID_HANDLE_VALUE; if (yes) FindClose(h); }
        else yes = GetFileAttributesA(x) != INVALID_FILE_ATTRIBUTES;
    }
    else if (!_stricmp(n->op, "defined")) { char num[2 * PMAX]; yes = var_value(x, num) != NULL; }
    else if (!_stricmp(n->op, "errorlevel")) yes = rc >= atoi(x);
    else if (!_stricmp(n->op, "cmdextversion")) yes = 2 >= atoi(x);
    else {
        char *e1, *e2;
        long a = strtol(x, &e1, 0), b = strtol(y, &e2, 0), c;
        if (strcmp(n->op, "==") && *x && *y && !*e1 && !*e2) c = (a > b) - (a < b);
        else c = n->ic ? _stricmp(x, y) : strcmp(x, y);
        const char *o = n->op;
        yes = !strcmp(o, "==") || !_stricmp(o, "equ") ? !c : !_stricmp(o, "neq") ? c != 0 : !_stricmp(o, "lss") ? c < 0 : !_stricmp(o, "leq") ? c <= 0 : !_stricmp(o, "gtr") ? c > 0 : c >= 0;
    }
    free(x); free(y);
    return run(yes != n->neg ? n->a : n->b);
}
static int stop(void) { return leaving || jump; }
static void turn(node *n, char *v) { char *was = for_val[(int)n->var]; for_val[(int)n->var] = v; run(n->a); for_val[(int)n->var] = was; }
static int turn_file(const char *p, void *ctx) { char *v = sdup(p); turn(ctx, v); free(v); return stop(); }

/* for /f: the lines of a text, split into variables */
typedef struct { char eol, delims[64]; int skip, back, tok[32], ntok, rest; } fopt;
static void f_options(const char *in, fopt *o)
{
    o->eol = ';'; strcpy(o->delims, " \t"); o->tok[0] = 1; o->ntok = 1;
    char *s = sdup(in), *p = s;
    strip_quotes(p);
    while (*(p = skip(p))) {
        if (!_strnicmp(p, "usebackq", 8)) { o->back = 1; p += 8; }
        else if (!_strnicmp(p, "eol=", 4)) { o->eol = p[4]; p += p[4] ? 5 : 4; }
        else if (!_strnicmp(p, "skip=", 5)) o->skip = (int)strtol(p + 5, &p, 0);
        else if (!_strnicmp(p, "delims=", 7)) {              /* a blank belongs to the list only at the end of the options */
            p += 7;
            int k = 0;
            while (*p && !(*p == ' ' && (!_strnicmp(p + 1, "tokens=", 7) || !_strnicmp(p + 1, "eol=", 4) || !_strnicmp(p + 1, "skip=", 5) || !_strnicmp(p + 1, "usebackq", 8)))) { if (k < 63) o->delims[k++] = *p; p++; }
            o->delims[k] = 0;
        }
        else if (!_strnicmp(p, "tokens=", 7)) {
            p += 7; o->ntok = 0;
            while (isdigit((unsigned char)*p) || *p == '*') {
                if (*p == '*') { o->rest = 1; p++; break; }
                int a = (int)strtol(p, &p, 10), b = a;
                if (*p == '-') b = (int)strtol(p + 1, &p, 10);
                for (; a <= b && o->ntok < 31; a++) o->tok[o->ntok++] = a;
                if (*p == ',') p++;
            }
        }
        else { while (*p && *p != ' ') p++; }
    }
    free(s);
}
static void f_line(node *n, const fopt *o, char *l)
{
    if (o->eol && *l == o->eol && !strchr(o->delims, *l)) return;
    char *p = l, *val[33];
    int k = 0, v = 0, last = o->ntok ? o->tok[o->ntok - 1] : 0;
    for (int i = 0; i < o->ntok + o->rest; i++) val[i] = "";
    while (*p && strchr(o->delims, *p)) p++;
    if (!*p) return;
    while (*p && k < last) {
        char *e = p + strcspn(p, o->delims), c = *e;
        k++;
        for (int i = 0; i < o->ntok; i++) if (o->tok[i] == k) { *e = 0; val[i] = p; v++; }
        p = e + (c != 0);
        if (!c) { p = e; break; }
        while (*p && strchr(o->delims, *p)) p++;
    }
    if (o->rest && *p) { val[o->ntok] = p; v++; }
    if (!v) return;
    char *was[33];
    int nv = o->ntok + o->rest;
    for (int i = 0; i < nv && n->var + i < 127; i++) { was[i] = for_val[n->var + i]; for_val[n->var + i] = sdup(val[i]); }
    run(n->a);
    for (int i = 0; i < nv && n->var + i < 127; i++) { free(for_val[n->var + i]); for_val[n->var + i] = was[i]; }
}
static void f_text(node *n, const fopt *o, char *t, int *skipped)
{
    for (char *p = t, *e; p && *p && !stop(); p = e) {
        e = strchr(p, '\n');
        if (e) *e++ = 0;
        size_t l = strlen(p);
        if (l && p[l - 1] == '\r') p[l - 1] = 0;
        if (*skipped < o->skip) { ++*skipped; continue; }
        f_line(n, o, p);
    }
}
static char *read_all(int fd) { text t = { 0 }; char b[4096]; int k; while ((k = _read(fd, b, sizeof b)) > 0) add_n(&t, b, (size_t)k); return done(&t); }
static char *output_of(const char *command)
{
    int p[2];
    redir r;
    HANDLE h;
    if (_pipe(p, 65536, _O_BINARY | _O_NOINHERIT)) return sdup("");
    char *l = need(malloc(strlen(command) + PMAX + 32));
    sprintf(l, "\"%s\" /d /s /c \"%s\"", self(), command);
    put_std(1, p[1], &r);
    _close(p[1]);
    int ok = spawn(self(), l, &h, 0, NULL);
    undo_std(&r, 1);
    free(l);
    char *t = read_all(p[0]);
    _close(p[0]);
    if (ok) { DWORD c = 0; WaitForSingleObject(h, INFINITE); GetExitCodeProcess(h, &c); CloseHandle(h); rc = (int)c; }
    return t;
}
static void for_tree(node *n, const char *dir, const char *set);
static int sub_tree(const char *p, void *ctx) { void **c = ctx; for_tree(c[0], p, c[1]); return stop(); }
static void for_set(node *n, const char *dir, const char *set)
{
    char *copy = sdup(set), *s = copy, pat[PMAX];
    while (!stop()) {                                        /* the words, with their quotes */
        s = skipd(s);
        if (!*s) break;
        char *w = s;
        int q = 0;
        while (*s && (q || !strchr(" \t,;=", *s))) { if (*s == '"') q = !q; s++; }
        if (*s) *s++ = 0;
        if (!strpbrk(w, "*?") && !dir) { turn(n, w); continue; }
        char *u = sdup(w);
        strip_quotes(u);
        snprintf(pat, sizeof pat, "%s%s%s", dir ? dir : "", dir ? "\\" : "", u);
        if (strpbrk(u, "*?")) each_file(pat, n->kind == 'd', turn_file, n);
        else turn(n, pat);
        free(u);
    }
    free(copy);
}
static void for_tree(node *n, const char *dir, const char *set)
{
    char all[PMAX];
    void *c[2] = { n, (void *)set };
    for_set(n, dir, set);
    snprintf(all, sizeof all, "%s\\*", dir);
    if (!stop()) each_file(all, 1, sub_tree, c);
}
static int run_for(node *n)
{
    char *set = fill(n->s);
    if (n->kind == 'l') {
        long a = 0, st = 1, e = 0;
        for (char *p = set; *p; p++) if (strchr(",;=", *p)) *p = ' ';
        sscanf(set, "%ld %ld %ld", &a, &st, &e);
        for (long i = a; !stop() && (st >= 0 ? i <= e : i >= e); i += st) { char v[24]; sprintf(v, "%ld", i); turn(n, v); }
    } else if (n->kind == 'f') {
        fopt o;
        memset(&o, 0, sizeof o);
        char *opts = fill(n->opts), *s = skip(set);
        f_options(opts, &o);
        free(opts);
        trim(s);
        size_t l = strlen(s);
        char cq = o.back ? '`' : '\'', sq = o.back ? '\'' : '"';
        int skipped = 0;
        if (l >= 2 && s[0] == cq && s[l - 1] == cq) { s[l - 1] = 0; char *t = output_of(s + 1); f_text(n, &o, t, &skipped); free(t); }
        else if (l >= 2 && s[0] == sq && s[l - 1] == sq) { s[l - 1] = 0; f_text(n, &o, s + 1, &skipped); }
        else for (char *f; (f = next_arg(&s)) && !stop(); ) {
            int fd = _open(f, _O_RDONLY | _O_BINARY);
            if (fd < 0) { fflush(stdout); fprintf(stderr, "The system cannot find the file %s.\n", f); rc = 1; continue; }
            char *t = read_all(fd);
            _close(fd);
            skipped = 0;
            f_text(n, &o, t, &skipped);
            free(t);
        }
    } else if (n->kind == 'r') {
        char dir[PMAX], *d = fill(n->opts);
        strip_quotes(d);
        size_t l = strlen(d);
        if (l > 1 && d[l - 1] == '\\' && d[l - 2] != ':') d[l - 1] = 0;
        if (!GetFullPathNameA(*d ? d : ".", PMAX, dir, NULL)) snprintf(dir, sizeof dir, "%s", d);
        l = strlen(dir);
        if (l && dir[l - 1] == '\\') dir[l - 1] = 0;
        for_tree(n, dir, set);
        free(d);
    } else for_set(n, NULL, set);
    free(set);
    return rc;
}
static parser *cur;                                          /* the line that runs (for the text of a pipe's sides) */
static void pipe_sides(node *n, node **v, int *k) { if (n->type == N_PIPE) { pipe_sides(n->a, v, k); if (*k < 32) v[(*k)++] = n->b; } else if (*k < 32) v[(*k)++] = n; }
static int run_pipe(node *n)                                 /* a | b | c: each in a cmd of its own (or the program itself), all at once */
{
    node *side[32];
    int k = 0, np = 0, in = -1;
    HANDLE ps[32];
    pipe_sides(n, side, &k);
    for (int i = 0; i < k; i++) {
        int p[2] = { -1, -1 };
        redir r[2];
        int nr = 0;
        if (i < k - 1 && _pipe(p, 65536, _O_BINARY | _O_NOINHERIT)) { last_error("pipe"); break; }
        if (in >= 0) { put_std(0, in, &r[nr++]); _close(in); }
        if (p[1] >= 0) { put_std(1, p[1], &r[nr++]); _close(p[1]); }
        in = p[0];
        text raw = { 0 };                                    /* new lines in a block become & */
        const char *t = cur->t.p;
        for (size_t j = side[i]->r0; j < side[i]->r1; j++) {
            if (t[j] != '\n') { add_c(&raw, t[j]); continue; }
            size_t b = raw.n;
            while (b && strchr(" \t", raw.p[b - 1])) b--;
            const char *nx = t + j + 1;
            while (nx < t + side[i]->r1 && strchr(" \t\n", *nx)) nx++;
            add(&raw, b && raw.p[b - 1] != '(' && *nx != ')' ? " & " : " ");
        }
        char *c = fill(done(&raw)), *l = need(malloc(strlen(c) + PMAX + 32));
        sprintf(l, "\"%s\" /d /s %s/c \"%s\"", self(), delayed ? "/v:on " : "", c);
        if (spawn(self(), l, &ps[np], 0, NULL)) np++; else last_error("cmd");
        free(l); free(c); free(raw.p);
        undo_std(r, nr);
    }
    if (in >= 0) _close(in);
    DWORD code = 0;
    for (int i = 0; i < np; i++) { WaitForSingleObject(ps[i], INFINITE); GetExitCodeProcess(ps[i], &code); CloseHandle(ps[i]); }
    return rc = (int)code;                                   /* that of the last one */
}
static int run(node *n)
{
    int r = 0;
    if (!n || stop()) return 0;
    switch (n->type) {
    case N_SEQ: while (n && n->type == N_SEQ && !stop()) { r = run(n->a); if (n->b && !stop()) { if (n->b->type == N_SEQ) { n = n->b; continue; } r = run(n->b); } break; } return r;
    case N_AND: r = run(n->a); return r || stop() ? r : run(n->b);
    case N_OR: r = run(n->a); return r && !stop() ? run(n->b) : r;
    case N_PIPE: return run_pipe(n);
    case N_IF: return run_if(n);
    case N_FOR: return run_for(n);
    }
    redir rd[8];
    int k = n->redir ? redirect(n->redir, rd, 8) : 0;
    if (k < 0) return 1;
    if (n->type == N_BLOCK) r = run(n->a);
    else { char *s = fill(n->s); r = run_command(s, 0); free(s); }
    undo_std(rd, k);
    return r;
}

/* ---- lines ---- */
static char *batch_more(int inside)                          /* the next line of the batch file, expanded */
{
    (void)inside;
    if (!bat || !*bat->at) return NULL;
    char *e = strchr(bat->at, '\n');
    size_t l = e ? (size_t)(e - bat->at) : strlen(bat->at);
    char *s = need(malloc(l + 1));
    memcpy(s, bat->at, l); s[l] = 0;
    bat->at += l + (e != NULL);
    if (*skipd(s) == ':') { char *t = sdup(s); free(s); return t; }        /* a label: % means nothing there */
    char *x = expand(s);
    free(s);
    return x;
}
static char *typed_more(int inside)
{
    static char line[LMAX];
    if (inside) { printf("More? "); fflush(stdout); }
    if (!fgets(line, sizeof line, stdin)) return NULL;
    line[strcspn(line, "\r\n")] = 0;
    return expand(line);
}
static void run_with(char *first, char *(*more)(int))        /* takes first */
{
    parser *p = need(calloc(1, sizeof *p)), *was = cur;
    p->t.p = first; p->t.n = strlen(first); p->t.cap = p->t.n + 1;
    p->more = more;
    while (strchr(";,= \t", CH(p)) && CH(p)) p->at++;
    node *n = parse_line(p);
    if (!p->bad) { blanks(p, 0); if (CH(p) && CH(p) != '\n' && CH(p) != ')') p->bad = 1; }
    if (p->bad) { syntax(); if (bat) { bat->quit = 1; rc = 255; } }
    else if (n) {
        if (bat && echo_on && !n->quiet && !(n->type == N_SEQ && n->a->quiet)) { prompt(); printf("%s\n", p->t.p); }
        cur = p;
        run(n);
        cur = was;
    }
    for (int i = 0; i < p->nmem; i++) free(p->mem[i]);
    free(p->t.p);
    free(p);
}
static void run_batch_lines(batch *b)
{
    while (!b->quit && !leaving) {
        jump = 0;
        char *l = batch_more(0);
        if (!l) break;
        char *s = skipd(l);
        if (!*s || *s == ':') { free(l); continue; }
        run_with(l, batch_more);
    }
}
static int run_text(const char *line) { jump = 0; run_with(expand(line), NULL); return !leaving; }

/* cmd /c: may the quotes around the whole stay? Only "a program's name with blanks" and nothing special in it (cmd /? tells it) */
static int keep_quotes(char *l)
{
    int q = 0;
    for (char *p = l; *p; p++) q += *p == '"';
    char *e = strchr(l + 1, '"');
    if (q != 2 || !e || strpbrk(l, "&<>()@^|")) return 0;
    char name[PMAX], path[PMAX], *rest;
    snprintf(name, sizeof name, "%.*s", (int)(e - l + 1), l);
    return strchr(name, ' ') && find_command(name, path, &rest);
}
int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    HMODULE k = GetModuleHandleA("kernel32.dll");
    typedef HWND (WINAPI *gcw_fn)(void);
    gcw_fn gcw = (gcw_fn)(void *)GetProcAddress(k, "GetConsoleWindow");
    in_window = gcw && gcw() != NULL;
    setvbuf(stdout, NULL, _IONBF, 0);
    srand(GetTickCount() ^ GetCurrentProcessId());
    char *cl = GetCommandLineA();
    int strip = 0, stay = 1, given = 0;
    if (!getenv("COMSPEC")) SetEnvironmentVariableA("COMSPEC", self());
    cl = skip(cl);
    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; } else while (*cl && *cl != ' ' && *cl != '/') cl++;
    while (*(cl = skip(cl)) == '/' && cl[1]) {
        char o = (char)tolower((unsigned char)cl[1]);
        cl += 2;
        if (o == 'c' || o == 'r' || o == 'k') { given = 1; stay = o == 'k'; break; }
        if (o == 's') strip = 1;
        if (o == 'q') echo_on = 0;
        if (o == 'v') delayed = !*cl || *cl == ' ' || !_strnicmp(cl, ":on", 3);
        while (*cl && *cl != ' ' && *cl != '/') cl++;
    }
    if (given) {
        char *line = sdup(skip(cl));
        trim(line);
        if (line[0] == '"' && (strip || !keep_quotes(line))) {
            char *e = strrchr(line, '"');
            if (e > line) memmove(e, e + 1, strlen(e));
            memmove(line, line + 1, strlen(line));
        }
        int go = run_text(line);
        free(line);
        if (!go || !stay) { fflush(stdout); return rc; }
    } else {
        OSVERSIONINFOA v;
        v.dwOSVersionInfoSize = sizeof v;
        GetVersionExA(&v);
        printf("Portals Core [Windows compatibility %lu.%lu.%lu]\nType HELP for the list of commands.\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    while (!leaving) {
        prompt();
        fflush(stdout);
        jump = 0;
        char *l = typed_more(0);
        if (!l) break;
        run_with(l, typed_more);
    }
    return rc;
}
