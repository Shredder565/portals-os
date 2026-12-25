/*
 * wint.h - the inside of the web engine (see web.h): memory, strings, names,
 * the document tree, computed styles, boxes and the page.
 */
#ifndef PORTALS_WINT_H
#define PORTALS_WINT_H
#include "web.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>


typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int32_t s32; typedef int64_t s64;
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define NOINLINE __attribute__((noinline))
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline float fmin2(float a, float b) { return a < b ? a : b; }
static inline float fmax2(float a, float b) { return a > b ? a : b; }

/* ---- memory (util.c) ---------------------------------------------------------
 * Every allocation of a page is in one list and counted. When the limit is
 * reached (or malloc fails) control goes back to the engine's entry point
 * (web_* in page.c), which marks the page as dead; nothing has to check for
 * NULL. Memory comes zeroed. */
typedef struct MemH { struct MemH *prev, *next; size_t size; size_t magic; } MemH;
typedef struct Mem { MemH head; size_t used, limit; void *jb[5]; int armed; char *stack; } Mem;
void *wa(Mem *m, size_t n);
void *wan(Mem *m, size_t n, size_t each);       /* n * each, checked */
void *wr(Mem *m, void *p, size_t n);            /* grow or shrink (new bytes are not cleared) */
void wf(Mem *m, void *p);
void mem_die(Mem *m) __attribute__((noreturn));
void mem_free_all(Mem *m);
/* 1 while there is room on the C stack (recursion over hostile input asks this) */
#define STACK_LIMIT (3 * 1024 * 1024)
static inline int stack_ok(Mem *m) { char *here = (char *)__builtin_frame_address(0); size_t d = m->stack > here ? (size_t)(m->stack - here) : (size_t)(here - m->stack); return !m->stack || d < STACK_LIMIT; }

typedef struct Chunk { struct Chunk *next; size_t at, size; } Chunk;
typedef struct Arena { Mem *m; Chunk *c; size_t total; } Arena;
void *aa(Arena *a, size_t n);
char *astr(Arena *a, const char *s, int n);
void arena_free(Arena *a);
/* a growing array: GROW(mem, ptr, count, cap) makes room for one more */
#define GROW(m, p, n, cap) do { if ((n) >= (cap)) { int nc_ = (cap) ? (cap) * 2 : 8; if (nc_ < 0 || nc_ > (1 << 28)) mem_die(m); (p) = wr(m, p, (size_t)nc_ * sizeof *(p)); (cap) = nc_; } } while (0)

typedef struct Buf { Mem *m; char *p; int n, cap; } Buf;
void bput(Buf *b, const void *s, int n);
void bstr(Buf *b, const char *s);
void bch(Buf *b, int c);
void bfmt(Buf *b, const char *f, ...) __attribute__((format(printf, 2, 3)));
void butf(Buf *b, u32 cp);
char *bdone(Buf *b);                            /* NUL-terminated (never NULL) */
char *wdup(Mem *m, const char *s);
char *wdupn(Mem *m, const char *s, int n);
int  utf8_next(const char *s, int n, int *i);   /* the code point at *i (0xFFFD if damaged), *i moves on */
int  utf8_put(char *o, u32 cp);
u16 *to_utf16(Mem *m, const char *s, int n, int *out_n);
char *from_utf16(Mem *m, const u16 *s, int n, int *out_n);
static inline int is_ws(int c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f'; }
static inline int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int  ieq(const char *a, const char *b);
int  ieqn(const char *a, const char *b, int n);
int  istarts(const char *s, const char *pre);
const char *istrstr(const char *s, const char *what);
double parse_double(const char *s, const char **end);     /* plain decimal: [+-]digits[.digits][e..] */
u32  hash_bytes(const void *p, int n);
char *base64_decode(Mem *m, const char *s, int n, int *out_n);

/* ---- names: strings by number ---------------------------------------------------- */
enum { N_NONE = 0,
#define X(n) N_##n,
#define Y(n, s) N_##n,
#include "names.h"
#undef X
#undef Y
       N_KNOWN };
typedef struct Names { Mem *m; char **s; int n, cap; int *hash; int hcap; } Names;
void names_init(Names *t, Mem *m);
int  name_of(Names *t, const char *s, int n);             /* makes it if new */
int  name_find(Names *t, const char *s, int n);           /* 0 if it does not exist */
static inline const char *name_str(Names *t, int id) { return id > 0 && id < t->n ? t->s[id] : ""; }

/* ---- the document ------------------------------------------------------------------ */
enum { ND_DOC = 9, ND_ELEM = 1, ND_TEXT = 3, ND_COMMENT = 8, ND_DOCTYPE = 10, ND_FRAG = 11 };
typedef struct web_page Page;
typedef struct Node Node;
typedef struct Style Style;
typedef struct Box Box;
typedef struct Image Image;
typedef struct Attr { int name; char *val; } Attr;
typedef struct Listener { struct Listener *next; int type; u8 capture, once, passive, dead; u64 fn; } Listener;
struct Node {
    u8 type, ns;                               /* ns: 0 HTML, 1 SVG and other foreign elements */
    u8 checked, dirty_checked, dirty_value, disabled_, hoverf, activef;
    u8 script_done, parser_made, seen, img_error;
    int name;
    Node *parent, *first, *last, *prev, *next;
    Attr *attrs; int nattrs, acap;
    char *text; int len;                       /* text and comments */
    int idn; int *cls; int ncls;               /* id and classes as names (from the attributes) */
    Style *st, *before, *after;
    Box *box;                                  /* the box of the last layout */
    Node *all_prev, *all_next; u32 mark;
    u64 js;                                    /* the wrapper object (a JV), 0 if none */
    Listener *lis;
    char *value; int caret, sel;               /* form fields: the text; caret and selection end (bytes) */
    int scroll_x, scroll_y;
    Image *img;
    Node *form_owner, *tmpl;                    /* template: its content */
    Page *pg;
};
Node *node_new(Page *p, int type, int name);
Node *node_text(Page *p, const char *s, int n);
void node_append(Node *parent, Node *c);
void node_insert(Node *parent, Node *c, Node *before);    /* before NULL: at the end */
void node_remove(Node *c);
void node_free_tree(Node *n);
void node_free_one(Node *n);
Node *node_clone(Node *n, int deep);
const char *attr(Node *n, int name);           /* NULL if there is none */
void attr_set(Node *n, int name, const char *val);
void attr_del(Node *n, int name);
Node *node_walk(Node *n, Node *root);          /* the next node in document order inside root */
Node *node_skip(Node *n, Node *root);          /* ... leaving out n's children */
int  node_in(Node *n, Node *anc);              /* n is anc or below it */
int  node_connected(Node *n);
Node *find_elem(Node *root, int name);
Node *doc_elem(Page *p);
Node *doc_body(Page *p);
Node *doc_head(Page *p);
Node *by_id(Page *p, int idn);
char *node_text_content(Node *n, int *len);
void node_set_text(Node *n, const char *s, int len);
void html_serialize(Buf *b, Node *n, int outer);
int  is_void_elem(int name);
int  node_depth_ok(Node *parent, Node *c);

/* ---- the HTML parser (html.c) ------------------------------------------------------- */
typedef struct Parser Parser;
Parser *parser_new(Page *p, Node *context);      /* context: a fragment for innerHTML, else NULL */
void parser_feed(Parser *ps, const char *s, int n);
void parser_write(Parser *ps, const char *s, int n);      /* document.write: at the current place */
Node *parser_run(Parser *ps, int eof);           /* NULL: out of input (or finished); else a script element to run first */
Node *parser_root(Parser *ps);
int  parser_done(Parser *ps);
void parser_free(Parser *ps);
void parser_roots(Parser *ps, void (*fn)(Page *p, Node *n));
void html_fragment(Page *p, Node *into, Node *context, const char *s, int n);    /* parse s as context's content and append to into */
char *html_decode(Page *p, const void *data, int len, const char *ctype, int *out_n);    /* any charset -> UTF-8 */
int  html_entity(const char *s, int n, char *out, int *used, int in_attr);       /* at s[0] = '&'; bytes written, 0: none */
int  decode_charset(Mem *m, const u8 *d, int n, const char *cs, Buf *out);

/* ---- CSS (css.c) ---------------------------------------------------------------------- */
enum { TK_END, TK_IDENT, TK_FUNC, TK_AT, TK_HASH, TK_STR, TK_URL, TK_NUM, TK_PCT, TK_DIM, TK_DELIM, TK_COLON, TK_SEMI, TK_COMMA, TK_LB, TK_RB, TK_LP, TK_RP, TK_LC, TK_RC, TK_CDO };
enum { UN_NONE, UN_PX, UN_EM, UN_REM, UN_EX, UN_CH, UN_VW, UN_VH, UN_VMIN, UN_VMAX, UN_PT, UN_PC, UN_IN, UN_CM, UN_MM, UN_Q, UN_DEG, UN_RAD, UN_GRAD, UN_TURN, UN_S, UN_MS, UN_FR, UN_LH, UN_DPI, UN_DPCM, UN_DPPX };
typedef struct Tok { u8 t, unit, ws; char ch; float v; int n; const char *s; int kw; u32 col; u8 iscol; } Tok;   /* ws: white space before it; kw: css keyword number of an identifier; col: a colour (name or #hex) */
typedef struct Decl { short prop; u8 important, has_var; int ntok; Tok *tok; int custom; } Decl;  /* custom: name number of --x */
typedef struct Sel Sel;
typedef struct Rule { Sel *sel; Decl *decl; int ndecl; u32 spec; int order; struct Media *media; } Rule;
typedef struct Media { struct Media *outer; Tok *tok; int ntok; } Media;
typedef struct Sheet { struct Sheet *next; Arena a; Rule *rules; int nrules, caprules; Node *owner; char *url; int origin, disabled; Media *media; char **imports; int nimports, loading; int order; } Sheet;
Sheet *css_parse(Page *p, const char *s, int n, const char *url, int origin);
Decl *css_parse_decls(Page *p, Arena *a, const char *s, int n, const char *url, int *count);
void css_sheet_free(Page *p, Sheet *s);
int  css_media_ok(Page *p, Media *m);
int  css_media_text(Page *p, const char *s);
Sel *css_parse_selectors(Page *p, Arena *a, const char *s, int n);     /* NULL: a syntax error */
int  sel_match_any(Page *p, Sel *list, Node *n, Node *scope);
int  css_color(const char *s, u32 *out);
int  css_prop(const char *s, int n);
const char *css_prop_name(int prop);
void css_decl_text(Buf *b, const Decl *d);
Tok *css_tokens(Arena *a, const char *s, int n, int *count, const char *base);

/* lengths */
enum { L_AUTO, L_LEN, L_NONE, L_MIN, L_MAX, L_FIT, L_EXPR };
typedef struct LExpr { u8 op; float v, pct; struct LExpr *a, *b; } LExpr;   /* op 0 value, '+', '-', '*', '/', 'm' min, 'M' max */
typedef struct Len { u8 k; float v, pct; LExpr *e; } Len;
float len_px(const Len *l, float base);
static inline int len_is(const Len *l) { return l->k == L_LEN || l->k == L_EXPR; }
int len_has_pct(const Len *l);

enum { D_NONE, D_INLINE, D_BLOCK, D_LIST_ITEM, D_INLINE_BLOCK, D_FLEX, D_INLINE_FLEX, D_GRID, D_INLINE_GRID, D_TABLE, D_INLINE_TABLE, D_ROW_GROUP, D_HEAD_GROUP, D_FOOT_GROUP, D_ROW, D_CELL, D_CAPTION, D_COL, D_COL_GROUP, D_CONTENTS, D_FLOW_ROOT };
enum { POS_STATIC, POS_REL, POS_ABS, POS_FIXED, POS_STICKY };
enum { AL_START, AL_LEFT, AL_RIGHT, AL_CENTER, AL_JUSTIFY, AL_END };
enum { WS_NORMAL, WS_PRE, WS_NOWRAP, WS_PRE_WRAP, WS_PRE_LINE };
enum { VA_BASE, VA_SUB, VA_SUPER, VA_TOP, VA_TTOP, VA_MIDDLE, VA_BOTTOM, VA_TBOTTOM, VA_LEN };
enum { OV_VISIBLE, OV_HIDDEN, OV_SCROLL, OV_AUTO, OV_CLIP };
enum { BS_NONE, BS_SOLID, BS_DASHED, BS_DOTTED, BS_DOUBLE, BS_GROOVE, BS_RIDGE, BS_INSET, BS_OUTSET, BS_HIDDEN };
enum { LS_NONE, LS_DISC, LS_CIRCLE, LS_SQUARE, LS_DECIMAL, LS_LALPHA, LS_UALPHA, LS_LROMAN, LS_UROMAN, LS_DECZERO, LS_LGREEK };
enum { JC_NORMAL, JC_START, JC_END, JC_CENTER, JC_BETWEEN, JC_AROUND, JC_EVENLY, JC_STRETCH, JC_BASELINE, JC_AUTO };
enum { TOP, RIGHT, BOTTOM, LEFT };
typedef struct Vars { struct Vars *up; int n; struct { int name; Tok *t; int nt; u8 busy, done; } v[]; } Vars;
typedef struct Grad { u8 radial, repeat, circle; float angle; u8 has_angle; int to; int n; struct { u32 c; float at; u8 kind; } s[]; } Grad;   /* kind 0 none, 1 fraction, 2 px */
typedef struct Track { u8 k, mk; float v, m; Len len, min; u8 fit; } Track;          /* k, mk: 0 length, 1 fr, 2 auto, 3 min-content, 4 max-content; mk: the minimum */
typedef struct Tracks { int n; int auto_rep_at, auto_rep_n, auto_fit; Track t[]; } Tracks;
typedef struct Areas { int n; struct { int name; short r0, c0, r1, c1; } a[]; } Areas;
typedef struct Content { int n; struct { u8 k; const char *s; int arg; } i[]; } Content;    /* k 0 string, 1 attr, 2 counter, 3 image, 4 open-quote, 5 close-quote */
struct Style {
    /* inherited */
    u32 color;
    float font_px, line_h; u8 line_k;                 /* line_k 0 normal, 1 times font size, 2 px */
    short weight; u8 italic, family;
    u8 align, wspace, rtl, list, list_pos, visible, transform, cursor, wrap_any, collapse, caption_side, user_select, small_caps, pointer_none;
    float letter, word, indent, spacing_x, spacing_y;
    u32 decor_c; u8 decor;                            /* underline 1, overline 2, line-through 4 (propagates) */
    Vars *vars;
    /* not inherited */
    u8 display, pos, flt, clear, ovx, ovy, border_box, valign; Len valign_len;
    Len w, h, minw, maxw, minh, maxh;
    Len mar[4], pad[4], inset[4];
    float bw[4]; u8 bs[4]; Len gap_r, gap_c, tx, ty;
    u8 fdir, fwrap, justify, aitems, aself, acontent, jitems, jself; float grow, shrink; Len basis; int order;
    Tracks *cols, *rows; Areas *areas; short gc0, gc1, gr0, gr1; int garea; u8 gflow; Tracks *acols, *arows;
    u8 fixed_table, unicode_bidi, has_z; int z; float aspect;
    Content *content; int counter_reset, counter_inc, counter_inc_n;
    float line_clamp;
    /* painting only (from here on a change needs no new layout) */
    u32 bg, bc[4]; Len radius[4]; Image *bgimg; Grad *grad; u8 bgrep, bgsize_k, bgclip; Len bgx, bgy, bgw, bgh;
    float opacity; u8 has_shadow, shadow_in; float shx, shy, shblur, shspread; u32 shc;
    float olw, olo; u8 ols; u32 olc; u8 objfit; Len objx, objy; u8 appearance_none;
};
void style_all(Page *p);                                /* (style.c) computes every element's style; sets p->need_layout / need_paint */
void style_init_root(Page *p, Style *s);
void style_anon(Style *out, const Style *parent, int display);        /* an anonymous box's style */
const char *style_get_text(Page *p, Node *n, const char *prop, Buf *b);       /* getComputedStyle */

/* ---- images (image.c) ------------------------------------------------------------------ */
struct Image { Image *next; char *url; int state, w, h, pw, ph, refs; u32 *px; int alpha, nframes, frame; u32 **frames; int *delay; double t0; int fetch; Node *waiters[1]; };   /* state 0 new, 1 loading, 2 ready, 3 failed; pw, ph: the size of px if it is not w, h (SVG) */
Image *image_get(Page *p, const char *url);
int  image_decode(Mem *m, const u8 *d, int n, Image *im);
void image_free_px(Mem *m, Image *im);
int  svg_image(Page *p, const void *data, int len, Image *im);
void svg_paint(Page *p, web_canvas *cv, Node *svg, float x, float y, float w, float h, web_rect clip, u32 color);

/* ---- layout (layout.c) ---------------------------------------------------------------------- */
enum { B_BLOCK, B_INLINE, B_TEXT, B_FLEX, B_GRID, B_TABLE, B_TGROUP, B_ROW, B_CELL, B_CAPTION, B_REPL, B_BR, B_COL };
enum { F_TEXT, F_ATOM, F_INLINE };
enum { I_TEXT, I_OPEN, I_CLOSE, I_ATOM, I_BR, I_FLOAT, I_ABS };
typedef struct Frag { u8 k, level, first, last_, hyphen; Box *box; const Style *st; int a, n; float x, y, w, h; } Frag;   /* a, n: into the block's text; y: top */
typedef struct Line { float y, h, base; int f0, nf; float x0, x1; } Line;
typedef struct Item { u8 k; Box *b; int at, n; } Item;         /* what an inline context consists of, in order; at: place in its text */
struct Box {
    Box *parent, *first, *last, *next;
    Node *node; Style *st;
    u8 type, pseudo, inl_ctx, atomic, bfc, anon, marker, is_root, pct_h, has_intr, laid, bidi, busy;
    short span_c, span_r; int col, row;
    float x, y, w, h;                              /* the border box, relative to the parent's border box (fixed: to the viewport) */
    float m[4], b[4], p[4];                        /* margins, border widths, paddings in px */
    float iminw, imaxw;                            /* content sizes: narrowest and without wrapping (border box) */
    float fw, fh;                                  /* a size the parent decided (border box), or NAN */
    float cw_in, ch_in, fw_in, fh_in;              /* what the last layout was for */
    float base;                                    /* the first baseline from the top, or NAN */
    float mtp, mtn, mbp, mbn;                      /* collapsed margins: positive and negative part, top and bottom */
    float ox0, oy0, ox1, oy1;                      /* what it and its children paint, relative to its own corner */
    float cont_w, cont_h;                          /* the size of its content (for scrolling), from the padding edge */
    float vs, capt, capb;                          /* cells: how far the content was moved down; tables: height of the captions */
    Item *items; int nitems; u16 *txt; u8 *lev; int ntxt;     /* inline context: its text and bidi levels */
    Frag *fr; int nfr; Line *ln; int nln; int ord;
    Box *oof_first, *oof_next;                     /* absolutely positioned boxes whose containing block this is */
    float sx, sy;                                  /* static position (relative to the parent) */
    int item_no;
};
typedef struct SelPt { int blk, at; } SelPt;            /* a place in a block's text (blk: index into p->blocks, -1 none) */
void layout_page(Page *p);
void box_abs_pos(Box *b, float *x, float *y);           /* in the document */
void box_shift(const Box *b, float *x, float *y);
Box *box_ref(const Box *b);
int  box_scrolls(const Box *b);
int  text_w(Page *p, const Style *st, const u16 *s, int n);
void style_font(const Style *st, web_font *f);
void font_metrics(Page *p, const Style *st, int *asc, int *desc);
void field_layout(Page *p, Box *b);
const char *field_text(Node *n, int *placeholder);
int  is_text_field(Node *n);
int  input_kind(Node *n);
enum { IN_TEXT, IN_PASSWORD, IN_CHECK, IN_RADIO, IN_SUBMIT, IN_RESET, IN_BUTTON, IN_HIDDEN, IN_FILE, IN_IMAGE, IN_RANGE, IN_COLOR, IN_DATE };

/* ---- painting (paint.c) -------------------------------------------------------------------------- */
typedef struct Hit { Box *box; Node *node; int blk, at, on_text; float lx, ly; } Hit;      /* lx, ly: from the box's corner */
void paint_page(Page *p, web_canvas *cv, int x, int y);
void hit_test(Page *p, float x, float y, Hit *h);       /* viewport coordinates */

/* ---- the page (page.c) ----------------------------------------------------------------------------- */
typedef struct Fetch { struct Fetch *next; int id, kind; Node *node; Image *img; Sheet *parent; u64 js; char *url, *data, *type; int len, local, cors, media_no; } Fetch;     /* local: 1 the answer is in data, 2 it failed at once */
typedef struct Timer { struct Timer *next; int id; double at, every; u64 fn, args; int raf, nest; } Timer;
typedef struct ScriptQ { struct ScriptQ *next; Node *node; char *src, *url; int len, ready, failed, how, module; } ScriptQ;      /* how: 0 the parser waits, 1 defer, 2 async */
typedef struct Match { int blk, a, n; } Match;
struct web_page {
    Mem mem;
    web_host host;
    Names names;
    char *url, *base, *title, *referrer;
    int vw, vh; double zoom;                    /* viewport in device pixels; CSS px * zoom = device px */
    int scripts_on, dead, quirks, nofile;
    Node *doc, *all; u32 mark; int nnodes;
    Parser *parser; int parsing, complete, load_fired, dcl_fired; char *pending; int npending;
    Sheet *sheets, *ua; int sheet_order, dirty_rules; struct RuleIndex *index;
    int need_style, need_layout, need_paint, in_layout; double css_wait0;
    Arena sa;                                   /* computed values that are too big for Style */
    Arena la;                                   /* boxes of the last layout */
    Box *root; float doc_w, doc_h; Box **blocks; int nblocks, capblocks;      /* blocks: every inline context, in document order */
    int sx, sy;                                 /* scrolling */
    Image *images;
    Fetch *fetches; int next_fetch, nloading;
    Timer *timers; int next_timer;
    ScriptQ *scripts; int writing, base_seen;
    struct JSRT *js;
    Node *hover, *active, *focus, *down_node; int win_focus;
    SelPt sel0, sel1; int selecting; int sel_field;
    char *hover_link; Node *cur_script;
    int cursor;
    char *find; Match *matches; int nmatch, capmatch, cur_match;
    struct TextW *tw; int ntw, captw; struct FontC *fonts;
    s64 budget;                                 /* layout work left */
    double caret_t0; int caret_on;
    double cpu_used, cpu_t0; int js_stopped;
    struct Storage *storage[2];
    u32 *order_ids; int listeners_n; int has_hover_rules, has_active_rules, has_focus_rules;
    Node **pins; int npins, cappins;
    int anim; char *frag; int frag_wait;
    int sheet_wait; int user_act; int in_script, ticks_nest, lay_gen; double busy_until, anim_at, nav_at; char *nav_refresh;
};
static inline float zpx(Page *p, float v) { return v * (float)p->zoom; }
void page_dirty(Page *p, int style);            /* the document changed: 1 styles, 0 layout only */
void page_repaint(Page *p);
void page_update(Page *p);                      /* styles and layout up to date */
void page_log(Page *p, const char *f, ...) __attribute__((format(printf, 2, 3)));
Fetch *page_fetch(Page *p, int kind, const char *url, const char *method, const char *headers, const void *body, int len, int cred);
void page_img_attr(Page *p, Node *n);           /* src/srcset changed */
void page_node_added(Page *p, Node *n);         /* a subtree came into the document: scripts, images, styles */
void page_node_removed(Page *p, Node *n);
void page_follow(Page *p, Node *a, int flags);
int  page_submit(Page *p, Node *form, Node *submitter, int ask);
void page_reset_form(Page *p, Node *form);
void page_set_focus(Page *p, Node *n);
void page_scroll(Page *p, int x, int y);
void page_scroll_node(Page *p, Node *n, int block);
void page_stylesheet_text(Page *p, Node *style);
void page_navigate(Page *p, const char *url, int flags);
char *page_resolve(Page *p, const char *rel);   /* wa'd; NULL if it is no address */
Node *form_of(Node *n);
const char *field_value(Node *n);
void field_set(Page *p, Node *n, const char *v);
Node *select_option(Node *sel, int idx);
int  select_index(Node *sel);
int  is_disabled(Node *n);
char *collapse_ws(Mem *m, const char *s);
int  field_lines(Page *p, Node *n, const Style *st, float w, int **o);
float field_x(Page *p, Node *n, const Style *st, int a, int b);
int  field_at(Page *p, Box *b, float lx, float ly);
void page_scan(Page *p, Node *root);
void page_click(Page *p, Node *n, double x, double y, int mods);
void page_title_changed(Page *p);
void page_form_data(Page *p, Node *form, Node *by, int mode, const char *bound, void (*fn)(void *, const char *, const char *), void *ctx, Buf *b);
void page_edit(Page *p, Node *n, const char *ins, int len);
void page_check(Page *p, Node *n, int on);
void page_choose(Page *p, Node *sel, int idx);
void page_pin(Page *p, Node *n);
void page_unpin(Page *p, int to);

/* ---- scripts (jsdom.c) ------------------------------------------------------------------------------- */
void js_page_init(Page *p);
void js_page_free(Page *p);
void js_run_script(Page *p, const char *src, int n, const char *url, Node *script);
int  js_event(Page *p, Node *target, const char *type, int bubbles, int cancelable, double x, double y, int button, int mods, const char *key);  /* 1: go on, 0: preventDefault */
void js_window_event(Page *p, const char *type);
void js_timers(Page *p);
void js_xhr_done(Page *p, Fetch *f, const web_response *r);
int  js_wants(Page *p, const char *type);       /* somebody listens to events of this type */
void js_document_write(Page *p, const char *s, int n);
void js_attr_changed(Page *p, Node *n, int name);
char *js_eval_text(Page *p, const char *src);
void js_microtasks(Page *p);
void js_node_gone(Page *p, Node *n);
int  js_has_listener(Page *p, Node *n, const char *type);
#endif
