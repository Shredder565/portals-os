/*
 * pgl_util.c - small helpers without C library dependencies beyond malloc:
 * a printf subset (%d %u %x %s %c %f %g %lld %llu %p %%, width / zero pad /
 * precision), aligned allocation.
 */
#include "pgl.h"
#include <stdarg.h>

static void put(char *buf, size_t n, size_t *o, char c) { if (*o + 1 < n) buf[*o] = c; (*o)++; }

int pgl_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    size_t o = 0;
    for (; *fmt; fmt++) {
        if (*fmt != '%') { put(buf, n, &o, *fmt); continue; }
        fmt++;
        int zero = 0, width = 0, prec = -1, lng = 0, left = 0;
        while (*fmt == '0' || *fmt == '-') { if (*fmt == '0') zero = 1; else left = 1; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') { fmt++; prec = 0; while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0'); }
        while (*fmt == 'l' || *fmt == 'z') { lng++; fmt++; }
        char tmp[80];
        int len = 0;
        const char *s = tmp;
        switch (*fmt) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'p': {
            unsigned long long v;
            int neg = 0, base = (*fmt == 'x' || *fmt == 'X' || *fmt == 'p') ? 16 : 10;
            if (*fmt == 'p') v = (unsigned long long)(uintptr_t)va_arg(ap, void *);
            else if (*fmt == 'd' || *fmt == 'i') {
                long long sv = lng >= 2 ? va_arg(ap, long long) : lng == 1 ? va_arg(ap, long) : va_arg(ap, int);
                if (sv < 0) { neg = 1; v = (unsigned long long)-sv; } else v = (unsigned long long)sv;
            } else v = lng >= 2 ? va_arg(ap, unsigned long long) : lng == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
            char r[32];
            int k = 0;
            do { int d = (int)(v % (unsigned)base); r[k++] = (char)(d < 10 ? '0' + d : (*fmt == 'X' ? 'A' : 'a') + d - 10); v /= (unsigned)base; } while (v);
            if (neg) tmp[len++] = '-';
            while (k) tmp[len++] = r[--k];
            break;
        }
        case 'f': case 'g': case 'e': {
            double v = va_arg(ap, double);
            if (prec < 0) prec = 6;
            if (prec > 9) prec = 9;
            if (v != v) { memcpy(tmp, "nan", 3); len = 3; break; }
            if (v < 0) { tmp[len++] = '-'; v = -v; }
            if (v > 1e18) { memcpy(tmp + len, "inf", 3); len += 3; break; }
            double scale = 1;
            for (int i = 0; i < prec; i++) scale *= 10;
            unsigned long long ip = (unsigned long long)v;
            unsigned long long fp = (unsigned long long)((v - (double)ip) * scale + 0.5);
            if (fp >= (unsigned long long)scale) { ip++; fp -= (unsigned long long)scale; }
            char r[32];
            int k = 0;
            do { r[k++] = (char)('0' + ip % 10); ip /= 10; } while (ip);
            while (k) tmp[len++] = r[--k];
            if (prec) {
                tmp[len++] = '.';
                for (int i = prec - 1; i >= 0; i--) { tmp[len + i] = (char)('0' + fp % 10); fp /= 10; }
                len += prec;
                if (*fmt == 'g') { while (len > 1 && tmp[len - 1] == '0') len--; if (tmp[len - 1] == '.') len--; }
            }
            break;
        }
        case 's': s = va_arg(ap, const char *); if (!s) s = "(null)"; len = (int)strlen(s); if (prec >= 0 && len > prec) len = prec; break;
        case 'c': tmp[0] = (char)va_arg(ap, int); len = 1; break;
        case '%': tmp[0] = '%'; len = 1; break;
        case 0: fmt--; break;
        default: tmp[0] = '%'; tmp[1] = *fmt; len = 2; break;
        }
        if (!left) for (int i = len; i < width; i++) put(buf, n, &o, zero ? '0' : ' ');
        for (int i = 0; i < len; i++) put(buf, n, &o, s[i]);
        if (left) for (int i = len; i < width; i++) put(buf, n, &o, ' ');
    }
    if (n) buf[o < n ? o : n - 1] = 0;
    return (int)o;
}

int pgl_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = pgl_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

void *pgl_aligned_alloc(size_t n)
{
    void *raw = calloc(1, n + 64 + sizeof(void *));
    if (!raw) return NULL;
    uintptr_t a = ((uintptr_t)raw + sizeof(void *) + 63) & ~(uintptr_t)63;
    ((void **)a)[-1] = raw;
    return (void *)a;
}
void pgl_aligned_free(void *p) { if (p) free(((void **)p)[-1]); }
