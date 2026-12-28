/*
 * libc.c - tiny string and memory helpers.
 *
 * The core uses these itself, and the msvcrt table hands the very same
 * functions to Windows programs (the core is compiled with the Microsoft x64
 * ABI, so no wrappers are needed).
 */
#ifdef PORTALS_USER_BUILD
#include "user/user.h"
#else
#include "core.h"
#endif

typedef long long v16 __attribute__((vector_size(16), aligned(1), may_alias));
typedef unsigned long long u64_ __attribute__((aligned(1), may_alias));
typedef unsigned int u32_ __attribute__((aligned(1), may_alias));

/* memmove is memcpy: every size is read completely (or in an order that cannot overtake the
 * copy) before it is written, so overlapping blocks are fine in both. */
void *memmove(void *d, const void *s, size_t n)
{
    u8 *dp = d;
    const u8 *sp = s;
    if (n <= 16) {
        if (n >= 8) { u64_ a = *(u64_ *)sp, b = *(u64_ *)(sp + n - 8); *(u64_ *)dp = a; *(u64_ *)(dp + n - 8) = b; }
        else if (n >= 4) { u32_ a = *(u32_ *)sp, b = *(u32_ *)(sp + n - 4); *(u32_ *)dp = a; *(u32_ *)(dp + n - 4) = b; }
        else if (n) { u8 a = sp[0], b = sp[n / 2], c = sp[n - 1]; dp[0] = a; dp[n / 2] = b; dp[n - 1] = c; }
        return d;
    }
    if ((size_t)(dp - sp) >= n) {                      /* dp is before sp, or beyond its end: upwards */
        v16 last = *(v16 *)(sp + n - 16);
        u8 *end = dp + n;
        for (; n >= 64; n -= 64, dp += 64, sp += 64) {
            v16 a = ((v16 *)sp)[0], b = ((v16 *)sp)[1], c = ((v16 *)sp)[2], e = ((v16 *)sp)[3];
            ((v16 *)dp)[0] = a; ((v16 *)dp)[1] = b; ((v16 *)dp)[2] = c; ((v16 *)dp)[3] = e;
        }
        for (; n > 16; n -= 16, dp += 16, sp += 16) *(v16 *)dp = *(v16 *)sp;
        *(v16 *)(end - 16) = last;
    } else {
        v16 first = *(v16 *)sp;
        dp += n; sp += n;
        for (; n >= 64; n -= 64) {
            dp -= 64; sp -= 64;
            v16 a = ((v16 *)sp)[0], b = ((v16 *)sp)[1], c = ((v16 *)sp)[2], e = ((v16 *)sp)[3];
            ((v16 *)dp)[3] = e; ((v16 *)dp)[2] = c; ((v16 *)dp)[1] = b; ((v16 *)dp)[0] = a;
        }
        for (; n > 16; n -= 16) { dp -= 16; sp -= 16; *(v16 *)dp = *(v16 *)sp; }
        *(v16 *)d = first;
    }
    return d;
}

void *memcpy(void *d, const void *s, size_t n) { return memmove(d, s, n); }

void *memset(void *d, int c, size_t n)
{
    u8 *p = d;
    u64 v = (u8)c * 0x0101010101010101ull;
    if (n < 16) {
        if (n >= 8) { *(u64_ *)p = v; *(u64_ *)(p + n - 8) = v; }
        else if (n >= 4) { *(u32_ *)p = (u32)v; *(u32_ *)(p + n - 4) = (u32)v; }
        else if (n) { p[0] = p[n / 2] = p[n - 1] = (u8)c; }
        return d;
    }
    v16 x = { (long long)v, (long long)v };
    u8 *end = p + n;
    for (; n >= 64; n -= 64, p += 64) { ((v16 *)p)[0] = x; ((v16 *)p)[1] = x; ((v16 *)p)[2] = x; ((v16 *)p)[3] = x; }
    for (; n > 16; n -= 16, p += 16) *(v16 *)p = x;
    *(v16 *)(end - 16) = x;
    return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const u8 *x = a, *y = b;
    for (; n >= 8 && *(const u64_ *)x == *(const u64_ *)y; n -= 8) { x += 8; y += 8; }
    for (; n; n--, x++, y++)
        if (*x != *y) return *x < *y ? -1 : 1;
    return 0;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

size_t wcslen(const wchar *s) { size_t n = 0; while (s[n]) n++; return n; }

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (u8)*a - (u8)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (*a != *b) return (u8)*a - (u8)*b;
        if (!*a) return 0;
    }
    return 0;
}

int tolower_(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int stricmp_(const char *a, const char *b)
{
    while (*a && tolower_((u8)*a) == tolower_((u8)*b)) { a++; b++; }
    return tolower_((u8)*a) - tolower_((u8)*b);
}

char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) ; return r; }

char *strncpy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}

char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return NULL;
    }
}

char *strrchr(const char *s, int c)
{
    const char *r = NULL;
    for (;; s++) {
        if (*s == (char)c) r = s;
        if (!*s) return (char *)r;
    }
}

char *strstr(const char *h, const char *n)
{
    size_t ln = strlen(n);
    if (!ln) return (char *)h;
    for (; *h; h++)
        if (*h == *n && strncmp(h, n, ln) == 0) return (char *)h;
    return NULL;
}

unsigned long long strtoull(const char *s, char **end, int base)
{
    unsigned long long v = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (base == 0 && s[0] == '0') base = 8;
    else if (base == 0) base = 10;
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d;
    }
    if (end) *end = (char *)s;
    return v;
}

long strtol(const char *s, char **end, int base)
{
    int neg = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '-') { neg = 1; s++; }
    long v = (long)strtoull(s, end, base);
    return neg ? -v : v;
}

/* In the kernel the two below return what they wrote, never more than outmax: callers put the terminating 0 there, and texts
 * come from programs (a window title of 40 characters used to put a 0 byte behind a buffer on the kernel's stack). In the
 * user library they return what the whole text needs, as MultiByteToWideChar must. */
#ifdef PORTALS_USER_BUILD
#define WRITTEN(o) (o)
#else
#define WRITTEN(o) (out && (o) > outmax ? outmax : (o))
#endif

/* UTF-8 -> UTF-16 (BMP only, surrogate pairs for the rest). Returns units written. */
size_t utf8_to_utf16(const char *s, size_t n, wchar *out, size_t outmax)
{
    size_t i = 0, o = 0;
    while (i < n) {
        u32 c = (u8)s[i++];
        if (c >= 0xC0 && c < 0xE0 && i < n) c = ((c & 0x1F) << 6) | (s[i++] & 0x3F);
        else if (c >= 0xE0 && c < 0xF0 && i + 1 < n) { c = ((c & 0x0F) << 12) | ((s[i] & 0x3F) << 6) | (s[i+1] & 0x3F); i += 2; }
        else if (c >= 0xF0 && i + 2 < n) { c = ((c & 0x07) << 18) | ((s[i] & 0x3F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); i += 3; }
        if (c >= 0x10000) {
            c -= 0x10000;
            if (out && o < outmax) out[o] = (wchar)(0xD800 + (c >> 10));
            o++;
            c = 0xDC00 + (c & 0x3FF);
        }
        if (out && o < outmax) out[o] = (wchar)c;
        o++;
    }
    return WRITTEN(o);
}

/* UTF-16 -> UTF-8. Returns bytes written (or needed when out is NULL). */
size_t utf16_to_utf8(const wchar *s, size_t n, char *out, size_t outmax)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i+1] >= 0xDC00 && s[i+1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i+1] - 0xDC00);
            i++;
        }
        u8 tmp[4]; int k = 0;
        if (c < 0x80) tmp[k++] = (u8)c;
        else if (c < 0x800) { tmp[k++] = 0xC0 | (c >> 6); tmp[k++] = 0x80 | (c & 0x3F); }
        else if (c < 0x10000) { tmp[k++] = 0xE0 | (c >> 12); tmp[k++] = 0x80 | ((c >> 6) & 0x3F); tmp[k++] = 0x80 | (c & 0x3F); }
        else { tmp[k++] = 0xF0 | (c >> 18); tmp[k++] = 0x80 | ((c >> 12) & 0x3F); tmp[k++] = 0x80 | ((c >> 6) & 0x3F); tmp[k++] = 0x80 | (c & 0x3F); }
        for (int j = 0; j < k; j++) { if (out && o < outmax) out[o] = (char)tmp[j]; o++; }
    }
    return WRITTEN(o);
}
