/*
 * webhost.h - a stand-in for the browser on the build machine: a clock, text of
 * fixed widths (every letter half as wide as the font is high, CJK full width)
 * drawn as blocks, and requests answered from a table or a directory.
 */
#ifndef WEBHOST_H
#define WEBHOST_H
#include "../../web/web.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct Rq { struct Rq *next; web_page *p; int id, kind; char url[2048], method[24], headers[2048]; char *body; int len; } Rq;
typedef struct { Rq *q; const char *dir; char nav[2048], nav_method[16], nav_body[2048], title[256], dialog[512], log[65536], url[2048], cookies[512], prompt[64]; int nav_flags, nnav, inval, hist, popup, verbose, confirm; double skew; } Host;
static double h_real(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static double h_now(void *c) { return h_real() + ((Host *)c)->skew; }
static double h_wall(void *c) { (void)c; return 1735128000000.0; }
static void h_random(void *c, void *b, int n) { (void)c; for (int i = 0; i < n; i++) ((unsigned char *)b)[i] = (unsigned char)(rand() >> 5); }
static int h_width(void *c, const web_font *f, const uint16_t *s, int n) { (void)c; int w = 0; for (int i = 0; i < n; i++) w += s[i] >= 0x2E80 && s[i] < 0xD800 ? f->px : (s[i] >= 0x300 && s[i] < 0x370) || (s[i] & 0xFC00) == 0xDC00 || s[i] == 0x200B ? 0 : (f->px + 1) / 2; return w; }
static void h_metrics(void *c, const web_font *f, int *a, int *d) { (void)c; *a = (f->px * 4 + 2) / 5; *d = f->px - *a; }
static void h_draw(void *c, web_canvas *cv, const web_font *f, int x, int top, const uint16_t *s, int n, uint32_t rgb, int rtl, const web_rect *cl)
{
    (void)rtl;
    for (int i = 0; i < n; i++) {
        int w = h_width(c, f, s + i, 1);
        if (s[i] > 32 && s[i] != 0xA0) for (int y = top + f->px / 5; y < top + f->px * 4 / 5; y++) for (int k = x; k < x + w - 1; k++) if (k >= cl->x0 && k < cl->x1 && y >= cl->y0 && y < cl->y1) cv->px[y * cv->stride + k] = rgb & 0xFFFFFF;
        x += w;
    }
}
static int h_fetch(void *c, web_page *p, const web_request *r)
{
    Host *h = c;
    Rq *q = calloc(1, sizeof *q), **at = &h->q;
    q->p = p; q->id = r->id; q->kind = r->kind;
    snprintf(q->url, sizeof q->url, "%s", r->url); snprintf(q->method, sizeof q->method, "%s", r->method); snprintf(q->headers, sizeof q->headers, "%s", r->headers ? r->headers : "");
    if (r->body_len) { q->body = malloc((size_t)r->body_len + 1); memcpy(q->body, r->body, (size_t)r->body_len); q->body[r->body_len] = 0; q->len = r->body_len; }
    while (*at) at = &(*at)->next;
    *at = q;
    return 1;
}
static void h_inval(void *c, web_page *p) { (void)p; ((Host *)c)->inval++; }
static void h_title(void *c, web_page *p, const char *t) { (void)p; snprintf(((Host *)c)->title, 256, "%s", t); }
static void h_nav(void *c, web_page *p, const char *u, const char *m, const char *ct, const void *b, int n, int fl) { (void)p; (void)ct; Host *h = c; snprintf(h->nav, sizeof h->nav, "%s", u); snprintf(h->nav_method, sizeof h->nav_method, "%s", m); snprintf(h->nav_body, sizeof h->nav_body, "%.*s", n, b ? (const char *)b : ""); h->nav_flags = fl; h->nnav++; }
static void h_url(void *c, web_page *p, const char *u, int rep) { (void)p; (void)rep; snprintf(((Host *)c)->url, 2048, "%s", u); }
static void h_hist(void *c, web_page *p, int d) { (void)p; ((Host *)c)->hist = d; }
static int h_dialog(void *c, web_page *p, int k, const char *t, const char *d, char *o, int cap) { (void)p; (void)d; Host *h = c; snprintf(h->dialog, sizeof h->dialog, "%d:%s", k, t); if (k == 2) snprintf(o, (size_t)cap, "%s", h->prompt); return h->confirm; }
static int h_popup(void *c, web_page *p, const char *const *it, int n, int cur, int x, int y, int w) { (void)p; (void)it; (void)cur; (void)x; (void)y; (void)w; int k = ((Host *)c)->popup; return k < n ? k : -1; }
static void h_log(void *c, web_page *p, const char *t) { (void)p; Host *h = c; size_t n = strlen(h->log); if (n + strlen(t) + 2 < sizeof h->log) { strcat(h->log, t); strcat(h->log, "\n"); } if (h->verbose) fprintf(stderr, "  [log] %s\n", t); }
static char *h_getck(void *c, web_page *p, const char *u) { (void)p; (void)u; return strdup(((Host *)c)->cookies); }
static void h_setck(void *c, web_page *p, const char *u, const char *l) { (void)p; (void)u; Host *h = c; size_t n = strcspn(l, ";"); if (strlen(h->cookies) + n + 3 < sizeof h->cookies) { if (*h->cookies) strcat(h->cookies, "; "); strncat(h->cookies, l, n); } }
static void h_free(void *c, void *m) { (void)c; free(m); }
static web_host host_for(Host *h)
{
    web_host w = { h, h_now, h_wall, NULL, h_random, h_width, h_metrics, h_draw, h_fetch, h_inval, h_title, h_nav, h_url, h_hist, h_dialog, h_popup, NULL, NULL, h_log, h_getck, h_setck, h_free };
    return w;
}
#endif
