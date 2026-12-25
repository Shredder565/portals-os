/*
 * webtest.c - tests of the web engine (web/) on the build machine. Compiled with
 * ASan and UBSan by run.sh.
 *
 *   webtest cases FILE...     page tests, the format is told at the top of cases/basic.txt
 *   webtest js FILE           a script whose finish() returns "ok <n>"
 *   webtest fuzz SECONDS SEED DIR   damaged pages, scripts, style sheets and pictures; nothing may crash, hang or leak
 *   webtest view FILE [URL]   a page's layout as text (for looking around)
 */
#include "webhost.h"
#include <dirent.h>
#include <math.h>

const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "allocator_may_return_null=1:detect_stack_use_after_return=0"; }

static char *slurp(const char *path, int *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    rewind(f);
    char *s = malloc((size_t)l + 1);
    if (fread(s, 1, (size_t)l, f) != (size_t)l) exit(2);
    s[l] = 0;
    *n = (int)l;
    fclose(f);
    return s;
}
static int passed, failed;
static Host H;
#define W 800
#define HH 600
static uint32_t pix[W * HH];
static void paint(web_page *p) { web_canvas cv = { pix, W, HH, W }; web_paint(p, &cv, 0, 0); }

/* ---- the case files ---- */
typedef struct Res { struct Res *next; char *url, *type, *head, *data; int len, status; } Res;
static Res *res;
static void res_clear(void) { for (Res *r; (r = res); ) { res = r->next; free(r->url); free(r->type); free(r->head); free(r->data); free(r); } }
static void serve(web_page *p)                                /* answers everything that was asked for */
{
    for (int k = 0; k < 200; k++) {
        web_tick(p);
        Rq *q = H.q;
        if (!q) { H.skew += 5; if (k > 20) break; continue; }
        H.q = q->next;
        Res *r = res;
        while (r && strcmp(r->url, q->url)) r = r->next;
        web_response a = { r ? r->status : 404, q->url, r ? r->type : "text/html", r ? r->head : "", r ? r->data : "", r ? r->len : 0, NULL };
        char echo[4600];
        if (strstr(q->url, "/echo")) { a.status = 200; a.type = "text/plain"; a.data = echo; a.len = snprintf(echo, sizeof echo, "%s|%s|%s", q->method, q->headers, q->body ? q->body : ""); }
        if (r && r->status == 0) a.error = "refused";
        if (q->p == p) web_fetched(p, q->id, &a);
        free(q->body); free(q);
    }
}
static void drop_requests(void) { for (Rq *q; (q = H.q); ) { H.q = q->next; free(q->body); free(q); } }
static void check(const char *name, const char *what, const char *got, const char *want, int sub)
{
    if (sub ? strstr(got, want) != NULL : !strcmp(got, want)) { passed++; return; }
    failed++;
    printf("FAIL %s: %s\n     got    %s\n     wanted %s%s\n", name, what, got, sub ? "... " : "", want);
}
static int hexv(const char *s) { return (int)strtol(s, NULL, 16); }
static int unesc(char *s) { char *o = s; for (char *c = s; *c; c++) { if (c[0] == '\\' && c[1] == 'n') { *o++ = '\n'; c++; } else if (c[0] == '\\' && c[1] == 'r') { *o++ = '\r'; c++; } else if (c[0] == '\\' && c[1] == 'x' && c[2] && c[3]) { char h[3] = { c[2], c[3], 0 }; *o++ = (char)hexv(h); c += 3; } else *o++ = *c; } *o = 0; return (int)(o - s); }
static void run_case(const char *name, char *body)
{
    memset(&H, 0, sizeof H);
    H.popup = -1; H.confirm = 1; H.verbose = getenv("WEB_VERBOSE") != NULL;
    res_clear();
    web_host w = host_for(&H);
    char url[512] = "http://t.example/dir/page.html", type[100] = "text/html";
    char *html = body, *acts = NULL;
    int scripts = 1;
    double zoom = 1;
    /* lines that begin with "@" come after the page; "+++ URL [TYPE [STATUS [HEADER]]]" begins another file */
    for (char *l = body; l && *l; ) {
        char *e = strchr(l, '\n');
        if (!strncmp(l, "+++ ", 4)) {
            char u[512] = "", t[100] = "text/html", hd[512] = "";
            int st = 200;
            if (e) *e = 0;
            sscanf(l + 4, "%511s %99s %d %511[^\n]", u, t, &st, hd);
            *l = 0;
            char *d = e ? e + 1 : l, *z = d;
            while (*z && strncmp(z, "+++ ", 4) && *z != '@') { char *q = strchr(z, '\n'); if (!q) { z += strlen(z); break; } z = q + 1; }
            Res *r = calloc(1, sizeof *r);
            char keep = *z;
            *z = 0;
            r->url = strdup(u); r->type = strdup(t); r->status = st;
            size_t hl = strlen(hd);
            r->head = malloc(hl + 3);
            strcpy(r->head, hd);
            if (hl) strcat(r->head, "\r\n");
            r->data = strdup(d); r->len = (int)strlen(d);
            if (!strncmp(r->data, "HEX ", 4)) { int k = 0; for (char *c = r->data + 4; c[0] && c[1]; ) { if (*c <= ' ') { c++; continue; } char q[3] = { c[0], c[1], 0 }; r->data[k++] = (char)hexv(q); c += 2; } r->len = k; }
            r->next = res; res = r;
            *z = keep;
            l = z;
            continue;
        }
        if (*l == '@') { if (l > body && l[-1] == '\n') l[-1] = 0; acts = l; break; }
        l = e ? e + 1 : NULL;
    }
    if (acts) {                                               /* "@url", "@type", "@noscript", "@zoom" before the page is made */
        for (;;) {
            if (!strncmp(acts, "@url ", 5)) sscanf(acts + 5, "%511s", url);
            else if (!strncmp(acts, "@type ", 6)) sscanf(acts + 6, "%99[^\n]", type);
            else if (!strncmp(acts, "@noscript", 9)) scripts = 0;
            else if (!strncmp(acts, "@zoom ", 6)) zoom = atof(acts + 6);
            else break;
            char *e = strchr(acts, '\n');
            if (!e) break;
            acts = e + 1;
        }
    }
    web_page *p = web_new(&w, url, W, HH, zoom, scripts);
    int n = (int)strlen(html);
    if (strstr(html, "\\x")) n = unesc(html);
    web_load(p, html, n, type);
    serve(p);
    int count = 0;
    for (char *l = acts; l && *l; ) {
        char *e = strchr(l, '\n'), *want, got[70000] = "";
        if (e) *e = 0;
        int sub = 0;
        if ((want = strstr(l, " ==> "))) { *want = 0; want += 5; } else if ((want = strstr(l, " =~ "))) { *want = 0; want += 4; sub = 1; }
        if (want) unesc(want);
        char *a = strchr(l, ' ');
        a = a ? a + 1 : l + strlen(l);
        int x = 0, y = 0, m = 0, c = 1;
        if (*l != '@') { l = e ? e + 1 : NULL; continue; }
        count++;
        if (!strncmp(l, "@eval ", 6)) { char *r = web_eval(p, a); snprintf(got, sizeof got, "%s", r ? r : "(dead)"); web_mem_free(p, r); }
        else if (!strncmp(l, "@px ", 4)) { sscanf(a, "%d %d", &x, &y); paint(p); snprintf(got, sizeof got, "%06x", pix[y * W + x] & 0xFFFFFF); }
        else if (!strncmp(l, "@click ", 7)) { sscanf(a, "%d %d %d %d", &x, &y, &m, &c); web_mouse(p, 0, x, y, 0, 0, m); web_mouse(p, 1, x, y, 0, c, m); web_mouse(p, 2, x, y, 0, c, m); serve(p); }
        else if (!strncmp(l, "@move ", 6)) { sscanf(a, "%d %d", &x, &y); snprintf(got, sizeof got, "%d", web_mouse(p, 0, x, y, 0, 0, 0)); }
        else if (!strncmp(l, "@drag ", 6)) { int x2, y2; sscanf(a, "%d %d %d %d", &x, &y, &x2, &y2); web_mouse(p, 0, x, y, 0, 0, 0); web_mouse(p, 1, x, y, 0, 1, 0); web_mouse(p, 0, x2, y2, 0, 0, 0); web_mouse(p, 2, x2, y2, 0, 1, 0); }
        else if (!strncmp(l, "@wheel ", 7)) { int d; sscanf(a, "%d %d %d", &x, &y, &d); web_wheel(p, x, y, 0, d); web_scroll_pos(p, &x, &y); snprintf(got, sizeof got, "%d", y); }
        else if (!strncmp(l, "@key ", 5)) {
            static const struct { const char *n; int k; } ks[] = { { "ArrowLeft", WEB_K_LEFT }, { "ArrowRight", WEB_K_RIGHT }, { "ArrowUp", WEB_K_UP }, { "ArrowDown", WEB_K_DOWN }, { "Home", WEB_K_HOME }, { "End", WEB_K_END }, { "PageUp", WEB_K_PGUP }, { "PageDown", WEB_K_PGDN }, { "Backspace", WEB_K_BACK }, { "Delete", WEB_K_DEL }, { "Enter", WEB_K_ENTER }, { "Tab", WEB_K_TAB }, { "Space", WEB_K_SPACE } };
            char k[40] = "";
            sscanf(a, "%39s %d", k, &m);
            for (int i = 0; i < 13; i++) if (!strcmp(ks[i].n, k)) web_key(p, ks[i].k, k, m);
        } else if (!strncmp(l, "@text ", 6)) web_text(p, a);
        else if (!strncmp(l, "@tick ", 6)) { H.skew += atof(a); serve(p); }
        else if (!strncmp(l, "@resize ", 8)) { sscanf(a, "%d %d", &x, &y); web_resize(p, x, y); }
        else if (!strncmp(l, "@seturl ", 8)) web_set_url(p, a);
        else if (!strncmp(l, "@popup ", 7)) H.popup = atoi(a);
        else if (!strncmp(l, "@prompt ", 8)) snprintf(H.prompt, sizeof H.prompt, "%s", a);
        else if (!strncmp(l, "@title", 6)) snprintf(got, sizeof got, "%s", web_title(p));
        else if (!strncmp(l, "@log", 4)) snprintf(got, sizeof got, "%s", H.log);
        else if (!strncmp(l, "@dialog", 7)) snprintf(got, sizeof got, "%s", H.dialog);
        else if (!strncmp(l, "@nav", 4)) { snprintf(got, sizeof got, "%s %s %d%s%s", H.nav_method, H.nav, H.nav_flags, *H.nav_body ? " " : "", H.nav_body); H.nav[0] = H.nav_method[0] = H.nav_body[0] = 0; }
        else if (!strncmp(l, "@hover", 6)) snprintf(got, sizeof got, "%s", web_hover_link(p) ? web_hover_link(p) : "");
        else if (!strncmp(l, "@selection", 10)) { char *s = web_selection(p, 0); snprintf(got, sizeof got, "%s", s ? s : ""); web_mem_free(p, s); }
        else if (!strncmp(l, "@selectall", 10)) web_select_all(p);
        else if (!strncmp(l, "@find ", 6)) { char what[200]; int dir = 0, cur; sscanf(a, "%d %199[^\n]", &dir, what); int k = web_find(p, what, dir, &cur); snprintf(got, sizeof got, "%d/%d", cur, k); }
        else if (!strncmp(l, "@scroll", 7)) { web_scroll_pos(p, &x, &y); snprintf(got, sizeof got, "%d", y); }
        else if (!strncmp(l, "@layout", 7)) { char *s = web_dump_layout(p); snprintf(got, sizeof got, "%s", s ? s : ""); web_mem_free(p, s); }
        else if (!strncmp(l, "@dom", 4)) { char *s = web_dump_dom(p); snprintf(got, sizeof got, "%s", s ? s : ""); web_mem_free(p, s); }
        else if (!strncmp(l, "@dead", 5)) snprintf(got, sizeof got, "%d", web_dead(p));
        else { printf("FAIL %s: unknown line %s\n", name, l); failed++; }
        if (want) { char what[300]; snprintf(what, sizeof what, "%s", l); check(name, what, got, want, sub); }
        l = e ? e + 1 : NULL;
    }
    if (!count) { printf("FAIL %s: nothing is checked\n", name); failed++; }
    paint(p);
    web_free(p);
    drop_requests();
    res_clear();
}
static void case_file(const char *path)
{
    int n;
    char *s = slurp(path, &n);
    const char *only = getenv("WEB_ONLY");
    for (char *c = strstr(s, "=== "); c; ) {
        char *e = strchr(c, '\n'), *nx = strstr(c + 4, "\n=== ");
        if (!e) break;
        *e = 0;
        if (nx) *nx = 0;
        if (!only || strstr(c + 4, only)) run_case(c + 4, e + 1);
        c = nx ? nx + 1 : NULL;
    }
    free(s);
}
static void js_file(const char *path)
{
    int n;
    char *s = slurp(path, &n);
    memset(&H, 0, sizeof H);
    H.verbose = 1;
    web_host w = host_for(&H);
    web_script_ms = 60000;
    web_page *p = web_new(&w, "http://t.example/", W, HH, 1, 1);
    char *html = malloc((size_t)n + 100);
    int k = sprintf(html, "<!doctype html><body><script>");
    memcpy(html + k, s, (size_t)n); k += n;
    k += sprintf(html + k, "</script>");
    web_load(p, html, k, "text/html; charset=utf-8");
    serve(p);
    char *r = web_eval(p, "finish()");
    if (r && !strncmp(r, "ok ", 3)) passed += atoi(r + 3);
    else { printf("FAIL %s: %s\n", path, r ? r : "(dead)"); failed++; }
    web_mem_free(p, r);
    web_free(p);
    drop_requests();
    free(html); free(s);
    web_script_ms = 4000;
}

/* ==== damaged input ============================================================================ */
static unsigned long long seed;
static unsigned rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (unsigned)(seed >> 11); }
typedef struct { char *d; int n; char name[64]; } File;
static File files[400];
static int nfiles;
static void add_file(const char *name, const char *d, int n) { if (nfiles < 400 && n < 200000) { File *f = &files[nfiles++]; f->d = malloc((size_t)n + 1); memcpy(f->d, d, (size_t)n); f->d[n] = 0; f->n = n; snprintf(f->name, sizeof f->name, "%s", name); } }
static const char *const bits[] = { "<table>", "</table>", "<tr>", "<td>", "<p>", "</p>", "<b>", "</i>", "<a href=x>", "<form>", "<select><option>", "<svg viewBox='0 0 1 1'>", "</svg>", "<style>", "</style>", "<script>", "</script>", "<!--", "-->", "<template>", "</template>", "&#x110000;", "&amp", "<br/>", "<title>", "<textarea>", "<div style='display:flex'>", "<div style='display:grid'>", "<div style='float:left;width:50%'>", "<div style='position:absolute;top:-1e30px'>",
    "\0", "\xff\xfe", "\xc0\x80", "{", "}", "(", ")", "[", "]", ";", ",", "calc(", "var(--a)", "1e309", "-1e30px", "99999999999", "NaN", "@media", "::before", ":not(", ":has(", ":nth-child(", "0x", "`${", "/*", "*/", "//", "=>", "...", "async ", "await ", "yield ", "function*", "class A extends ", "super.", "?.", "?" "?=", "#p", "new ", "delete ", "try{", "}catch(e){", "}finally{", "for(let x of ", "while(1)", "return", "break", "\\u", "/(a*)*b/", "Array(1e9)", ".length=", "[1e9]", "Symbol.iterator", "__proto__", "document.body.innerHTML", ".remove()", ".appendChild(", "document.body", "document.documentElement", "setTimeout(", "Promise", "Proxy", "Reflect", "JSON.parse(", ".sort(", ".splice(", "M0 0A", "Z", "url(#a)" };
static int mutate(char *o, int cap)
{
    File *f = &files[rnd() % (unsigned)nfiles];
    int n = f->n < cap ? f->n : cap;
    memcpy(o, f->d, (size_t)n);
    if (rnd() % 3 == 0 && n) n = (int)(rnd() % (unsigned)n) + 1;
    for (int k = (int)(rnd() % 12); k >= 0 && n; k--) switch (rnd() % 7) {
        case 0: o[rnd() % (unsigned)n] = (char)rnd(); break;
        case 1: o[rnd() % (unsigned)n] ^= (char)(1 << (rnd() & 7)); break;
        case 2: { int a = (int)(rnd() % (unsigned)n), l = (int)(rnd() % 64); if (a + l > n) l = n - a; memmove(o + a, o + a + l, (size_t)(n - a - l)); n -= l; break; }
        case 3: { int a = (int)(rnd() % (unsigned)n), l = (int)(rnd() % 200); if (a + l > n) l = n - a; if (n + l > cap) break; memmove(o + a + l, o + a, (size_t)(n - a)); n += l; break; }
        case 4: case 5: { const char *t = bits[rnd() % (sizeof bits / sizeof *bits)]; int l = (int)strlen(t), a = (int)(rnd() % (unsigned)n), c = rnd() % 20 == 0 ? 40 : 1; while (c-- && n + l < cap) { memmove(o + a + l, o + a, (size_t)(n - a)); memcpy(o + a, t, (size_t)l); n += l; } break; }
        case 6: { File *g = &files[rnd() % (unsigned)nfiles]; if (!g->n) break; int a = (int)(rnd() % (unsigned)g->n), l = (int)(rnd() % 400), at = (int)(rnd() % (unsigned)n); if (a + l > g->n) l = g->n - a; if (n + l > cap) break; memmove(o + at + l, o + at, (size_t)(n - at)); memcpy(o + at, g->d + a, (size_t)l); n += l; break; }
    }
    return n;
}
static const char *current;
static int fuzz(double secs, const char *dir)
{
    char path[1024];
    static char buf[300000], junk[300000];
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d)); ) if (e->d_name[0] != '.') {
        int n;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        char *s = slurp(path, &n);
        if (strstr(e->d_name, ".txt")) for (char *c = strstr(s, "=== "); c; ) { char *b = strchr(c, '\n'), *nx = strstr(c + 4, "\n=== "); if (!b) break; add_file(e->d_name, b + 1, (int)((nx ? nx : s + n) - b - 1)); c = nx ? nx + 1 : NULL; }
        else add_file(e->d_name, s, n);
        free(s);
    }
    if (d) closedir(d);
    if (!nfiles) { printf("FAIL fuzz: no files in %s\n", dir); return 1; }
    double end = h_real() + secs * 1000, worst = 0;
    int runs = 0, dead = 0;
    web_script_ms = 300;
    web_mem_limit = 48u << 20;
    current = getenv("WEB_FUZZ_OUT");
    while (h_real() < end) {
        unsigned long long s0 = seed;
        memset(&H, 0, sizeof H);
        H.popup = (int)(rnd() % 3); H.confirm = (int)(rnd() & 1);
        web_host w = host_for(&H);
        int n = mutate(buf, 250000), kind = (int)(rnd() % 8);
        if (current) { FILE *f = fopen(current, "wb"); if (f) { fprintf(f, "seed %llu kind %d\n", s0, kind); fwrite(buf, 1, (size_t)n, f); fclose(f); } }
        double t = h_real();
        web_page *p = web_new(&w, "http://t.example/a", 300 + (int)(rnd() % 600), 400, 1 + (rnd() % 3) * .5, 1);
        if (kind < 5) web_load(p, buf, n, "text/html");
        else {
            static const char *const pre[] = { "<!doctype html><body><div id=a class=b><p>x<b>y</b></p><input name=q><select><option>1</select></div><script>", "<!doctype html><body><div class=a id=x><p>one <b>two</b></p><ul><li>3</ul><table><tr><td>4</table></div><style>", "<!doctype html><body><svg width=90 height=90><path d='" }, *const post[] = { "</script>", "</style>", "'/></svg>" };
            int k = (int)strlen(pre[kind - 5]), z = (int)strlen(post[kind - 5]);
            memcpy(junk, pre[kind - 5], (size_t)k); memcpy(junk + k, buf, (size_t)n); memcpy(junk + k + n, post[kind - 5], (size_t)z);
            web_load(p, junk, k + n + z, "text/html; charset=utf-8");
        }
        for (int i = 0; i < 30 && !web_dead(p); i++) {
            if (web_tick(p) < 0 && !H.q) break;
            H.skew += 20;
            Rq *q = H.q;
            if (!q) continue;
            H.q = q->next;
            int m = mutate(junk, 100000);
            web_response a = { rnd() % 5 ? 200 : 404, q->url, q->kind == WEB_CSS ? "text/css" : q->kind == WEB_SCRIPT ? "text/javascript" : "image/png", "Access-Control-Allow-Origin: *\r\n", junk, m, NULL };
            web_fetched(p, q->id, &a);
            free(q->body); free(q);
        }
        web_canvas cv = { pix, W, HH, W };
        web_paint(p, &cv, -20, 10);
        for (int i = 0; i < 6 && !web_dead(p); i++) {
            int x = (int)(rnd() % 700), y = (int)(rnd() % 400);
            switch (rnd() % 6) {
            case 0: case 1: web_mouse(p, 0, x, y, 0, 0, 0); web_mouse(p, 1, x, y, 0, 1 + (int)(rnd() % 3), 0); web_mouse(p, 0, x + 60, y + 30, 0, 0, 0); web_mouse(p, 2, x, y, 0, 1, 0); break;
            case 2: web_text(p, "a\xc3\xa4\xf0\x9f\x98\x80"); web_key(p, 1 + (int)(rnd() % 13), "x", (int)(rnd() % 4)); break;
            case 3: web_find(p, "o", (int)(rnd() % 3) - 1, &x); break;
            case 4: web_wheel(p, x, y, 0, 200); web_resize(p, 200 + x, 300); break;
            case 5: { web_select_all(p); char *s = web_selection(p, 1); web_mem_free(p, s); web_zoom(p, 1 + (rnd() % 4) * .25); break; }
            }
        }
        web_paint(p, &cv, 0, 0);
        char *l = web_dump_layout(p);
        web_mem_free(p, l);
        dead += web_dead(p);
        web_free(p);
        drop_requests();
        t = h_real() - t;
        if (t > worst) worst = t;
        if (t > 20000) { printf("FAIL fuzz: seed %llu took %.0f ms\n", s0, t); return 1; }
        runs++;
    }
    printf("fuzz: %d damaged pages, %d stopped for memory, slowest %.0f ms\n", runs, dead, worst);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: webtest cases|js|fuzz|view ...\n"); return 2; }
    if (!strcmp(argv[1], "cases")) for (int i = 2; i < argc; i++) case_file(argv[i]);
    else if (!strcmp(argv[1], "js")) for (int i = 2; i < argc; i++) js_file(argv[i]);
    else if (!strcmp(argv[1], "fuzz") && argc > 4) { seed = strtoull(argv[3], NULL, 10) | 1; if (fuzz(atof(argv[2]), argv[4])) failed++; else passed++; for (int i = 0; i < nfiles; i++) free(files[i].d); }
    else if (!strcmp(argv[1], "view")) { int n; char *s = slurp(argv[2], &n); H.verbose = 1; web_host w = host_for(&H); web_page *p = web_new(&w, argc > 3 ? argv[3] : "http://t.example/", W, HH, 1, 1); web_load(p, s, n, "text/html"); serve(p); char *l = web_dump_layout(p); puts(l ? l : "(dead)"); web_mem_free(p, l); web_free(p); drop_requests(); free(s); }
    printf("%d checks passed, %d failed\n", passed, failed);
    return failed != 0;
}
