/* nls.h - shared by the files of win32/nls/user, src/user/k32x.c and src/user/ucrt.c */
#ifndef PORTALS_NLS_H
#define PORTALS_NLS_H
#include "../../../src/user/user.h"
typedef int BOOL;
typedef u32 DWORD;
#define strtoul(s, e, b) ((u32)strtoull(s, e, b))
static inline BOOL nls_fail(DWORD e) { TEB_LAST_ERROR(teb()) = e; return 0; }

/* chars.c: Unicode character data */
wchar nls_upper(wchar c), nls_lower(wchar c);
void  nls_ctype(wchar c, u16 t[3]);                                  /* C1_*, C2_*, C3_* */
int   nls_normalize(int form, const wchar *s, int n, wchar *o, int max);     /* form 1 C, 2 D, 5 KC, 6 KD; -> length, or -1: does not fit */
int   nls_compose(wchar a, wchar b);                                 /* the letter of a + mark b, 0: none */
int   nls_ccc(wchar c);

/* locale.c */
typedef struct { int i, neutral, inv, user; } nls_loc;                /* index into the table; "de"; ""; the user's own (its changed formats count) */
int   nls_find(const wchar *name, nls_loc *l);                        /* 1 found */
int   nls_lcid(u32 lcid, nls_loc *l);
const char *nls_lang(const nls_loc *l);                               /* "de" */
u32   nls_codepage(const nls_loc *l);                                 /* its ANSI code page */

/* collate.c */
int   nls_compare(const nls_loc *l, u32 flags, const wchar *a, int na, const wchar *b, int nb);         /* 1, 2, 3 */
int   nls_sortkey(const nls_loc *l, u32 flags, const wchar *s, int n, u8 *o, int max);                 /* -> bytes, 0: does not fit */

/* codepage.c */
int   nls_cp_known(u32 cp);
int   nls_cp_max(u32 cp);                                             /* bytes of a character */
const char *nls_cp_name(u32 cp);
int   nls_cp_lead(u32 cp, u8 b);
int   nls_cp_in(u32 cp, const u8 *s, int left, u32 *c);               /* one character: bytes used; *c = 0xFFFFFFFF: not valid */
int   nls_cp_out(u32 cp, wchar c, u8 o[2]);                           /* bytes, 0: not in the code page */
#endif
