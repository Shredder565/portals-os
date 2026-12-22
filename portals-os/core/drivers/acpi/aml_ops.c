/*
 * aml_ops.c - type conversions and the data operators of the AML
 * interpreter (Concat, ConcatResTemplate, Mid, Match, ToInteger, ToString,
 * ToHexString/ToDecimalString, implicit conversions).
 */
#include "aml_int.h"

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Implicit conversion to Integer: strings are hexadecimal (ACPICA), buffers little-endian. */
int to_int(aml_obj *o, u64 *v)
{
    if (!o) return -1;
    switch (o->type) {
    case AML_INT: case AML_DDB: *v = o->ival; return 0;
    case AML_STR: {
        const char *s = o->str.ptr;
        u64 x = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        for (int d; (d = hexval(*s)) >= 0; s++) x = (x << 4) | (u64)d;
        *v = x & A.ones;
        return 0;
    }
    case AML_BUF: {
        u64 x = 0;
        u32 n = o->buf.len < (A.int64 ? 8u : 4u) ? o->buf.len : (A.int64 ? 8u : 4u);
        for (u32 i = 0; i < n; i++) x |= (u64)o->buf.ptr[i] << (8 * i);
        *v = x;
        return 0;
    }
    case AML_UNINIT: *v = 0; return 0;                       /* lenient, like Windows */
    }
    return -1;
}

aml_obj *to_buf(aml_obj *o)
{
    if (!o) return NULL;
    switch (o->type) {
    case AML_BUF: obj_ref(o); return o;
    case AML_INT: { u64 v = o->ival; return aml_new_buf(&v, A.int64 ? 8 : 4); }
    case AML_STR: return aml_new_buf(o->str.ptr, o->str.len ? o->str.len + 1 : 0);
    }
    aml_fail("cannot convert a %d to a buffer", o->type);
    return NULL;
}

static int put_dec(char *b, u64 v)
{
    char t[24]; int n = 0, k = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) b[k++] = t[--n];
    return k;
}

/* mode 0: implicit (integers: full-width hex, buffers "AA BB"), 1: ToHexString, 2: ToDecimalString */
aml_obj *to_str(aml_obj *o, int mode)
{
    static const char hx[] = "0123456789ABCDEF";
    if (!o) return NULL;
    switch (o->type) {
    case AML_STR: obj_ref(o); return o;
    case AML_INT: {
        char b[24]; int k = 0;
        if (mode == 2) k = put_dec(b, o->ival);
        else for (int i = (A.int64 ? 15 : 7); i >= 0; i--) b[k++] = hx[(o->ival >> (4 * i)) & 15];
        b[k] = 0;
        return aml_new_str(b);
    }
    case AML_BUF: {
        u32 n = o->buf.len;
        char *b = kmalloc((size_t)n * 5 + 1);
        if (!b) { aml_fail("out of memory"); return NULL; }
        u32 k = 0;
        for (u32 i = 0; i < n; i++) {
            u8 v = o->buf.ptr[i];
            if (i) b[k++] = mode == 0 ? ' ' : ',';
            if (mode == 2) k += (u32)put_dec(b + k, v);
            else { if (mode == 1) { b[k++] = '0'; b[k++] = 'x'; } b[k++] = hx[v >> 4]; b[k++] = hx[v & 15]; }
        }
        b[k] = 0;
        aml_obj *s = aml_new_str(b);
        kfree(b);
        return s;
    }
    }
    aml_fail("cannot convert a %d to a string", o->type);
    return NULL;
}

aml_obj *conv_like(aml_obj *src, int type)
{
    u64 v;
    switch (type) {
    case AML_INT: if (to_int(src, &v)) return NULL; return aml_new_int(v);
    case AML_STR: return to_str(src, 0);
    case AML_BUF: return to_buf(src);
    }
    obj_ref(src);
    return src;
}

/* ToInteger: strings are decimal, or hexadecimal with "0x" */
aml_obj *aml_to_integer(aml_obj *o)
{
    u64 v = 0;
    if (o->type == AML_STR) {
        const char *s = o->str.ptr;
        while (*s == ' ') s++;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; for (int d; (d = hexval(*s)) >= 0; s++) v = (v << 4) | (u64)d; }
        else for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (u64)(*s - '0');
        return aml_new_int(v & A.ones);
    }
    if (to_int(o, &v)) { aml_fail("ToInteger of a %d", o->type); return NULL; }
    return aml_new_int(v);
}

/* ToString(buffer, max): bytes up to a NUL or max */
aml_obj *aml_to_string(aml_obj *o, u64 maxlen)
{
    if (o->type == AML_STR) { obj_ref(o); return o; }
    if (o->type != AML_BUF) { aml_fail("ToString of a %d", o->type); return NULL; }
    u32 n = 0;
    while (n < o->buf.len && (u64)n < maxlen && o->buf.ptr[n]) n++;
    char *b = kmalloc(n + 1);
    if (!b) { aml_fail("out of memory"); return NULL; }
    memcpy(b, o->buf.ptr, n); b[n] = 0;
    aml_obj *s = aml_new_str(b);
    kfree(b);
    return s;
}

static const char *type_text(int t)
{
    static const char *const names[] = { "[Uninitialized Object]", "[Integer]", "[String]", "[Buffer]", "[Package]", "[Field]",
        "[Device Object]", "[Event Object]", "[Control Method]", "[Mutex Object]", "[Operation Region]", "[Power Resource]",
        "[Processor Object]", "[Thermal Zone]", "[Buffer Field]", "[DDB Handle]", "[Debug Object]" };
    return t >= 0 && t <= 16 ? names[t] : "[Reference]";
}

/* Concatenate: the type of the first operand decides */
aml_obj *aml_concat(aml_obj *a, aml_obj *b)
{
    aml_obj *r = NULL;
    if (a->type == AML_INT) {
        u64 y;
        if (to_int(b, &y)) { aml_fail("Concatenate: second operand (%d) is not an integer", b->type); return NULL; }
        u32 w = A.int64 ? 8 : 4;
        r = aml_new_buf(NULL, 2 * w);
        if (r) { memcpy(r->buf.ptr, &a->ival, w); memcpy(r->buf.ptr + w, &y, w); }
        return r;
    }
    if (a->type == AML_BUF) {
        aml_obj *bb = to_buf(b);
        if (!bb) return NULL;
        r = aml_new_buf(NULL, a->buf.len + bb->buf.len);
        if (r) { memcpy(r->buf.ptr, a->buf.ptr, a->buf.len); memcpy(r->buf.ptr + a->buf.len, bb->buf.ptr, bb->buf.len); }
        aml_unref(bb);
        return r;
    }
    /* strings, and (ACPI 6) any other object by its type name */
    aml_obj *sa = a->type == AML_STR ? (obj_ref(a), a) : aml_new_str(type_text(a->type));
    aml_obj *sb = (b->type == AML_STR || b->type == AML_INT || b->type == AML_BUF) ? to_str(b, 0) : aml_new_str(type_text(b->type));
    if (sa && sb) {
        char *t = kmalloc(sa->str.len + sb->str.len + 1);
        if (t) {
            memcpy(t, sa->str.ptr, sa->str.len);
            memcpy(t + sa->str.len, sb->str.ptr, sb->str.len + 1);
            r = aml_new_str(t);
            kfree(t);
        }
    }
    aml_unref(sa); aml_unref(sb);
    return r;
}

/* length of a resource template without its end tag */
static u32 res_body_len(aml_obj *b)
{
    u32 i = 0;
    while (i < b->buf.len) {
        u8 t = b->buf.ptr[i];
        if (t & 0x80) { if (i + 3 > b->buf.len) break; i += 3u + rd16(b->buf.ptr + i + 1); }
        else { if ((t & 0x78) == 0x78) return i; i += 1u + (t & 7); }
    }
    return i > b->buf.len ? b->buf.len : i;
}

aml_obj *aml_concat_res(aml_obj *a, aml_obj *b)
{
    if (a->type != AML_BUF || b->type != AML_BUF) { aml_fail("ConcatenateResTemplate needs buffers"); return NULL; }
    u32 la = res_body_len(a), lb = res_body_len(b);
    aml_obj *r = aml_new_buf(NULL, la + lb + 2);
    if (!r) return NULL;
    memcpy(r->buf.ptr, a->buf.ptr, la);
    memcpy(r->buf.ptr + la, b->buf.ptr, lb);
    r->buf.ptr[la + lb] = 0x79;
    r->buf.ptr[la + lb + 1] = 0;
    return r;
}

aml_obj *aml_mid(aml_obj *src, u64 idx, u64 len)
{
    if (src->type != AML_STR && src->type != AML_BUF) { aml_fail("Mid of a %d", src->type); return NULL; }
    u32 n = src->type == AML_STR ? src->str.len : src->buf.len;
    const u8 *d = src->type == AML_STR ? (const u8 *)src->str.ptr : src->buf.ptr;
    if (idx > n) idx = n;
    if (len > n - idx) len = n - idx;
    if (src->type == AML_BUF) return aml_new_buf(d + idx, (u32)len);
    char *t = kmalloc(len + 1);
    if (!t) { aml_fail("out of memory"); return NULL; }
    memcpy(t, d + idx, len); t[len] = 0;
    aml_obj *r = aml_new_str(t);
    kfree(t);
    return r;
}

/* Match operators: 0 MTR, 1 MEQ, 2 MLE, 3 MLT, 4 MGE, 5 MGT (element OP value) */
int aml_match_one(int op, aml_obj *e, aml_obj *v)
{
    if (op == 0) return 1;
    int cmp;
    if (e->type == AML_INT) {
        u64 y;
        if (to_int(v, &y)) return 0;
        cmp = e->ival < y ? -1 : e->ival > y;
    } else {
        aml_obj *a = to_buf(e), *b = to_buf(v);
        if (!a || !b) { aml_unref(a); aml_unref(b); A.err = 0; return 0; }
        u32 n = a->buf.len < b->buf.len ? a->buf.len : b->buf.len;
        cmp = memcmp(a->buf.ptr, b->buf.ptr, n);
        if (!cmp) cmp = a->buf.len < b->buf.len ? -1 : a->buf.len > b->buf.len;
        aml_unref(a); aml_unref(b);
    }
    switch (op) {
    case 1: return cmp == 0;
    case 2: return cmp <= 0;
    case 3: return cmp < 0;
    case 4: return cmp >= 0;
    case 5: return cmp > 0;
    }
    return 0;
}
