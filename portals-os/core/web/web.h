/*
 * web.h - the Portals web engine: HTML, CSS, layout, painting, JavaScript.
 *
 * Plain C without any system calls of its own: the program that uses it (the
 * browser apps/dimensions, or tests/web on the build machine) gives it a
 * web_host with a clock, text drawing and a way to fetch addresses. One
 * web_page is one document; everything a page allocates belongs to it, is
 * counted against a limit and is freed with it. All calls for one page must
 * come from one thread. README.md says what the engine can and cannot do.
 */
#ifndef PORTALS_WEB_H
#define PORTALS_WEB_H
#include <stddef.h>
#include <stdint.h>

typedef struct web_page web_page;

enum { WEB_SANS, WEB_SERIF, WEB_MONO };
typedef struct { int px; unsigned char bold, italic, family; } web_font;
typedef struct { uint32_t *px; int w, h, stride; } web_canvas;         /* 0x00RRGGBB, stride in pixels */
typedef struct { int x0, y0, x1, y1; } web_rect;

/* what a fetch is for (the host may block by kind; the engine checks the answer) */
enum { WEB_DOC, WEB_CSS, WEB_SCRIPT, WEB_IMAGE, WEB_XHR };
typedef struct {
    int id, kind;
    const char *method, *url;                 /* absolute, http(s) or (from a file: page) file */
    const char *headers;                      /* extra lines "Name: value\r\n", or NULL */
    const void *body; int body_len;
    const char *referrer;                     /* what may be sent as Referer, or NULL */
    const char *page_url;                     /* the document that asks */
    int credentials;                          /* 1: cookies may be sent and kept */
} web_request;
typedef struct {
    int status;                               /* HTTP status; 0: no answer (error says why) */
    const char *url;                          /* after redirects */
    const char *type;                         /* Content-Type */
    const char *headers;                      /* raw header lines (CRLF) for scripts; may be NULL */
    const void *data; int len;
    const char *error;
} web_response;

enum { WEB_CUR_ARROW, WEB_CUR_HAND, WEB_CUR_TEXT, WEB_CUR_WAIT, WEB_CUR_MOVE, WEB_CUR_NO, WEB_CUR_CROSS };

typedef struct web_host {
    void *ctx;
    double (*now)(void *ctx);                                                      /* milliseconds, monotonic */
    double (*wall)(void *ctx);                                                     /* milliseconds since 1970 UTC */
    int    (*tz_minutes)(void *ctx, double utc_ms);                                /* minutes east of UTC (NULL: 0) */
    void   (*random)(void *ctx, void *buf, int n);
    int    (*text_width)(void *ctx, const web_font *f, const uint16_t *s, int n);
    void   (*font_metrics)(void *ctx, const web_font *f, int *ascent, int *descent);
    void   (*draw_text)(void *ctx, web_canvas *cv, const web_font *f, int x, int top, const uint16_t *s, int n, uint32_t rgb, int rtl, const web_rect *clip);
    int    (*fetch)(void *ctx, web_page *p, const web_request *rq);                /* answers later with web_fetched; 0: refused */
    void   (*invalidate)(void *ctx, web_page *p);                                  /* paint again soon */
    void   (*title)(void *ctx, web_page *p, const char *title);
    void   (*navigate)(void *ctx, web_page *p, const char *url, const char *method, const char *ctype, const void *body, int len, int flags);
    void   (*url_changed)(void *ctx, web_page *p, const char *url, int replace);   /* history.pushState and replaceState, #fragment */
    void   (*history)(void *ctx, web_page *p, int delta);
    int    (*dialog)(void *ctx, web_page *p, int kind, const char *text, const char *def, char *out, int cap);  /* 0 alert, 1 confirm, 2 prompt */
    int    (*popup)(void *ctx, web_page *p, const char *const *items, int n, int cur, int x, int y, int w);     /* <select>: the choice or -1 */
    void   (*copy)(void *ctx, const char *text);
    int    (*poll)(void *ctx, web_page *p);                                        /* a long script runs: 1 = stop it */
    void   (*log)(void *ctx, web_page *p, const char *text);
    char  *(*get_cookies)(void *ctx, web_page *p, const char *url);                /* for document.cookie; free with free_mem */
    void   (*set_cookie)(void *ctx, web_page *p, const char *url, const char *line);
    void   (*free_mem)(void *ctx, void *m);
} web_host;
#define WEB_NAV_NEWTAB 1
#define WEB_NAV_REPLACE 2
#define WEB_NAV_RELOAD 8
#define WEB_NAV_USER 4                        /* a click or key did it, not a script by itself */

/* ---- a page -------------------------------------------------------------- */
web_page *web_new(const web_host *h, const char *url, int w, int hgt, double zoom, int scripts);
void web_free(web_page *p);
/* the document's bytes (ctype: Content-Type or NULL) */
void web_load(web_page *p, const void *data, int len, const char *ctype);
void web_fetched(web_page *p, int id, const web_response *r);
void web_resize(web_page *p, int w, int h);
void web_zoom(web_page *p, double zoom);
int  web_tick(web_page *p);                   /* run timers and pending work; returns ms until the next call (-1: nothing waits) */
void web_paint(web_page *p, web_canvas *cv, int x, int y);      /* the viewport into cv at x, y */
int  web_dead(web_page *p);                   /* 1: it used too much memory and was stopped */
int  web_loading(web_page *p);                /* fetches under way */
const char *web_url(web_page *p);
const char *web_title(web_page *p);
void web_doc_size(web_page *p, int *w, int *h);
void web_scroll_pos(web_page *p, int *x, int *y);
void web_scroll_to(web_page *p, int x, int y);
void web_go_fragment(web_page *p, const char *id);
/* back or forward to an address this page gave itself (pushState, #fragment) */
void web_set_url(web_page *p, const char *url);
void web_set_referrer(web_page *p, const char *ref);

/* ---- input ----------------------------------------------------------------- */
#define WEB_SHIFT 1
#define WEB_CTRL 2
#define WEB_ALT 4
enum { WEB_K_LEFT = 1, WEB_K_RIGHT, WEB_K_UP, WEB_K_DOWN, WEB_K_HOME, WEB_K_END, WEB_K_PGUP, WEB_K_PGDN, WEB_K_BACK, WEB_K_DEL, WEB_K_ENTER, WEB_K_TAB, WEB_K_ESC, WEB_K_SPACE, WEB_K_OTHER };
int  web_mouse(web_page *p, int what, int x, int y, int button, int clicks, int mods);  /* what 0 move, 1 down, 2 up, 3 leave; returns the cursor */
int  web_wheel(web_page *p, int x, int y, int dx, int dy);
int  web_key(web_page *p, int key, const char *name, int mods);  /* a key went down; 1: the page used it */
int  web_text(web_page *p, const char *utf8);  /* typed or pasted text; 1: used */
const char *web_hover_link(web_page *p);      /* the address under the pointer or NULL */
int  web_editing(web_page *p);                /* a text box has the focus */
void web_focus(web_page *p, int on);
char *web_selection(web_page *p, int cut);    /* the selected text (web_mem_free), NULL if none */
void web_select_all(web_page *p);
int  web_find(web_page *p, const char *what, int dir, int *cur);   /* matches; dir 0 first, 1 next, -1 previous; NULL ends */
void web_mem_free(web_page *p, void *m);

/* ---- for tests and tools ------------------------------------------------------ */
char *web_eval(web_page *p, const char *script);       /* the result as text (web_mem_free) */
char *web_dump_dom(web_page *p);
char *web_dump_layout(web_page *p);
size_t web_mem_used(web_page *p);
extern double web_script_ms;                  /* the longest one turn of scripts may run (default 4000) */
extern size_t web_mem_limit;                  /* bytes per page (default 384 MB) */

/* ---- addresses (url.c) --------------------------------------------------------- */
/* rel against base ("" or NULL: none) -> an absolute, normalised address in out; 0 if it is not one */
int  web_url_join(const char *base, const char *rel, char *out, int cap);
int  web_url_origin(const char *url, char *out, int cap);          /* "https://host[:port]", or "null" */
int  web_url_host(const char *url, char *out, int cap);
int  web_same_origin(const char *a, const char *b);
#define WEB_URL_MAX 8192
#endif
