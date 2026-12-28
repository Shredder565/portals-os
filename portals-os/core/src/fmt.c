/*
 * fmt.c - a small printf engine.
 *
 * Used by the core's own kprintf and by the msvcrt printf family that
 * Windows programs import. Supports flags (- + space # 0), width and
 * precision (also '*'), length modifiers (hh h l ll z j t L I I32 I64) and
 * the conversions d i u o x X c s S p n f F e E g G %.
 * Floating point is simple (about 15 correct significant digits), which is
 * enough for console programs.
 */
#ifdef PORTALS_USER_BUILD
#include "user/user.h"
#else
#include "core.h"
#endif

/* msvcrt.dll prints at least 3 exponent digits (1e+020); C99 and ucrt use 2. */
int fmt_exp_digits = 2;

typedef struct { fmt_out_fn out; void *ctx; int count; } sink;

static void put(sink *s, char c) { s->out(s->ctx, c); s->count++; }

static void pad(sink *s, char c, int n) { while (n-- > 0) put(s, c); }

/* Emit a finished field: prefix (sign / 0x), body, with width and flags. */
static void emit(sink *s, const char *prefix, const char *body, int blen,
                 int width, int left, int zero)
{
    int plen = (int)strlen(prefix);
    int fill = width - plen - blen;
    if (!left && !zero) pad(s, ' ', fill);
    for (int i = 0; i < plen; i++) put(s, prefix[i]);
    if (!left && zero) pad(s, '0', fill);
    for (int i = 0; i < blen; i++) put(s, body[i]);
    if (left) pad(s, ' ', fill);
}

/* ---- floating point --------------------------------------------------- */

/* Produce n rounded significant digits of v (v > 0) into d; *e is the
 * decimal exponent of the first digit. Returns the number of digits. */
static int float_digits(double v, int n, char *d, int *e)
{
    int ex = 0;
    while (v >= 1e16) { v /= 1e16; ex += 16; }
    while (v >= 10.0) { v /= 10.0; ex++; }
    while (v < 1e-16) { v *= 1e16; ex -= 16; }
    while (v < 1.0)   { v *= 10.0; ex--; }
    *e = ex;
    if (n < 0) return 0;
    if (n == 0) {                       /* only rounding is left */
        if (v >= 5.0) { d[0] = '1'; *e = ex + 1; return 1; }
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (i < 17) { int k = (int)v; if (k > 9) k = 9; d[i] = (char)('0' + k); v = (v - k) * 10.0; }
        else d[i] = '0';
    }
    if (v >= 5.0) {                     /* round half up, carry to the left */
        int i = n - 1;
        while (i >= 0 && d[i] == '9') d[i--] = '0';
        if (i >= 0) d[i]++;
        else { memmove(d + 1, d, n - 1); d[0] = '1'; *e = ex + 1; }
    }
    return n;
}

/* Digit at position "10^p", using a digit string starting at 10^e. */
static char digit_at(const char *d, int nd, int e, int p)
{
    int i = e - p;
    return (i >= 0 && i < nd) ? d[i] : '0';
}

static int fmt_f(char *b, double v, int prec, int alt)
{
    char d[400]; int e = 0, n = 0, o = 0;
    if (v > 0) { float_digits(v, -1, d, &e); n = float_digits(v, e + 1 + prec, d, &e); }
    if (n == 0) e = 0;
    if (n > 0 && e >= 0) { for (int p = e; p >= 0; p--) b[o++] = digit_at(d, n, e, p); }
    else b[o++] = '0';
    if (prec > 0 || alt) b[o++] = '.';
    for (int k = 1; k <= prec; k++) b[o++] = n ? digit_at(d, n, e, -k) : '0';
    return o;
}

static int fmt_e(char *b, double v, int prec, int alt, int upper)
{
    char d[80]; int e = 0, o = 0;
    if (v > 0) float_digits(v, prec + 1, d, &e);
    else { for (int i = 0; i <= prec; i++) d[i] = '0'; e = 0; }
    b[o++] = d[0];
    if (prec > 0 || alt) b[o++] = '.';
    for (int i = 1; i <= prec; i++) b[o++] = d[i];
    b[o++] = upper ? 'E' : 'e';
    b[o++] = e < 0 ? '-' : '+';
    if (e < 0) e = -e;
    if (e >= 100 || fmt_exp_digits >= 3) b[o++] = (char)('0' + e / 100);
    b[o++] = (char)('0' + (e / 10) % 10);
    b[o++] = (char)('0' + e % 10);
    return o;
}

static int strip_zeros(char *b, int o)
{
    char *dot = NULL;
    for (int i = 0; i < o; i++) if (b[i] == '.') dot = b + i;
    if (!dot) return o;
    int epos = o;
    for (int i = 0; i < o; i++) if (b[i] == 'e' || b[i] == 'E') epos = i;
    int end = epos;
    while (end > 0 && b[end - 1] == '0') end--;
    if (b[end - 1] == '.') end--;
    memmove(b + end, b + epos, o - epos);
    return end + (o - epos);
}

static int fmt_double(char *b, double v, int prec, char conv, int alt)
{
    int upper = (conv == 'F' || conv == 'E' || conv == 'G');
    if (v != v) { memcpy(b, upper ? "NAN" : "nan", 3); return 3; }
    if (v > 1.7976931348623157e308) { memcpy(b, upper ? "INF" : "inf", 3); return 3; }
    if (prec < 0) prec = 6;
    if (prec > 60) prec = 60;
    if (conv == 'f' || conv == 'F') return fmt_f(b, v, prec, alt);
    if (conv == 'e' || conv == 'E') return fmt_e(b, v, prec, alt, upper);
    /* %g: pick %e or %f by the exponent, then drop trailing zeros */
    int P = prec ? prec : 1, x = 0, o;
    char d[80];
    if (v > 0) float_digits(v, P, d, &x);
    if (x < -4 || x >= P) o = fmt_e(b, v, P - 1, alt, upper);
    else o = fmt_f(b, v, P - 1 - x, alt);
    return alt ? o : strip_zeros(b, o);
}

/* ---- main loop -------------------------------------------------------- */

int fmt_vformat(fmt_out_fn out, void *ctx, const char *f, va_list ap)
{
    sink s = { out, ctx, 0 };
    char buf[480];                      /* one field (on the stack: programs print from many threads) */
    for (; *f; f++) {
        if (*f != '%') { put(&s, *f); continue; }
        f++;
        int left = 0, plus = 0, space = 0, alt = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; f++) {
            if (*f == '-') left = 1; else if (*f == '+') plus = 1;
            else if (*f == ' ') space = 1; else if (*f == '#') alt = 1;
            else if (*f == '0') zero = 1; else break;
        }
        if (*f == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } f++; }
        else while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            f++; prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); f++; }
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        /* length: 0 int, 1 long (32-bit on Windows), 2 64-bit, -1 short, -2 char */
        for (;; f++) {
            if (*f == 'h') lng = (lng == -1) ? -2 : -1;
            else if (*f == 'l') lng = (lng == 1) ? 2 : 1;
            else if (*f == 'j' || *f == 'q') lng = 2;
            else if (*f == 'z' || *f == 't') lng = sizeof(size_t) == 8 ? 2 : 0;
            else if (*f == 'L') lng = 3;
            else if (*f == 'I') {
                if (f[1] == '6' && f[2] == '4') { lng = 2; f += 2; }
                else if (f[1] == '3' && f[2] == '2') { lng = 0; f += 2; }
                else lng = sizeof(size_t) == 8 ? 2 : 0;
            } else break;
        }
        if (left) zero = 0;
        char c = *f;
        if (!c) break;
        switch (c) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
            u64 v; int neg = 0;
            if (c == 'p') { v = (u64)(size_t)va_arg(ap, void *); prec = 2 * (int)sizeof(void *); lng = 2; }
            else if (c == 'd' || c == 'i') {
                long long sv = lng >= 2 ? va_arg(ap, long long) : (long long)va_arg(ap, int);
                if (lng == -1) sv = (short)sv; else if (lng == -2) sv = (signed char)sv;
                if (sv < 0) { neg = 1; v = (u64)(-sv); } else v = (u64)sv;
            } else {
                v = lng >= 2 ? va_arg(ap, u64) : (u64)va_arg(ap, unsigned);
                if (lng == -1) v = (u16)v; else if (lng == -2) v = (u8)v;
            }
            int base = (c == 'x' || c == 'X' || c == 'p') ? 16 : (c == 'o' ? 8 : 10);
            const char *dig = (c == 'X' || c == 'p') ? "0123456789ABCDEF" : "0123456789abcdef";
            char tmp[32]; int n = 0;
            while (v) { tmp[n++] = dig[v % base]; v /= base; }
            if (prec < 0) prec = 1; else zero = 0;
            int bl = 0;
            while (n < prec) tmp[n++] = '0';
            if (c == 'o' && alt && (n == 0 || tmp[n - 1] != '0')) tmp[n++] = '0';
            for (int i = n - 1; i >= 0; i--) buf[bl++] = tmp[i];
            const char *pre = "";
            if (neg) pre = "-"; else if (plus && (c == 'd' || c == 'i')) pre = "+";
            else if (space && (c == 'd' || c == 'i')) pre = " ";
            if (alt && bl && (c == 'x' || c == 'X')) pre = (c == 'x') ? "0x" : "0X";
            emit(&s, pre, buf, bl, width, left, zero);
            break;
        }
        case 'c': case 'C': {
            int wide = (c == 'C') ? (lng != -1) : (lng == 1);
            int v = va_arg(ap, int);
            if (wide && (v & 0xFFFF) >= 0x80) {          /* %lc / %C: a UTF-16 unit, printed as UTF-8 */
                wchar w = (wchar)v;
                int bl = (int)utf16_to_utf8(&w, 1, buf, 8);
                emit(&s, "", buf, bl, width, left, 0);
            } else { char ch = (char)v; emit(&s, "", &ch, 1, width, left, 0); }
            break;
        }
        case 's': case 'S': {
            int wide = (c == 'S') ? (lng != -1) : (lng == 1);
            if (wide) {
                const wchar *ws = va_arg(ap, const wchar *);
                if (!ws) { emit(&s, "", "(null)", 6, width, left, 0); break; }
                size_t wl = 0; while (ws[wl] && (prec < 0 || (int)wl < prec)) wl++;
                int bl = (int)utf16_to_utf8(ws, wl, buf, sizeof buf);
                if (bl > (int)sizeof buf) bl = sizeof buf;
                emit(&s, "", buf, bl, width, left, 0);
            } else {
                const char *str = va_arg(ap, const char *);
                if (!str) str = "(null)";
                int bl = 0; while (str[bl] && (prec < 0 || bl < prec)) bl++;
                emit(&s, "", str, bl, width, left, 0);
            }
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
            double v = va_arg(ap, double);   /* msvcrt: long double == double */
            int neg = (v < 0) || (v == 0 && (1.0 / v) < 0);
            if (neg) v = -v;
            int bl = fmt_double(buf, v, prec, c, alt);
            const char *pre = neg ? "-" : plus ? "+" : space ? " " : "";
            if (v != v || v > 1.7976931348623157e308) zero = 0;
            emit(&s, pre, buf, bl, width, left, zero);
            break;
        }
        case 'n': {
            int *p = va_arg(ap, int *);
            if (p) *p = s.count;
            break;
        }
        case '%': put(&s, '%'); break;
        default:  put(&s, '%'); put(&s, c); break;
        }
    }
    return s.count;
}

typedef struct { char *buf; size_t size, pos; } strsink;

static void str_out(void *ctx, char c)
{
    strsink *ss = ctx;
    if (ss->pos + 1 < ss->size) ss->buf[ss->pos] = c;
    ss->pos++;
}

int fmt_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    strsink ss = { buf, size, 0 };
    int n = fmt_vformat(str_out, &ss, fmt, ap);
    if (size) buf[ss.pos < size ? ss.pos : size - 1] = 0;
    return n;
}

int fmt_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    int n = fmt_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}
