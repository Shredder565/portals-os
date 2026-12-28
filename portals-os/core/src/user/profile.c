/*
 * profile.c - INI files: Get/WritePrivateProfileString and the rest of the family (kernel32).
 *
 * The file is read whole and worked on as UTF-16: a file that starts with FF FE is UTF-16, any other is in the ANSI code page, and
 * it is written back as what it was. A name without a path is a file of the Windows folder; no name is win.ini. Text that is not
 * touched (comments, order, blank lines) stays as it is. The registry mapping of INI files (IniFileMapping) does not exist here.
 */
#include "user.h"
typedef int BOOL;
typedef khandle HANDLE;
#define E(n) { #n, (void *)n }
#define K(name) find_export(find_dll("kernel32.dll"), name)
static void err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static ulock_t lock;                                         /* one change at a time within the program; between programs the file is open for one */

typedef struct { wchar *s; u32 n, cap; int utf16; } text;     /* s[n] is 0 */
static int grow(text *t, u32 n) { if (n + 1 <= t->cap) return 1; const u32 c = n + n / 2 + 256; wchar *p = proc_realloc(t->s, (size_t)c * 2); if (!p) { err(8); return 0; } t->s = p; t->cap = c; return 1; }
static u32 len(const wchar *s) { u32 n = 0; while (s[n]) n++; return n; }
static wchar low(wchar c) { if (c < 128) return c >= 'A' && c <= 'Z' ? (wchar)(c + 32) : c; static wchar *(WINAPI *cl)(wchar *); if (!cl) cl = find_export(find_dll("user32.dll"), "CharLowerW"); return cl ? (wchar)(uptr)cl((wchar *)(u64)c) : c; }
static int blank(wchar c) { return c == ' ' || c == '\t'; }
static wchar *widen(const char *a) { static int (WINAPI *mb)(u32, u32, const char *, int, wchar *, int); if (!a) return NULL; if (!mb) mb = K("MultiByteToWideChar"); const int n = mb(0, 0, a, -1, NULL, 0); wchar *w = proc_alloc((size_t)(n + 1) * 2); if (w) { mb(0, 0, a, -1, w, n); w[n] = 0; } return w; }

/* ---- the file ---- */
static HANDLE open_ini(const wchar *name, int write)
{
    static HANDLE (WINAPI *cf)(const wchar *, u32, u32, void *, u32, u32, HANDLE); static u32 (WINAPI *wd)(wchar *, u32);
    wchar full[600]; u32 k = 0; int path = 0;
    if (!cf) { wd = K("GetWindowsDirectoryW"); cf = K("CreateFileW"); }
    if (!name) { static const char w[] = "win.ini"; static wchar ww[8]; for (u32 i = 0; i < sizeof w; i++) ww[i] = (u8)w[i]; name = ww; }
    for (const wchar *p = name; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') path = 1;
    if (!path) { k = wd(full, 300); if (k > 299) k = 0; full[k++] = '\\'; }
    for (; *name && k < 599; name++) full[k++] = *name;
    full[k] = 0;
    for (int i = 0;; i++) {
        HANDLE h = cf(full, write ? 0xC0000000u : 0x80000000u, write ? 0 : 1, NULL, write ? 4 : 3, 0x80, NULL);
        if (h != (HANDLE)-1 || TEB_LAST_ERROR(teb()) != 32 || i >= 100) return h;       /* another program is writing it */
        sys_sleep(10);
    }
}
static void shut(HANDLE h) { BOOL (WINAPI *ch)(HANDLE) = K("CloseHandle"); ch(h); }
static int load(HANDLE h, text *t)
{
    BOOL (WINAPI *rf)(HANDLE, void *, u32, u32 *, void *) = K("ReadFile"); u32 (WINAPI *gs)(HANDLE, u32 *) = K("GetFileSize"); int (WINAPI *mb)(u32, u32, const char *, int, wchar *, int) = K("MultiByteToWideChar");
    const u32 z = gs(h, NULL); u32 n = 0;
    t->s = NULL; t->n = t->cap = 0; t->utf16 = 0;
    if (z > 16u << 20) { err(8); return 0; }
    u8 *b = proc_alloc((size_t)z + 4);
    if (!b) { err(8); return 0; }
    if (z && !rf(h, b, z, &n, NULL)) { proc_free(b); return 0; }
    if (!grow(t, n + 1)) { proc_free(b); return 0; }
    if (n >= 2 && b[0] == 0xFF && b[1] == 0xFE) { t->utf16 = 1; t->n = (n - 2) / 2; memcpy(t->s, b + 2, (size_t)t->n * 2); }
    else if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) { t->s[0] = 0xFEFF; t->n = 1 + (n > 3 ? (u32)mb(0, 0, (char *)b + 3, (int)n - 3, t->s + 1, (int)t->cap - 2) : 0); }
    else if (n) t->n = (u32)mb(0, 0, (char *)b, (int)n, t->s, (int)t->cap - 1);
    t->s[t->n] = 0;
    proc_free(b);
    return 1;
}
static int store(HANDLE h, const text *t)
{
    BOOL (WINAPI *wf)(HANDLE, const void *, u32, u32 *, void *) = K("WriteFile"); BOOL (WINAPI *eof)(HANDLE) = K("SetEndOfFile"); u32 (WINAPI *sp)(HANDLE, int, int *, u32) = K("SetFilePointer");
    int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = K("WideCharToMultiByte"); u32 n, w = 0; int ok;
    char *b = proc_alloc((size_t)t->n * 4 + 4);
    if (!b) { err(8); return 0; }
    if (t->utf16) { b[0] = (char)0xFF; b[1] = (char)0xFE; memcpy(b + 2, t->s, (size_t)t->n * 2); n = t->n * 2 + 2; }
    else { const u32 m = t->n && t->s[0] == 0xFEFF; n = 0; if (m) { b[0] = (char)0xEF; b[1] = (char)0xBB; b[2] = (char)0xBF; n = 3; } if (t->n > m) n += (u32)wm(0, 0, t->s + m, (int)(t->n - m), b + n, (int)(t->n * 4 + 4 - n), NULL, NULL); }
    sp(h, 0, NULL, 0);
    ok = (!n || (wf(h, b, n, &w, NULL) && w == n)) && eof(h);
    proc_free(b);
    return ok;
}

/* ---- lines ---- */
typedef struct { u32 a, e, next; } line;                     /* [a, e): without the blanks around it */
static int get(const text *t, u32 at, line *l)
{
    if (at >= t->n) return 0;
    u32 e = at; while (e < t->n && t->s[e] != '\n' && t->s[e] != '\r') e++;
    l->next = e; if (l->next < t->n && t->s[l->next] == '\r') l->next++; if (l->next < t->n && t->s[l->next] == '\n') l->next++;
    l->a = at; l->e = e;
    while (l->a < e && (blank(t->s[l->a]) || t->s[l->a] == 0xFEFF)) l->a++;
    while (l->e > l->a && blank(t->s[l->e - 1])) l->e--;
    return 1;
}
static int section_name(const text *t, const line *l, u32 *a, u32 *e)
{
    if (l->a >= l->e || t->s[l->a] != '[') return 0;
    *a = l->a + 1; *e = *a; while (*e < l->e && t->s[*e] != ']') (*e)++;
    while (*a < *e && blank(t->s[*a])) (*a)++;
    while (*e > *a && blank(t->s[*e - 1])) (*e)--;
    return 1;
}
static int eq(const text *t, u32 a, u32 e, const wchar *s)     /* s without the blanks at its ends */
{
    while (blank(*s)) s++;
    u32 n = len(s); while (n && blank(s[n - 1])) n--;
    if (n != e - a) return 0;
    for (u32 i = 0; i < n; i++) if (low(t->s[a + i]) != low(s[i])) return 0;
    return 1;
}
static int find_section(const text *t, const wchar *name, u32 *head, u32 *from)      /* where the line is, and what follows it */
{
    line l; u32 a, e;
    for (u32 at = 0; get(t, at, &l); at = l.next) if (section_name(t, &l, &a, &e) && eq(t, a, e, name)) { *head = at; *from = l.next; return 1; }
    return 0;
}
static u32 section_end(const text *t, u32 at) { line l; u32 a, e; for (; get(t, at, &l); at = l.next) if (section_name(t, &l, &a, &e)) break; return at; }
static int key_of(const text *t, const line *l, u32 *e, u32 *v)      /* the end of the key, the start of the value (0: no '=') */
{
    if (l->a >= l->e || t->s[l->a] == ';') return 0;
    u32 q = l->a; while (q < l->e && t->s[q] != '=') q++;
    *e = q; while (*e > l->a && blank(t->s[*e - 1])) (*e)--;
    if (q == l->e) *v = 0; else { q++; while (q < l->e && blank(t->s[q])) q++; *v = q; }
    return 1;
}
static int find_key(const text *t, const wchar *sec, const wchar *key, u32 *at, line *l, u32 *v)
{
    u32 h, p, e;
    if (!find_section(t, sec, &h, &p)) return 0;
    for (const u32 end = section_end(t, p); p < end && get(t, p, l); p = l->next) if (key_of(t, l, &e, v) && *v && eq(t, l->a, e, key)) { *at = p; return 1; }
    return 0;
}
static int splice(text *t, u32 a, u32 e, const wchar *s, u32 n)       /* [a, e) becomes s */
{
    const u32 m = t->n - (e - a) + n;
    if (!grow(t, m)) return 0;
    memmove(t->s + a + n, t->s + e, (size_t)(t->n - e) * 2); if (n) memcpy(t->s + a, s, (size_t)n * 2);
    t->n = m; t->s[m] = 0;
    return 1;
}

/* ---- reading. A list (section names, keys, a section) is put together first and then cut to size ---- */
static int put(text *o, const wchar *s, u32 n, int end) { if (!grow(o, o->n + n + 1)) return 0; if (n) memcpy(o->s + o->n, s, (size_t)n * 2); o->n += n; if (end) o->s[o->n++] = 0; return 1; }
static u32 give_w(const wchar *s, u32 n, int list, wchar *o, u32 z)
{
    const u32 spare = list ? 2 : 1;
    if (!o || !z) return 0;
    if (z < spare) { o[0] = 0; return 0; }
    if (n + 1 <= z) { if (n) memcpy(o, s, (size_t)n * 2); o[n] = 0; if (list && !n && z > 1) o[1] = 0; return n; }
    n = z - spare; memcpy(o, s, (size_t)n * 2); o[n] = 0; if (list) o[n + 1] = 0;
    err(234);                                                  /* ERROR_MORE_DATA */
    return n;
}
static u32 give_a(const wchar *s, u32 n, int list, char *o, u32 z)
{
    int (WINAPI *wm)(u32, u32, const wchar *, int, char *, int, const char *, BOOL *) = K("WideCharToMultiByte"); const u32 spare = list ? 2 : 1;
    if (!o || !z) return 0;
    if (z < spare) { o[0] = 0; return 0; }
    char *b = proc_alloc((size_t)n * 4 + 4); if (!b) { err(8); o[0] = 0; return 0; }
    u32 k = n ? (u32)wm(0, 0, s, (int)n, b, (int)(n * 4 + 4), NULL, NULL) : 0;
    if (k + 1 > z) { k = z - spare; err(234); }
    memcpy(o, b, k); o[k] = 0; if (list && k + 1 < z) o[k + 1] = 0;
    proc_free(b);
    return k;
}
static int read_file(const wchar *f, text *t) { HANDLE h = open_ini(f, 0); if (h == (HANDLE)-1) return 0; const int ok = load(h, t); shut(h); return ok; }
/* 0: a value (or the default), 1: a list */
static int look(const wchar *sec, const wchar *key, const wchar *def, const wchar *f, text *o)
{
    text t = { 0 }; line l; u32 at, a, e, v; const int have = read_file(f, &t); int found = 0;
    o->s = NULL; o->n = o->cap = 0; grow(o, 16); err(0);
    if (have && !sec) { found = 1; for (at = 0; get(&t, at, &l); at = l.next) if (section_name(&t, &l, &a, &e)) put(o, t.s + a, e - a, 1); }
    else if (have && !key) { u32 h, p; if (find_section(&t, sec, &h, &p)) { found = 1; for (const u32 end = section_end(&t, p); p < end && get(&t, p, &l); p = l.next) if (key_of(&t, &l, &e, &v) && v) put(o, t.s + l.a, e - l.a, 1); } }
    else if (have && find_key(&t, sec, key, &at, &l, &v)) {
        found = 1; if (l.e > v + 1 && (t.s[v] == '"' || t.s[v] == '\'') && t.s[l.e - 1] == t.s[v]) { v++; l.e--; }
        put(o, t.s + v, l.e > v ? l.e - v : 0, 0);
    }
    if (!found) { if (!have) err(2); if (def) { u32 n = len(def); while (n && blank(def[n - 1])) n--; put(o, def, n, 0); } }
    proc_free(t.s);
    return !sec || !key;
}
static u32 WINAPI GetPrivateProfileStringW(const wchar *s, const wchar *k, const wchar *d, wchar *o, u32 z, const wchar *f) { text t; const int l = look(s, k, d, f, &t); const u32 n = give_w(t.s, t.n, l, o, z); proc_free(t.s); return n; }
static u32 WINAPI GetPrivateProfileStringA(const char *s, const char *k, const char *d, char *o, u32 z, const char *f)
{
    text t; wchar *a = widen(s), *b = widen(k), *c = widen(d), *e = widen(f); const int l = look(a, b, c, e, &t); const u32 n = give_a(t.s, t.n, l, o, z);
    proc_free(t.s); proc_free(a); proc_free(b); proc_free(c); proc_free(e);
    return n;
}
static u32 WINAPI GetProfileStringW(const wchar *s, const wchar *k, const wchar *d, wchar *o, u32 z) { return GetPrivateProfileStringW(s, k, d, o, z, NULL); }
static u32 WINAPI GetProfileStringA(const char *s, const char *k, const char *d, char *o, u32 z) { return GetPrivateProfileStringA(s, k, d, o, z, NULL); }
static u32 WINAPI GetPrivateProfileSectionNamesW(wchar *o, u32 z, const wchar *f) { return GetPrivateProfileStringW(NULL, NULL, NULL, o, z, f); }
static u32 WINAPI GetPrivateProfileSectionNamesA(char *o, u32 z, const char *f) { return GetPrivateProfileStringA(NULL, NULL, NULL, o, z, f); }
static u32 number(const text *t, int def, int found)           /* decimal or 0x..; a minus sign counts */
{
    const wchar *p = t->s; u32 v = 0; int neg = 0;
    if (!found) return (u32)def;
    while (blank(*p)) p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) for (p += 2;; p++) { const wchar c = low(*p); if (c >= '0' && c <= '9') v = v * 16 + c - '0'; else if (c >= 'a' && c <= 'f') v = v * 16 + c - 'a' + 10; else break; }
    else for (; *p >= '0' && *p <= '9'; p++) v = v * 10 + *p - '0';
    return neg ? 0u - v : v;
}
static u32 WINAPI GetPrivateProfileIntW(const wchar *s, const wchar *k, int d, const wchar *f)
{
    static const wchar none[] = { 1, 0 }; text t; if (!s || !k) { err(87); return 0; }
    look(s, k, none, f, &t); if (t.s) t.s[t.n] = 0; const u32 v = number(&t, d, t.s && t.n && t.s[0] != 1); proc_free(t.s); return v;
}
static u32 WINAPI GetPrivateProfileIntA(const char *s, const char *k, int d, const char *f) { wchar *a = widen(s), *b = widen(k), *e = widen(f); const u32 r = GetPrivateProfileIntW(a, b, d, e); proc_free(a); proc_free(b); proc_free(e); return r; }
static u32 WINAPI GetProfileIntW(const wchar *s, const wchar *k, int d) { return GetPrivateProfileIntW(s, k, d, NULL); }
static u32 WINAPI GetProfileIntA(const char *s, const char *k, int d) { return GetPrivateProfileIntA(s, k, d, NULL); }
static void whole(const wchar *s, const wchar *f, text *o)     /* the lines of a section: key=value */
{
    text t = { 0 }; line l; u32 h, p;
    o->s = NULL; o->n = o->cap = 0; grow(o, 16); err(0);
    if (!read_file(f, &t)) { err(2); return; }
    if (find_section(&t, s, &h, &p)) for (const u32 end = section_end(&t, p); p < end && get(&t, p, &l); p = l.next) {
        u32 e, v; if (!key_of(&t, &l, &e, &v)) continue;
        put(o, t.s + l.a, e - l.a, 0); if (v) { static const wchar q[] = { '=' }; put(o, q, 1, 0); put(o, t.s + v, l.e > v ? l.e - v : 0, 0); } put(o, NULL, 0, 1);
    }
    proc_free(t.s);
}
static u32 WINAPI GetPrivateProfileSectionW(const wchar *s, wchar *o, u32 z, const wchar *f) { text t; if (!s) { if (o && z) o[0] = 0; return 0; } whole(s, f, &t); const u32 n = give_w(t.s, t.n, 1, o, z); proc_free(t.s); return n; }
static u32 WINAPI GetPrivateProfileSectionA(const char *s, char *o, u32 z, const char *f) { text t; wchar *a = widen(s), *b = widen(f); if (!a) { if (o && z) o[0] = 0; proc_free(b); return 0; } whole(a, b, &t); const u32 n = give_a(t.s, t.n, 1, o, z); proc_free(t.s); proc_free(a); proc_free(b); return n; }
static u32 WINAPI GetProfileSectionW(const wchar *s, wchar *o, u32 z) { return GetPrivateProfileSectionW(s, o, z, NULL); }
static u32 WINAPI GetProfileSectionA(const char *s, char *o, u32 z) { return GetPrivateProfileSectionA(s, o, z, NULL); }

/* ---- writing ---- */
static int add_section(text *t, const wchar *s, u32 *at)        /* at the end; *at: where its lines go */
{
    static const wchar nl[] = { '\r', '\n' }, a[] = { '[' }, b[] = { ']', '\r', '\n' };
    if (t->n && t->s[t->n - 1] != '\n' && !splice(t, t->n, t->n, nl, 2)) return 0;
    if (!splice(t, t->n, t->n, a, 1) || !splice(t, t->n, t->n, s, len(s)) || !splice(t, t->n, t->n, b, 3)) return 0;
    *at = t->n;
    return 1;
}
static u32 insert_at(const text *t, u32 from)                    /* behind the last line of the section that is not blank */
{
    line l; u32 at = from; for (u32 p = from; get(t, p, &l); p = l.next) { u32 a, e; if (section_name(t, &l, &a, &e)) break; if (l.e > l.a) at = l.next; }
    return at;
}
static BOOL WINAPI WritePrivateProfileStringW(const wchar *s, const wchar *k, const wchar *v, const wchar *f)
{
    static const wchar q[] = { '=' }, nl[] = { '\r', '\n' }; text t = { 0 }; line l; u32 at, h, p, x; int ok = 1;
    if (!s) { err(k || v ? 87 : 0); return 0; }                 /* all NULL: "write the cache out"; there is none, and 0 is what Windows returns */
    ulock(&lock);
    HANDLE f_ = open_ini(f, 1); if (f_ == (HANDLE)-1) { uunlock(&lock); return 0; }
    if (!load(f_, &t)) { shut(f_); uunlock(&lock); return 0; }
    if (!k) { if (find_section(&t, s, &h, &p)) ok = splice(&t, h, section_end(&t, p), NULL, 0); }
    else if (find_key(&t, s, k, &at, &l, &x)) { while (l.e < t.n && blank(t.s[l.e])) l.e++; ok = v ? splice(&t, x, l.e > x ? l.e : x, v, len(v)) : splice(&t, at, l.next, NULL, 0); }
    else if (v) {
        if (find_section(&t, s, &h, &p)) at = insert_at(&t, p); else ok = add_section(&t, s, &at);
        if (ok && at && t.s[at - 1] != '\n') { ok = splice(&t, at, at, nl, 2); at += 2; }
        const u32 a = len(k), b = len(v);
        ok = ok && splice(&t, at, at, k, a) && splice(&t, at + a, at + a, q, 1) && splice(&t, at + a + 1, at + a + 1, v, b) && splice(&t, at + a + 1 + b, at + a + 1 + b, nl, 2);
    }
    ok = ok && store(f_, &t);
    shut(f_); uunlock(&lock); proc_free(t.s);
    return ok;
}
static BOOL WINAPI WritePrivateProfileStringA(const char *s, const char *k, const char *v, const char *f) { wchar *a = widen(s), *b = widen(k), *c = widen(v), *d = widen(f); const BOOL r = WritePrivateProfileStringW(a, b, c, d); const u32 e = TEB_LAST_ERROR(teb()); proc_free(a); proc_free(b); proc_free(c); proc_free(d); err(e); return r; }
static BOOL WINAPI WriteProfileStringW(const wchar *s, const wchar *k, const wchar *v) { return WritePrivateProfileStringW(s, k, v, NULL); }
static BOOL WINAPI WriteProfileStringA(const char *s, const char *k, const char *v) { return WritePrivateProfileStringA(s, k, v, NULL); }
static BOOL WINAPI WritePrivateProfileSectionW(const wchar *s, const wchar *v, const wchar *f)        /* v: lines, each with its zero, and one more */
{
    static const wchar nl[] = { '\r', '\n' }; text t = { 0 }; u32 h, p; int ok = 1;
    if (!s) { err(87); return 0; }
    if (!v) return WritePrivateProfileStringW(s, NULL, NULL, f);
    ulock(&lock);
    HANDLE f_ = open_ini(f, 1); if (f_ == (HANDLE)-1) { uunlock(&lock); return 0; }
    if (!load(f_, &t)) { shut(f_); uunlock(&lock); return 0; }
    if (find_section(&t, s, &h, &p)) ok = splice(&t, p, section_end(&t, p), NULL, 0); else ok = add_section(&t, s, &p);
    for (; ok && *v; v += len(v) + 1) { const u32 n = len(v); ok = splice(&t, p, p, v, n) && splice(&t, p + n, p + n, nl, 2); p += n + 2; }
    ok = ok && store(f_, &t);
    shut(f_); uunlock(&lock); proc_free(t.s);
    return ok;
}
static BOOL WINAPI WritePrivateProfileSectionA(const char *s, const char *v, const char *f)
{
    wchar *a = widen(s), *b = widen(f), *c = NULL; int (WINAPI *mb)(u32, u32, const char *, int, wchar *, int) = K("MultiByteToWideChar");
    if (v) { u32 n = 0; while (v[n] || (n && v[n - 1])) n++; n++; c = proc_alloc((size_t)(n + 1) * 2); if (c) { const int k = mb(0, 0, v, (int)n, c, (int)n); c[k > 0 ? k : 0] = 0; } }
    const BOOL r = WritePrivateProfileSectionW(a, c, b); proc_free(a); proc_free(b); proc_free(c);
    return r;
}
static BOOL WINAPI WriteProfileSectionW(const wchar *s, const wchar *v) { return WritePrivateProfileSectionW(s, v, NULL); }
static BOOL WINAPI WriteProfileSectionA(const char *s, const char *v) { return WritePrivateProfileSectionA(s, v, NULL); }
static BOOL WINAPI WritePrivateProfileStructW(const wchar *s, const wchar *k, const void *b, u32 n, const wchar *f)      /* hexadecimal digits and a sum */
{
    static const char hx[] = "0123456789ABCDEF"; const u8 *p = b; u8 sum = 0;
    if (!b) return WritePrivateProfileStringW(s, k, NULL, f);
    if (n > 1u << 20) { err(87); return 0; }
    wchar *o = proc_alloc(((size_t)n * 2 + 3) * 2); if (!o) { err(8); return 0; }
    for (u32 i = 0; i <= n; i++) { const u8 c = i < n ? p[i] : sum; o[i * 2] = (u8)hx[c >> 4]; o[i * 2 + 1] = (u8)hx[c & 15]; sum = (u8)(sum + c); }
    o[n * 2 + 2] = 0;
    const BOOL r = WritePrivateProfileStringW(s, k, o, f); proc_free(o);
    return r;
}
static BOOL WINAPI GetPrivateProfileStructW(const wchar *s, const wchar *k, void *b, u32 n, const wchar *f)
{
    text t; u8 sum = 0, *o = b; BOOL ok; if (!b || !s || !k || n > 1u << 20) { err(87); return 0; }
    look(s, k, NULL, f, &t); ok = t.s && t.n == n * 2 + 2;
    for (u32 i = 0; ok && i <= n; i++) { u8 c = 0; for (u32 j = 0; j < 2; j++) { const wchar d = low(t.s[i * 2 + j]); if (d >= '0' && d <= '9') c = (u8)(c * 16 + d - '0'); else if (d >= 'a' && d <= 'f') c = (u8)(c * 16 + d - 'a' + 10); else ok = 0; } if (i < n) { sum = (u8)(sum + c); if (ok) o[i] = c; } else if (c != sum) ok = 0; }
    proc_free(t.s); if (!ok) err(13);
    return ok;
}
static BOOL WINAPI WritePrivateProfileStructA(const char *s, const char *k, const void *b, u32 n, const char *f) { wchar *a = widen(s), *c = widen(k), *d = widen(f); const BOOL r = WritePrivateProfileStructW(a, c, b, n, d); proc_free(a); proc_free(c); proc_free(d); return r; }
static BOOL WINAPI GetPrivateProfileStructA(const char *s, const char *k, void *b, u32 n, const char *f) { wchar *a = widen(s), *c = widen(k), *d = widen(f); const BOOL r = GetPrivateProfileStructW(a, c, b, n, d); proc_free(a); proc_free(c); proc_free(d); return r; }

static const export_t prof[] = {
    E(GetPrivateProfileStringA), E(GetPrivateProfileStringW), E(GetPrivateProfileIntA), E(GetPrivateProfileIntW), E(GetPrivateProfileSectionA), E(GetPrivateProfileSectionW), E(GetPrivateProfileSectionNamesA), E(GetPrivateProfileSectionNamesW),
    E(GetPrivateProfileStructA), E(GetPrivateProfileStructW), E(WritePrivateProfileStringA), E(WritePrivateProfileStringW), E(WritePrivateProfileSectionA), E(WritePrivateProfileSectionW), E(WritePrivateProfileStructA), E(WritePrivateProfileStructW),
    E(GetProfileStringA), E(GetProfileStringW), E(GetProfileIntA), E(GetProfileIntW), E(GetProfileSectionA), E(GetProfileSectionW), E(WriteProfileStringA), E(WriteProfileStringW), E(WriteProfileSectionA), E(WriteProfileSectionW), { NULL, NULL }
};
USER_DLL(profile, "kernel32.dll", prof);
