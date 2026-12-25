/* rtf.h - the text of an RTF document, without its formatting (riched.c and the Windows Installer's licence page). Bytes in,
 * UTF-16 out; the input may be anything. put is called with one character at a time; high(byte) turns a \'xx into UTF-16. */
#pragma once
static int rtf_is(const char *k, const char *w) { while (*k && *k == *w) { k++; w++; } return *k == *w; }
static void rtf_plain(const unsigned char *r, unsigned long long n, void (*put)(void *, unsigned short), void *x, unsigned short (*high)(unsigned char))
{
    const unsigned char *const e = r + n; int depth = 0, skip = 0, uc = 1, drop = 0;       /* drop: characters that stand for a \u before them */
#define RTF_PUT(c) do { if (drop) drop--; else if (!skip) put(x, (unsigned short)(c)); } while (0)
    while (r < e) {
        if (*r == '{') { depth++; r++; drop = 0; if (!skip && e - r > 1 && r[0] == '\\' && r[1] == '*') skip = depth; }
        else if (*r == '}') { if (skip == depth) skip = 0; depth--; r++; drop = 0; if (depth <= 0) return; }
        else if (*r == '\r' || *r == '\n' || !*r) r++;
        else if (*r != '\\') { RTF_PUT(high && *r > 127 ? high(*r) : *r); r++; }
        else if (++r < e) {
            if (*r == '\'') { int v = 0, k = 0; for (r++; k < 2 && r < e; k++, r++) { const int c = *r | 32; if (c >= '0' && c <= '9') v = v * 16 + c - '0'; else if (c >= 'a' && c <= 'f') v = v * 16 + c - 'a' + 10; else break; } if (k) RTF_PUT(high && v > 127 ? high((unsigned char)v) : v); }
            else if ((*r | 32) >= 'a' && (*r | 32) <= 'z') {
                char k[24]; int m = 0, num = 0, neg = 0, has = 0;
                for (; r < e && (*r | 32) >= 'a' && (*r | 32) <= 'z'; r++) if (m < 23) k[m++] = (char)*r;
                k[m] = 0;
                if (r < e && *r == '-') { neg = 1; r++; }
                for (; r < e && *r >= '0' && *r <= '9'; r++) { if (num < 10000000) num = num * 10 + (*r - '0'); has = 1; }
                if (neg) num = -num;
                if (r < e && *r == ' ') r++;
                if (!skip && (rtf_is(k, "fonttbl") || rtf_is(k, "colortbl") || rtf_is(k, "stylesheet") || rtf_is(k, "info") || rtf_is(k, "pict") || rtf_is(k, "header") || rtf_is(k, "footer") || rtf_is(k, "object"))) { skip = depth ? depth : 1; continue; }
                if (rtf_is(k, "bin") && num > 0) { if (num > e - r) return; r += num; }
                else if (rtf_is(k, "uc") && has) uc = num < 0 || num > 8 ? 1 : num;
                else if (rtf_is(k, "u") && has) { drop = 0; if (num) RTF_PUT(num); drop = uc; }
                else if (rtf_is(k, "par") || rtf_is(k, "line") || rtf_is(k, "row") || rtf_is(k, "sect")) { drop = 0; RTF_PUT('\r'); RTF_PUT('\n'); }
                else if (rtf_is(k, "tab") || rtf_is(k, "cell")) RTF_PUT('\t');
                else if (rtf_is(k, "bullet")) RTF_PUT(0x2022); else if (rtf_is(k, "emdash")) RTF_PUT(0x2014); else if (rtf_is(k, "endash")) RTF_PUT(0x2013);
                else if (rtf_is(k, "lquote")) RTF_PUT(0x2018); else if (rtf_is(k, "rquote")) RTF_PUT(0x2019); else if (rtf_is(k, "ldblquote")) RTF_PUT(0x201C); else if (rtf_is(k, "rdblquote")) RTF_PUT(0x201D);
            } else { if (*r == '~') RTF_PUT(0xA0); else if (*r == '_') RTF_PUT('-'); else if (*r == '\\' || *r == '{' || *r == '}') RTF_PUT(*r); else if (*r == '\r' || *r == '\n') { RTF_PUT('\r'); RTF_PUT('\n'); } r++; }
        }
    }
#undef RTF_PUT
}
