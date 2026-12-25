/* css.h - keywords, properties and selectors, shared by css.c and style.c */
#ifndef PORTALS_WCSS_H
#define PORTALS_WCSS_H
#include "wint.h"
enum { K_NONE = 0,
#define K(n) K_##n,
#define K2(n, s) K_##n,
#include "csskw.h"
#undef K
#undef K2
       K_COUNT };
enum { P_NONE = 0,
#define P(i, n, inh, a, b) P_##i,
#include "props.h"
#undef P
       P_CUSTOM, P_COUNT };
enum { S_TAG, S_ANY, S_ID, S_CLASS, S_ATTR, S_NOT, S_IS, S_WHERE, S_HAS, S_ROOT, S_FIRST, S_LAST, S_ONLY, S_EMPTY, S_NTH, S_NTHLAST, S_NTHTYPE, S_NTHLASTTYPE, S_FIRSTTYPE, S_LASTTYPE, S_ONLYTYPE,
       S_LINK, S_NEVER, S_ALWAYS, S_HOVER, S_ACTIVE, S_FOCUS, S_FOCUSWITHIN, S_CHECKED, S_DISABLED, S_ENABLED, S_TARGET, S_PLACEHOLDER, S_LANG, S_SCOPE, S_REQUIRED, S_OPTIONAL, S_READONLY, S_READWRITE };
typedef struct Simple { u8 k, op, ci; int name; const char *val; int a, b; Sel *sub; } Simple;
typedef struct Comp { struct Comp *left; u8 comb; int n; Simple *s; } Comp;       /* comb: how the compound on the left relates: ' ' '>' '+' '~' */
struct Sel { Sel *next; Comp *right; u8 pseudo, rel; u32 spec; };                   /* pseudo: 1 ::before, 2 ::after, 3 another one; rel: the combinator a :has() argument begins with */
extern const char *const css_kw_names[];
int css_kw(const char *s, int n);
int comp_match(Page *p, Comp *c, Node *n, Node *scope);
int is_link(Node *n);
#endif
