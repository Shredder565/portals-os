/*
 * linebreak.h - where a line may be broken: the Unicode Line Breaking Algorithm (UAX #14, Unicode 15.1) on the classes of
 * dwtab.h, with the default resolutions (Thai, Lao, Khmer and Myanmar have no dictionary here: they break at spaces only).
 * Checked against LineBreakTest.txt on the build machine: tests/d2d/unit/texttest.cpp.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include "dwtab.h"

static inline unsigned uc_find(const unsigned *t, int n, uint32_t c)
{
    if (c > 0x10FFFF) return t[0] & 255;
    int lo = 0, hi = n;
    while (hi - lo > 1) { const int m = (lo + hi) / 2; if (t[m] >> 8 <= c) lo = m; else hi = m; }
    return t[lo] & 255;
}
static inline unsigned uc_lbclass(uint32_t c) { return uc_find(uc_lb, sizeof uc_lb / sizeof *uc_lb, c); }
static inline unsigned uc_scriptof(uint32_t c) { return uc_find(uc_script, sizeof uc_script / sizeof *uc_script, c); }

template <class... T> static inline bool one_of(unsigned v, T... t) { return ((v == (unsigned)t) || ...); }
enum { BRK_NO, BRK_MAY, BRK_MUST };
/* brk[i], 0 < i <= n: what is allowed between characters i - 1 and i. False without memory. */
static bool line_breaks(const uint32_t *cp, int n, uint8_t *brk)
{
    if (n <= 0) return true;
    uint8_t *mem = (uint8_t *)malloc((size_t)n * 3);
    if (!mem) return false;
    uint8_t *raw = mem, *k = mem + n, *num = mem + 2 * n;       /* the class; as rules LB9 and LB10 see it; inside a number? */
    for (int i = 0; i < n; i++) {
        unsigned c = uc_lbclass(cp[i]); raw[i] = (uint8_t)c;
        if (c == LB_CM || c == LB_ZWJ) c = i && !one_of(k[i - 1], LB_BK, LB_CR, LB_LF, LB_NL, LB_SP, LB_ZW) ? k[i - 1] : (unsigned)LB_AL;
        k[i] = (uint8_t)c;
    }
    for (int i = 0, st = 0; i < n; i++) {                       /* LB25: 0 outside, 1 digits (and . , /) seen, 2 closed */
        if (i && (raw[i] == LB_CM || raw[i] == LB_ZWJ)) { num[i] = (uint8_t)st; continue; }
        const unsigned c = k[i];
        st = c == LB_NU ? 1 : st == 1 && (c == LB_SY || c == LB_IS) ? 1 : st == 1 && one_of(c, LB_CL, LB_CP, LB_CPW) ? 2 : 0;
        num[i] = (uint8_t)st;
    }
    int ri = 0;                                                 /* regional indicators before i */
    #define ALX(c) ((c) == LB_AL || (c) == LB_HL || (c) == LB_DC)
    #define PIC(c) ((c) == LB_ID || (c) == LB_IDX)
    #define AKX(c) one_of(c, LB_AK, LB_DC, LB_AS)
    for (int i = 1; i < n; i++) {
        const unsigned a = k[i - 1], b = raw[i], r = raw[i - 1];
        if (r == LB_RI) ri++; else if (!(r == LB_CM || r == LB_ZWJ)) ri = 0;
        int q = -1;
        if (r == LB_BK || r == LB_LF || r == LB_NL || (r == LB_CR && b != LB_LF)) q = BRK_MUST;                                  /* LB4, LB5 */
        else if (one_of(b, LB_BK, LB_CR, LB_LF, LB_NL, LB_SP, LB_ZW)) q = BRK_NO;                                                       /* LB6, LB7 */
        int j = i - 1; while (j > 0 && raw[j] == LB_SP) j--;                                                                        /* before the spaces */
        const unsigned s = raw[j] == LB_SP ? (unsigned)LB_SP : k[j]; const bool sp = r == LB_SP;
        if (q < 0) q = raw[j] == LB_ZW ? BRK_MAY                                                                                     /* LB8 */
            : r == LB_ZWJ ? BRK_NO                                                                                                  /* LB8a */
            : (b == LB_CM || b == LB_ZWJ) && r != LB_SP && r != LB_ZW ? BRK_NO : -1;                                                  /* LB9 */
        const unsigned c = k[i];
        if (q < 0 && (c == LB_WJ || a == LB_WJ || (!sp && a == LB_GL))) q = BRK_NO;                                                 /* LB11, LB12 */
        if (q < 0 && c == LB_GL && !sp && !one_of(a, LB_BA, LB_BAH, LB_HY)) q = BRK_NO;                                              /* LB12a */
        if (q < 0 && one_of(c, LB_CL, LB_CP, LB_CPW, LB_EX, LB_IS, LB_SY)) q = BRK_NO;                                              /* LB13 */
        if (q < 0 && (s == LB_OP || s == LB_OPW)) q = BRK_NO;                                                                       /* LB14 */
        if (q < 0 && s == LB_QUI) {                                                                                                 /* LB15a */
            int p = j; while (p > 0 && (raw[p] == LB_CM || raw[p] == LB_ZWJ)) p--;
            if (!p || one_of(k[p - 1], LB_BK, LB_CR, LB_LF, LB_NL, LB_OP, LB_OPW, LB_QU, LB_QUI, LB_QUF, LB_GL, LB_ZW) || raw[p - 1] == LB_SP) q = BRK_NO;
        }
        if (q < 0 && c == LB_QUF) {                                                                                                 /* LB15b */
            int p = i + 1; while (p < n && (raw[p] == LB_CM || raw[p] == LB_ZWJ)) p++;
            if (p >= n || one_of(raw[p], LB_SP, LB_GL, LB_WJ, LB_CL, LB_QU, LB_QUI, LB_QUF, LB_CP, LB_CPW, LB_EX, LB_IS, LB_SY, LB_BK, LB_CR, LB_LF, LB_NL, LB_ZW)) q = BRK_NO;
        }
        if (q < 0 && one_of(s, LB_CL, LB_CP, LB_CPW) && c == LB_NS) q = BRK_NO;                                                       /* LB16 */
        if (q < 0 && s == LB_B2 && c == LB_B2) q = BRK_NO;                                                                         /* LB17 */
        if (q < 0 && sp) q = BRK_MAY;                                                                                               /* LB18 */
        if (q < 0 && (one_of(a, LB_QU, LB_QUI, LB_QUF) || one_of(c, LB_QU, LB_QUI, LB_QUF))) q = BRK_NO;                                 /* LB19 */
        if (q < 0 && (a == LB_CB || c == LB_CB)) q = BRK_MAY;                                                                       /* LB20 */
        if (q < 0 && (one_of(c, LB_BA, LB_BAH, LB_HY, LB_NS) || a == LB_BB)) q = BRK_NO;                                              /* LB21 */
        if (q < 0 && one_of(a, LB_HY, LB_BA, LB_BAH)) { int p = i - 1; while (p > 0 && (raw[p] == LB_CM || raw[p] == LB_ZWJ)) p--; if (p && k[p - 1] == LB_HL) q = BRK_NO; }      /* LB21a */
        if (q < 0 && a == LB_SY && c == LB_HL) q = BRK_NO;                                                                         /* LB21b */
        if (q < 0 && c == LB_IN) q = BRK_NO;                                                                                       /* LB22 */
        if (q < 0 && ((ALX(a) && c == LB_NU) || (a == LB_NU && ALX(c)))) q = BRK_NO;                                              /* LB23 */
        if (q < 0 && ((a == LB_PR && (PIC(c) || c == LB_EB || c == LB_EM)) || ((PIC(a) || a == LB_EB || a == LB_EM) && c == LB_PO))) q = BRK_NO;     /* LB23a */
        if (q < 0 && (((a == LB_PR || a == LB_PO) && ALX(c)) || (ALX(a) && (c == LB_PR || c == LB_PO)))) q = BRK_NO;                 /* LB24 */
        if (q < 0) {                                                                                                                /* LB25 */
            const int st = num[i - 1]; int p = i + 1;
            while (p < n && (raw[p] == LB_CM || raw[p] == LB_ZWJ)) p++;
            const unsigned nx = p < n ? k[p] : 255u; int p2 = p + 1; while (p2 < n && (raw[p2] == LB_CM || raw[p2] == LB_ZWJ)) p2++;
            const unsigned nx2 = p2 < n ? k[p2] : 255u;
            if (c == LB_NU && (st == 1 || one_of(a, LB_PR, LB_PO, LB_HY, LB_IS))) q = BRK_NO;
            else if ((c == LB_PR || c == LB_PO) && st) q = BRK_NO;
            else if ((a == LB_PR || a == LB_PO) && (c == LB_OP || c == LB_OPW || c == LB_HY) && (nx == LB_NU || (nx == LB_IS && nx2 == LB_NU))) q = BRK_NO;
        }
        if (q < 0 && ((a == LB_JL && one_of(c, LB_JL, LB_JV, LB_H2, LB_H3)) || (one_of(a, LB_JV, LB_H2) && one_of(c, LB_JV, LB_JT)) || (one_of(a, LB_JT, LB_H3) && c == LB_JT))) q = BRK_NO;     /* LB26 */
        if (q < 0 && ((one_of(a, LB_JL, LB_JV, LB_JT, LB_H2, LB_H3) && c == LB_PO) || (a == LB_PR && one_of(c, LB_JL, LB_JV, LB_JT, LB_H2, LB_H3)))) q = BRK_NO;                          /* LB27 */
        if (q < 0 && ALX(a) && ALX(c)) q = BRK_NO;                                                                                  /* LB28 */
        if (q < 0) {                                                                                                                /* LB28a */
            int p = i - 1; while (p > 0 && (raw[p] == LB_CM || raw[p] == LB_ZWJ)) p--;
            int f = i + 1; while (f < n && (raw[f] == LB_CM || raw[f] == LB_ZWJ)) f++;
            if ((a == LB_AP && AKX(c)) || (AKX(a) && (c == LB_VF || c == LB_VI)) || (a == LB_VI && p && AKX(k[p - 1]) && (c == LB_AK || c == LB_DC)) || (AKX(a) && AKX(c) && f < n && k[f] == LB_VF)) q = BRK_NO;
        }
        if (q < 0 && a == LB_IS && ALX(c)) q = BRK_NO;                                                                             /* LB29 */
        if (q < 0 && (((ALX(a) || a == LB_NU) && c == LB_OP) || (a == LB_CP && (ALX(c) || c == LB_NU)))) q = BRK_NO;                /* LB30 */
        if (q < 0 && a == LB_RI && c == LB_RI && ri % 2) q = BRK_NO;                                                               /* LB30a */
        if (q < 0 && (a == LB_EB || a == LB_IDX) && c == LB_EM) q = BRK_NO;                                                       /* LB30b */
        brk[i] = (uint8_t)(q < 0 ? BRK_MAY : q);                                                                                    /* LB31 */
    }
    brk[n] = BRK_MUST;
    free(mem);
    return true;
    #undef ALX
    #undef PIC
    #undef AKX
}
