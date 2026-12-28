/*
 * oleaut32.c - OLE Automation basics (oleaut32.dll) inside portals.dll:
 *
 *   BSTR: SysAllocString(Len/ByteLen), SysReAllocString(Len), SysFreeString,
 *     SysStringLen, SysStringByteLen (length prefix, NUL-terminated, like
 *     Windows).
 *   VARIANT: VariantInit, VariantClear, VariantCopy(Ind), VariantChangeType(Ex)
 *     between the integer types, R4/R8, CY, DATE, BOOL, BSTR, ERROR, EMPTY/NULL
 *     (banker's rounding, overflow and type-mismatch errors like Windows),
 *     VarBstrCat/VarBstrCmp, the date helpers (SystemTimeToVariantTime,
 *     VariantTimeToSystemTime) and a few Var*From* conversions.
 *   SAFEARRAY: create (also vectors), descriptor/data allocation, bounds,
 *     element size and type, lock/access, Get/PutElement (deep copies of BSTR,
 *     VARIANT and interface elements), PtrOfIndex, Copy, Redim, Destroy.
 *   Type libraries are not loaded yet (LoadTypeLib returns
 *   TYPE_E_CANTLOADLIBRARY); error info objects come from ole32.
 * Programs that import oleaut32 by ordinal are served by the ordinal table
 * at the end (builtin_ordinal_name, used by the loader).
 */
#define BUILTIN_ORDINALS_IMPL 1
#include "com.h"

typedef u16 VARTYPE;
typedef wchar *BSTR;
typedef struct { VARTYPE vt; u16 r1, r2, r3; union { s8 c; u8 b; s16 i; u16 ui; int l; u32 ul; s64 ll; u64 ull; float f; double d;
                 BSTR s; IUnknown *unk; void *p; s16 bl; int scode; uptr two[2]; } v; PAD64(e1) PAD64(e2) } VARIANT;              /* two: a pointer (and what goes with it: the IRecordInfo) */
enum { VT_EMPTY, VT_NULL, VT_I2, VT_I4, VT_R4, VT_R8, VT_CY, VT_DATE, VT_BSTR, VT_DISPATCH, VT_ERROR, VT_BOOL, VT_VARIANT,
       VT_UNKNOWN, VT_DECIMAL, VT_I1 = 16, VT_UI1, VT_UI2, VT_UI4, VT_I8, VT_UI8, VT_INT, VT_UINT, VT_VOID, VT_HRESULT,
       VT_LPSTR = 30, VT_LPWSTR, VT_RECORD = 36, VT_ARRAY = 0x2000, VT_BYREF = 0x4000 };
#define DISP_E_TYPEMISMATCH ((HRESULT)0x80020005)
#define DISP_E_BADVARTYPE ((HRESULT)0x80020008)
#define DISP_E_OVERFLOW ((HRESULT)0x8002000A)
#define DISP_E_BADINDEX ((HRESULT)0x8002000B)
#define DISP_E_ARRAYISLOCKED ((HRESULT)0x8002000D)
#define TYPE_E_CANTLOADLIBRARY ((HRESULT)0x80029C4A)
#define VARIANT_TRUE ((s16)-1)
#define VARIANT_ALPHABOOL 2
#define VARIANT_NOVALUEPROP 1

/* ==== BSTR ======================================================================= */
BSTR WINAPI SysAllocStringByteLen(const char *s, u32 n)
{
    u8 *p = proc_alloc((size_t)n + 4 + 2 + 2);
    if (!p) return NULL;
    memcpy(p, &n, 4);
    if (s) memcpy(p + 4, s, n); else memset(p + 4, 0, n);
    p[4 + n] = 0; p[5 + n] = 0;
    if (n & 1) p[6 + n] = 0;
    return (BSTR)(p + 4);
}
BSTR WINAPI SysAllocStringLen(const wchar *s, u32 n) { BSTR b = SysAllocStringByteLen((const char *)s, n * 2); return b; }
BSTR WINAPI SysAllocString(const wchar *s) { return s ? SysAllocStringLen(s, (u32)wlen_(s)) : NULL; }
void WINAPI SysFreeString(BSTR b) { if (b) proc_free((u8 *)b - 4); }
u32 WINAPI SysStringByteLen(BSTR b) { u32 n = 0; if (b) memcpy(&n, (u8 *)b - 4, 4); return n; }
u32 WINAPI SysStringLen(BSTR b) { return SysStringByteLen(b) / 2; }
static int WINAPI SysReAllocStringLen(BSTR *pb, const wchar *s, u32 n)
{
    if (!pb) return FALSE;
    BSTR nb = SysAllocStringLen(s, n);
    if (!nb) return FALSE;
    SysFreeString(*pb);
    *pb = nb;
    return TRUE;
}
static int WINAPI SysReAllocString(BSTR *pb, const wchar *s) { return SysReAllocStringLen(pb, s, s ? (u32)wlen_(s) : 0); }
static BSTR bstr_a(const char *a) { wchar w[128]; a2w_(a, w, 128); return SysAllocString(w); }

/* ==== numbers <-> text ================================================================ */
static double round_even(double d)
{
    double f = (double)(s64)d;
    if (d >= 0) { double r = d - f; if (r > 0.5 || (r == 0.5 && ((s64)f & 1))) f += 1; }
    else { double r = f - d; if (r > 0.5 || (r == 0.5 && ((s64)f & 1))) f -= 1; }
    return f;
}
static int parse_double(const wchar *s, double *out)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0, digits = 0;
    if (*s == '-' || *s == '+') { neg = *s == '-'; s++; }
    double v = 0;
    while ((*s >= '0' && *s <= '9') || *s == ',') { if (*s != ',') { v = v * 10 + (*s - '0'); digits++; } s++; }
    if (*s == '.') { s++; double f = 0.1; while (*s >= '0' && *s <= '9') { v += (*s - '0') * f; f /= 10; s++; digits++; } }
    if (!digits) return 0;
    if (*s == 'e' || *s == 'E') {
        s++;
        int en = 0, e = 0;
        if (*s == '-' || *s == '+') { en = *s == '-'; s++; }
        if (*s < '0' || *s > '9') return 0;
        while (*s >= '0' && *s <= '9') { e = e * 10 + (*s - '0'); s++; if (e > 400) return 0; }
        double p = 1;
        while (e--) p *= 10;
        v = en ? v / p : v * p;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s) return 0;
    *out = neg ? -v : v;
    return 1;
}
static BSTR bstr_from_double(double d)
{
    char a[64];
    if (d == (double)(s64)d && d < 1e15 && d > -1e15) fmt_snprintf(a, sizeof a, "%lld", (long long)d);
    else {
        fmt_snprintf(a, sizeof a, "%.15g", d);
        char *e = strchr(a, 'e');
        if (e && e[1] == '+') { memmove(e + 2, e + 2, strlen(e + 2) + 1); e[0] = 'E'; }
        else if (e) e[0] = 'E';
    }
    return bstr_a(a);
}

/* ==== dates (days since 1899-12-30; the fraction is the time of day) =================== */
typedef struct { u16 wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME_;
static s64 days_from_civil(s64 y, int m, int d)
{
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    s64 yoe = y - era * 400;
    s64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    s64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;                       /* days since 1970-01-01 */
}
static void civil_from_days(s64 z, int *y, int *m, int *d)
{
    z += 719468;
    s64 era = (z >= 0 ? z : z - 146096) / 146097;
    s64 doe = z - era * 146097;
    s64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    s64 yy = yoe + era * 400;
    s64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    s64 mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}
#define EPOCH_1899 (-25569)                                      /* 1899-12-30 in days since 1970 */
static int WINAPI SystemTimeToVariantTime(const SYSTEMTIME_ *st, double *out)
{
    if (!st || !out || st->wMonth < 1 || st->wMonth > 12 || st->wDay < 1 || st->wDay > 31) return FALSE;
    s64 days = days_from_civil(st->wYear, st->wMonth, st->wDay) - EPOCH_1899;
    double t = (st->wHour * 3600.0 + st->wMinute * 60.0 + st->wSecond) / 86400.0;
    *out = days >= 0 ? (double)days + t : (double)days - t;
    return TRUE;
}
static int WINAPI VariantTimeToSystemTime(double v, SYSTEMTIME_ *st)
{
    if (!st || v < -657434.0 || v > 2958465.9999) return FALSE;
    double whole = v < 0 ? -(double)(s64)(-v) : (double)(s64)v, frac = v - whole;
    if (frac < 0) frac = -frac;
    s64 days = (s64)whole + EPOCH_1899;
    int secs = (int)(frac * 86400.0 + 0.5);
    if (secs >= 86400) { secs -= 86400; days += v >= 0 ? 1 : -1; }
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    st->wYear = (u16)y; st->wMonth = (u16)m; st->wDay = (u16)d;
    st->wDayOfWeek = (u16)(((days % 7) + 7 + 4) % 7);           /* 1970-01-01 was a Thursday */
    st->wHour = (u16)(secs / 3600); st->wMinute = (u16)(secs / 60 % 60); st->wSecond = (u16)(secs % 60); st->wMilliseconds = 0;
    return TRUE;
}
static BSTR bstr_from_date(double v)
{
    SYSTEMTIME_ st;
    if (!VariantTimeToSystemTime(v, &st)) return NULL;
    char a[64];
    int h12 = st.wHour % 12 ? st.wHour % 12 : 12;
    double frac = v - (double)(s64)v;
    if ((s64)v == 0 && frac != 0) fmt_snprintf(a, sizeof a, "%d:%02d:%02d %s", h12, st.wMinute, st.wSecond, st.wHour < 12 ? "AM" : "PM");
    else if (frac == 0) fmt_snprintf(a, sizeof a, "%d/%d/%d", st.wMonth, st.wDay, st.wYear);
    else fmt_snprintf(a, sizeof a, "%d/%d/%d %d:%02d:%02d %s", st.wMonth, st.wDay, st.wYear, h12, st.wMinute, st.wSecond, st.wHour < 12 ? "AM" : "PM");
    return bstr_a(a);
}

/* ==== VARIANT ============================================================================ */
static void WINAPI VariantInit(VARIANT *v) { if (v) { v->vt = VT_EMPTY; v->r1 = v->r2 = v->r3 = 0; } }
static HRESULT WINAPI SafeArrayDestroy(void *psa);
static HRESULT WINAPI SafeArrayCopy(void *psa, void **out);
HRESULT WINAPI VariantClear(VARIANT *v)
{
    if (!v) return E_INVALIDARG;
    if (!(v->vt & VT_BYREF)) {
        if (v->vt & VT_ARRAY) SafeArrayDestroy(v->v.p);
        else if (v->vt == VT_BSTR) SysFreeString(v->v.s);
        else if ((v->vt == VT_UNKNOWN || v->vt == VT_DISPATCH) && v->v.unk) v->v.unk->lpVtbl->Release(v->v.unk);
        else if (v->vt == VT_RECORD) { IUnknown *ri = (IUnknown *)v->v.two[1]; if (ri) ri->lpVtbl->Release(ri); }
    }
    v->vt = VT_EMPTY;
    v->v.ull = 0;
    return S_OK;
}
HRESULT WINAPI VariantCopy(VARIANT *d, const VARIANT *s)
{
    if (!d || !s) return E_INVALIDARG;
    if (d == s) return S_OK;
    VariantClear(d);
    VARIANT t = *s;
    if (!(s->vt & VT_BYREF)) {
        if (s->vt & VT_ARRAY) { if (s->v.p) { HRESULT r = SafeArrayCopy(s->v.p, &t.v.p); if (FAILED(r)) return r; } }
        else if (s->vt == VT_BSTR && s->v.s) { t.v.s = SysAllocStringByteLen((const char *)s->v.s, SysStringByteLen(s->v.s)); if (!t.v.s) return E_OUTOFMEMORY; }
        else if ((s->vt == VT_UNKNOWN || s->vt == VT_DISPATCH) && s->v.unk) s->v.unk->lpVtbl->AddRef(s->v.unk);
    }
    *d = t;
    return S_OK;
}
static int vt_size(VARTYPE vt)
{
    switch (vt & 0xFFF) {
    case VT_I1: case VT_UI1: return 1;
    case VT_I2: case VT_UI2: case VT_BOOL: return 2;
    case VT_I4: case VT_UI4: case VT_INT: case VT_UINT: case VT_R4: case VT_ERROR: return 4;
    case VT_I8: case VT_UI8: case VT_R8: case VT_CY: case VT_DATE: return 8;
    case VT_BSTR: case VT_UNKNOWN: case VT_DISPATCH: return 8;
    case VT_VARIANT: return 24;
    case VT_DECIMAL: return 16;
    }
    return 0;
}
static HRESULT WINAPI VariantCopyInd(VARIANT *d, const VARIANT *s)
{
    if (!d || !s) return E_INVALIDARG;
    if (!(s->vt & VT_BYREF)) return VariantCopy(d, s);
    VARIANT t;
    VariantInit(&t);
    VARTYPE vt = s->vt & ~VT_BYREF;
    if (vt == VT_VARIANT) return VariantCopy(d, (const VARIANT *)s->v.p);
    t.vt = vt;
    if (vt & VT_ARRAY) t.v.p = *(void **)s->v.p;
    else { int n = vt_size(vt); if (!n) return DISP_E_BADVARTYPE; memcpy(&t.v, s->v.p, (size_t)n); }
    HRESULT r = VariantCopy(d == s ? &t : d, &t);              /* deep copy of what it points to */
    if (d == s) { *d = t; }
    return r;
}

/* a number out of a variant: integers exactly (as s64 or u64), the rest as double */
typedef struct { int is_int, is_uns; s64 i; u64 u; double d; } num_t;
static HRESULT to_num(const VARIANT *s, num_t *n, u32 flags)
{
    (void)flags;
    memset(n, 0, sizeof *n);
    switch (s->vt) {
    case VT_EMPTY: n->is_int = 1; return S_OK;
    case VT_I1: n->is_int = 1; n->i = s->v.c; break;
    case VT_UI1: n->is_int = 1; n->i = s->v.b; break;
    case VT_I2: n->is_int = 1; n->i = s->v.i; break;
    case VT_UI2: n->is_int = 1; n->i = s->v.ui; break;
    case VT_I4: case VT_INT: n->is_int = 1; n->i = s->v.l; break;
    case VT_UI4: case VT_UINT: n->is_int = 1; n->i = s->v.ul; break;
    case VT_I8: n->is_int = 1; n->i = s->v.ll; break;
    case VT_UI8: n->is_int = 1; n->is_uns = 1; n->u = s->v.ull; n->i = (s64)s->v.ull; n->d = (double)s->v.ull; return S_OK;
    case VT_BOOL: n->is_int = 1; n->i = s->v.bl ? -1 : 0; break;
    case VT_R4: n->d = s->v.f; return S_OK;
    case VT_R8: case VT_DATE: n->d = s->v.d; return S_OK;
    case VT_CY: n->d = (double)s->v.ll / 10000.0; return S_OK;
    case VT_BSTR: {
        const wchar *t = s->v.s ? s->v.s : (const wchar *)L"";
        if (!wicmp_(t, (const wchar *)L"True") || !wicmp_(t, (const wchar *)L"#TRUE#")) { n->is_int = 1; n->i = -1; break; }
        if (!wicmp_(t, (const wchar *)L"False") || !wicmp_(t, (const wchar *)L"#FALSE#")) { n->is_int = 1; n->i = 0; break; }
        double d;
        if (!parse_double(t, &d)) return DISP_E_TYPEMISMATCH;
        n->d = d;
        if (d == (double)(s64)d && d > -9.2e18 && d < 9.2e18) { n->is_int = 1; n->i = (s64)d; break; }
        return S_OK;
    }
    case VT_NULL: return DISP_E_TYPEMISMATCH;
    default: return DISP_E_TYPEMISMATCH;
    }
    n->d = (double)n->i;
    return S_OK;
}
static HRESULT int_in(num_t *n, s64 lo, s64 hi, s64 *out)
{
    if (n->is_uns) { if (n->u > (u64)hi) return DISP_E_OVERFLOW; *out = (s64)n->u; return S_OK; }
    if (n->is_int) { if (n->i < lo || n->i > hi) return DISP_E_OVERFLOW; *out = n->i; return S_OK; }
    double r = round_even(n->d);
    if (r < (double)lo - 0.5 || r > (double)hi + 0.5 || r != r) return DISP_E_OVERFLOW;
    *out = (s64)r;
    return S_OK;
}
int wicmp_(const wchar *a, const wchar *b)
{
    for (;; a++, b++) {
        wchar x = (*a >= 'A' && *a <= 'Z') ? (wchar)(*a + 32) : *a, y = (*b >= 'A' && *b <= 'Z') ? (wchar)(*b + 32) : *b;
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}

static HRESULT change_type(VARIANT *d, const VARIANT *src, u16 flags, VARTYPE vt)
{
    VARIANT s;
    VariantInit(&s);
    HRESULT r = VariantCopyInd(&s, src);
    if (FAILED(r)) return r;
    VARIANT out;
    VariantInit(&out);
    out.vt = vt;
    num_t n;
    s64 iv;
    r = S_OK;
    if (s.vt == vt) { out = s; VariantInit(&s); goto done; }
    if (s.vt == VT_NULL && vt != VT_EMPTY && vt != VT_NULL) { r = DISP_E_TYPEMISMATCH; goto done; }
    switch (vt) {
    case VT_EMPTY: VariantClear(&s); out.vt = VT_EMPTY; goto done;
    case VT_NULL: if (s.vt != VT_EMPTY) r = DISP_E_TYPEMISMATCH; goto done;
    case VT_BSTR:
        switch (s.vt) {
        case VT_EMPTY: out.v.s = SysAllocString((const wchar *)L""); break;
        case VT_BOOL: out.v.s = SysAllocString((flags & VARIANT_ALPHABOOL) || 1 ? (s.v.bl ? (const wchar *)L"True" : (const wchar *)L"False") : (const wchar *)L"");
                      if (!(flags & VARIANT_ALPHABOOL)) { SysFreeString(out.v.s); out.v.s = SysAllocString(s.v.bl ? (const wchar *)L"-1" : (const wchar *)L"0"); } break;
        case VT_DATE: out.v.s = bstr_from_date(s.v.d); if (!out.v.s) r = DISP_E_OVERFLOW; break;
        case VT_CY: { char a[48]; s64 c = s.v.ll; fmt_snprintf(a, sizeof a, "%s%lld.%04lld", c < 0 ? "-" : "", (long long)((c < 0 ? -c : c) / 10000), (long long)((c < 0 ? -c : c) % 10000));
                      char *e = a + strlen(a) - 1; while (*e == '0') *e-- = 0; if (*e == '.') *e = 0; out.v.s = bstr_a(a); break; }
        case VT_ERROR: { char a[24]; fmt_snprintf(a, sizeof a, "%d", s.v.scode); out.v.s = bstr_a(a); break; }
        case VT_UNKNOWN: case VT_DISPATCH: r = DISP_E_TYPEMISMATCH; break;
        default:
            r = to_num(&s, &n, flags);
            if (FAILED(r)) break;
            if (n.is_uns) { char a[32]; fmt_snprintf(a, sizeof a, "%llu", (unsigned long long)n.u); out.v.s = bstr_a(a); }
            else if (n.is_int) { char a[32]; fmt_snprintf(a, sizeof a, "%lld", (long long)n.i); out.v.s = bstr_a(a); }
            else if (s.vt == VT_R4) { char a[48]; fmt_snprintf(a, sizeof a, "%.7g", (double)s.v.f); out.v.s = bstr_a(a); }
            else out.v.s = bstr_from_double(n.d);
        }
        if (SUCCEEDED(r) && !out.v.s) r = E_OUTOFMEMORY;
        goto done;
    case VT_BOOL:
        if (s.vt == VT_BSTR) {
            r = to_num(&s, &n, flags);
            if (FAILED(r)) goto done;
            out.v.bl = (n.is_int ? n.i != 0 : n.d != 0) ? VARIANT_TRUE : 0;
            goto done;
        }
        r = to_num(&s, &n, flags);
        if (SUCCEEDED(r)) out.v.bl = (n.is_int ? (n.i != 0 || n.u != 0) : n.d != 0) ? VARIANT_TRUE : 0;
        goto done;
    case VT_R4: case VT_R8: case VT_DATE: case VT_CY:
        if (vt == VT_DATE && s.vt == VT_BSTR) {                  /* "M/D/YYYY [h:mm[:ss] [AM|PM]]" or a number */
            const wchar *t = s.v.s ? s.v.s : (const wchar *)L"";
            int a[6] = { 0 }, k = 0, pm = -1;
            for (const wchar *p = t; *p; ) {
                if (*p >= '0' && *p <= '9') { int v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'); if (k < 6) a[k++] = v; }
                else if ((*p | 32) == 'p') { pm = 1; p++; } else if ((*p | 32) == 'a') { pm = 0; p++; } else p++;
            }
            if (k >= 3 && a[0] >= 1 && a[0] <= 12) {
                SYSTEMTIME_ st = { (u16)a[2], (u16)a[0], 0, (u16)a[1], (u16)a[3], (u16)a[4], (u16)a[5], 0 };
                if (pm == 1 && st.wHour < 12) st.wHour += 12;
                if (pm == 0 && st.wHour == 12) st.wHour = 0;
                if (!SystemTimeToVariantTime(&st, &out.v.d)) r = DISP_E_TYPEMISMATCH;
                goto done;
            }
        }
        r = to_num(&s, &n, flags);
        if (FAILED(r)) goto done;
        if (vt == VT_R4) out.v.f = (float)n.d;
        else if (vt == VT_CY) { double c = n.d * 10000.0; if (c > 9.2e18 || c < -9.2e18) r = DISP_E_OVERFLOW; else out.v.ll = (s64)round_even(c); }
        else out.v.d = n.is_uns ? (double)n.u : n.d;
        goto done;
    case VT_I1: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, -128, 127, &iv))) out.v.c = (s8)iv; goto done;
    case VT_UI1: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, 0, 255, &iv))) out.v.b = (u8)iv; goto done;
    case VT_I2: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, -32768, 32767, &iv))) out.v.i = (s16)iv; goto done;
    case VT_UI2: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, 0, 65535, &iv))) out.v.ui = (u16)iv; goto done;
    case VT_I4: case VT_INT: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, -2147483648ll, 2147483647ll, &iv))) out.v.l = (int)iv; goto done;
    case VT_UI4: case VT_UINT: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, 0, 4294967295ll, &iv))) out.v.ul = (u32)iv; goto done;
    case VT_I8: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, (s64)0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFll, &iv))) out.v.ll = iv; goto done;
    case VT_UI8:
        r = to_num(&s, &n, flags);
        if (SUCCEEDED(r)) { if (n.is_uns) out.v.ull = n.u; else if (SUCCEEDED(r = int_in(&n, 0, 0x7FFFFFFFFFFFFFFFll, &iv))) out.v.ull = (u64)iv; }
        goto done;
    case VT_ERROR: r = to_num(&s, &n, flags); if (SUCCEEDED(r) && SUCCEEDED(r = int_in(&n, -2147483648ll, 4294967295ll, &iv))) out.v.scode = (int)iv; goto done;
    case VT_UNKNOWN: case VT_DISPATCH:
        if ((s.vt == VT_UNKNOWN || s.vt == VT_DISPATCH) && s.v.unk) {
            static const GUID iid_disp = { 0x00020400, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
            r = s.v.unk->lpVtbl->QueryInterface(s.v.unk, vt == VT_DISPATCH ? &iid_disp : &IID_IUnknown_, (void **)&out.v.unk);
        } else if (s.vt == VT_EMPTY) out.v.unk = NULL;
        else r = DISP_E_TYPEMISMATCH;
        goto done;
    default: r = DISP_E_BADVARTYPE;
    }
done:
    VariantClear(&s);
    if (FAILED(r)) { VariantClear(&out); return r; }
    if (d == src) VariantClear(d); else VariantClear(d);
    *d = out;
    return S_OK;
}
static HRESULT WINAPI VariantChangeTypeEx(VARIANT *d, const VARIANT *s, u32 lcid, u16 flags, VARTYPE vt)
{
    (void)lcid;
    if (!d || !s) return E_INVALIDARG;
    return change_type(d, s, flags, vt);
}
static HRESULT WINAPI VariantChangeType(VARIANT *d, const VARIANT *s, u16 flags, VARTYPE vt) { return VariantChangeTypeEx(d, s, 0x409, flags, vt); }

static HRESULT WINAPI VarBstrCat(BSTR a, BSTR b, BSTR *out)
{
    if (!out) return E_INVALIDARG;
    u32 la = SysStringByteLen(a), lb = SysStringByteLen(b);
    BSTR r = SysAllocStringByteLen(NULL, la + lb);
    if (!r) return E_OUTOFMEMORY;
    if (la) memcpy(r, a, la);
    if (lb) memcpy((u8 *)r + la, b, lb);
    *out = r;
    return S_OK;
}
static HRESULT WINAPI VarBstrCmp(BSTR a, BSTR b, u32 lcid, u32 flags)
{
    (void)lcid;
    if (!a || !SysStringLen(a)) return (!b || !SysStringLen(b)) ? 1 : 0;      /* VARCMP_EQ 1, LT 0, GT 2 */
    if (!b || !SysStringLen(b)) return 2;
    int c = (flags & 1) ? wicmp_(a, b) : 0;                         /* NORM_IGNORECASE */
    if (!(flags & 1)) { u32 n = SysStringLen(a) < SysStringLen(b) ? SysStringLen(a) : SysStringLen(b); for (u32 i = 0; i < n && !c; i++) c = a[i] < b[i] ? -1 : a[i] > b[i] ? 1 : 0;
                        if (!c) c = SysStringLen(a) < SysStringLen(b) ? -1 : SysStringLen(a) > SysStringLen(b) ? 1 : 0; }
    return c < 0 ? 0 : c > 0 ? 2 : 1;
}
static HRESULT var_to(VARIANT *src, VARTYPE vt, VARIANT *dst) { VariantInit(dst); return change_type(dst, src, 0, vt); }
static HRESULT WINAPI VarI4FromStr(const wchar *s, u32 lcid, u32 f, int *out) { (void)lcid; (void)f; VARIANT v, r; memset(&v, 0, sizeof v); v.vt = VT_BSTR; v.v.s = (BSTR)s; HRESULT h = var_to(&v, VT_I4, &r); if (SUCCEEDED(h)) *out = r.v.l; return h; }
static HRESULT WINAPI VarR8FromStr(const wchar *s, u32 lcid, u32 f, double *out) { (void)lcid; (void)f; VARIANT v, r; memset(&v, 0, sizeof v); v.vt = VT_BSTR; v.v.s = (BSTR)s; HRESULT h = var_to(&v, VT_R8, &r); if (SUCCEEDED(h)) *out = r.v.d; return h; }
static HRESULT WINAPI VarBstrFromI4(int i, u32 lcid, u32 f, BSTR *out) { (void)lcid; (void)f; char a[16]; fmt_snprintf(a, sizeof a, "%d", i); *out = bstr_a(a); return *out ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI VarBstrFromR8(double d, u32 lcid, u32 f, BSTR *out) { (void)lcid; (void)f; *out = bstr_from_double(d); return *out ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI VarBstrFromCy(s64 c, u32 lcid, u32 f, BSTR *out)          /* 10000ths, without trailing zeros */
{
    (void)lcid; (void)f;
    char a[48];
    const u64 v = c < 0 ? 0 - (u64)c : (u64)c;
    int n = fmt_snprintf(a, sizeof a, "%s%llu.%04llu", c < 0 ? "-" : "", (unsigned long long)(v / 10000), (unsigned long long)(v % 10000));
    while (n > 0 && a[n - 1] == '0') n--;
    if (n > 0 && a[n - 1] == '.') n--;
    a[n] = 0;
    *out = bstr_a(a);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI VarCyFromR8(double d, s64 *out)
{
    if (!out) return E_INVALIDARG;
    if (!(d > -922337203685477.0 && d < 922337203685477.0)) return DISP_E_OVERFLOW;
    double v = d * 10000.0; s64 i = (s64)v; const double r = v - (double)i;        /* to the nearest, halves to even */
    if (r > 0.5 || (r == 0.5 && (i & 1))) i++; else if (r < -0.5 || (r == -0.5 && (i & 1))) i--;
    *out = i;
    return S_OK;
}
static HRESULT WINAPI GetActiveObject(const void *clsid, void *res, IUnknown **out) { (void)clsid; (void)res; if (!out) return E_INVALIDARG; *out = NULL; return (HRESULT)0x800401E3; }      /* MK_E_UNAVAILABLE: the running object table has no classes */
static HRESULT WINAPI VarBstrFromBool(s16 b, u32 lcid, u32 f, BSTR *out) { (void)lcid; (void)f; *out = SysAllocString(b ? (const wchar *)L"True" : (const wchar *)L"False"); return S_OK; }
static HRESULT WINAPI VarBstrFromDate(double d, u32 lcid, u32 f, BSTR *out) { (void)lcid; (void)f; *out = bstr_from_date(d); return *out ? S_OK : DISP_E_OVERFLOW; }
static HRESULT WINAPI VarDateFromStr(const wchar *s, u32 lcid, u32 f, double *out) { (void)lcid; (void)f; VARIANT v, r; memset(&v, 0, sizeof v); v.vt = VT_BSTR; v.v.s = (BSTR)s; HRESULT h = var_to(&v, VT_DATE, &r); if (SUCCEEDED(h)) *out = r.v.d; return h; }
static int WINAPI DosDateTimeToVariantTime(u16 date, u16 time, double *out)
{
    SYSTEMTIME_ st = { (u16)((date >> 9) + 1980), (u16)((date >> 5) & 15), 0, (u16)(date & 31), (u16)(time >> 11), (u16)((time >> 5) & 63), (u16)((time & 31) * 2), 0 };
    return SystemTimeToVariantTime(&st, out);
}
static int WINAPI VariantTimeToDosDateTime(double v, u16 *date, u16 *time)
{
    SYSTEMTIME_ st;
    if (!VariantTimeToSystemTime(v, &st) || st.wYear < 1980) return FALSE;
    if (date) *date = (u16)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
    if (time) *time = (u16)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond / 2));
    return TRUE;
}

/* ==== SAFEARRAY ===================================================================================== */
typedef struct { u32 cElements; int lLbound; } SAFEARRAYBOUND;
typedef struct { u16 cDims, fFeatures; u32 cbElements, cLocks; void *pvData; SAFEARRAYBOUND rgsabound[1]; } SAFEARRAY;
#define FADF_AUTO 1
#define FADF_STATIC 2
#define FADF_EMBEDDED 4
#define FADF_FIXEDSIZE 0x10
#define FADF_RECORD 0x20
#define FADF_HAVEIID 0x40
#define FADF_HAVEVARTYPE 0x80
#define FADF_BSTR 0x100
#define FADF_UNKNOWN 0x200
#define FADF_DISPATCH 0x400
#define FADF_VARIANT 0x800
#define SA_PREFIX 16                                     /* 16 bytes before the descriptor: the IID or the VARTYPE (at -4) */

static u64 sa_count(const SAFEARRAY *a) { u64 n = 1; for (int i = 0; i < a->cDims; i++) n *= a->rgsabound[i].cElements; return n; }
static HRESULT WINAPI SafeArrayAllocDescriptor(u32 dims, SAFEARRAY **out)
{
    if (!out || !dims || dims > 64) return E_INVALIDARG;
    size_t sz = SA_PREFIX + sizeof(SAFEARRAY) + (dims - 1) * sizeof(SAFEARRAYBOUND);
    u8 *p = proc_alloc(sz);
    if (!p) return E_OUTOFMEMORY;
    memset(p, 0, sz);
    *out = (SAFEARRAY *)(p + SA_PREFIX);
    (*out)->cDims = (u16)dims;
    return S_OK;
}
static u16 vt_features(VARTYPE vt)
{
    switch (vt) {
    case VT_BSTR: return FADF_BSTR | FADF_HAVEVARTYPE;
    case VT_UNKNOWN: return FADF_UNKNOWN | FADF_HAVEIID;
    case VT_DISPATCH: return FADF_DISPATCH | FADF_HAVEIID;
    case VT_VARIANT: return FADF_VARIANT | FADF_HAVEVARTYPE;
    }
    return FADF_HAVEVARTYPE;
}
static HRESULT WINAPI SafeArrayAllocDescriptorEx(VARTYPE vt, u32 dims, SAFEARRAY **out)
{
    HRESULT r = SafeArrayAllocDescriptor(dims, out);
    if (FAILED(r)) return r;
    (*out)->fFeatures = vt_features(vt);
    (*out)->cbElements = (u32)vt_size(vt);
    u32 v = vt;
    memcpy((u8 *)*out - 4, &v, 4);
    if (vt == VT_UNKNOWN || vt == VT_DISPATCH) {
        static const GUID iid_disp = { 0x00020400, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
        memcpy((u8 *)*out - 16, vt == VT_DISPATCH ? &iid_disp : &IID_IUnknown_, 16);
    }
    return S_OK;
}
static HRESULT WINAPI SafeArrayAllocData(SAFEARRAY *a)
{
    if (!a) return E_INVALIDARG;
    u64 n = sa_count(a) * a->cbElements;
    a->pvData = proc_alloc(n ? n : 1);
    if (!a->pvData) return E_OUTOFMEMORY;
    memset(a->pvData, 0, n ? n : 1);
    return S_OK;
}
static SAFEARRAY *WINAPI SafeArrayCreate(VARTYPE vt, u32 dims, const SAFEARRAYBOUND *b)
{
    if (!b || !vt_size(vt)) return NULL;
    SAFEARRAY *a;
    if (FAILED(SafeArrayAllocDescriptorEx(vt, dims, &a))) return NULL;
    for (u32 i = 0; i < dims; i++) a->rgsabound[dims - 1 - i] = b[i];          /* stored in reverse */
    if (FAILED(SafeArrayAllocData(a))) { proc_free((u8 *)a - SA_PREFIX); return NULL; }
    return a;
}
static SAFEARRAY *WINAPI SafeArrayCreateEx(VARTYPE vt, u32 dims, const SAFEARRAYBOUND *b, void *extra) { (void)extra; return SafeArrayCreate(vt, dims, b); }
static SAFEARRAY *WINAPI SafeArrayCreateVector(VARTYPE vt, int lb, u32 n) { SAFEARRAYBOUND b = { n, lb }; return SafeArrayCreate(vt, 1, &b); }
static HRESULT WINAPI SafeArrayGetVartype(SAFEARRAY *a, VARTYPE *vt)
{
    if (!a || !vt) return E_INVALIDARG;
    if (a->fFeatures & FADF_HAVEVARTYPE) { u32 v; memcpy(&v, (u8 *)a - 4, 4); *vt = (VARTYPE)v; }
    else if (a->fFeatures & FADF_BSTR) *vt = VT_BSTR;
    else if (a->fFeatures & FADF_UNKNOWN) *vt = VT_UNKNOWN;
    else if (a->fFeatures & FADF_DISPATCH) *vt = VT_DISPATCH;
    else if (a->fFeatures & FADF_VARIANT) *vt = VT_VARIANT;
    else return E_INVALIDARG;
    return S_OK;
}
static void sa_clear_elems(SAFEARRAY *a, u64 from, u64 to)
{
    if (!a->pvData) return;
    for (u64 i = from; i < to; i++) {
        u8 *p = (u8 *)a->pvData + i * a->cbElements;
        if (a->fFeatures & FADF_BSTR) { SysFreeString(*(BSTR *)p); *(BSTR *)p = NULL; }
        else if (a->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) { IUnknown *u = *(IUnknown **)p; if (u) u->lpVtbl->Release(u); *(IUnknown **)p = NULL; }
        else if (a->fFeatures & FADF_VARIANT) VariantClear((VARIANT *)p);
    }
}
static HRESULT WINAPI SafeArrayDestroyData(SAFEARRAY *a)
{
    if (!a) return E_INVALIDARG;
    if (a->cLocks) return DISP_E_ARRAYISLOCKED;
    sa_clear_elems(a, 0, sa_count(a));
    if (!(a->fFeatures & (FADF_STATIC | FADF_AUTO | FADF_EMBEDDED))) { proc_free(a->pvData); a->pvData = NULL; }
    return S_OK;
}
static HRESULT WINAPI SafeArrayDestroyDescriptor(SAFEARRAY *a)
{
    if (!a) return E_INVALIDARG;
    if (a->cLocks) return DISP_E_ARRAYISLOCKED;
    proc_free((u8 *)a - SA_PREFIX);
    return S_OK;
}
static HRESULT WINAPI SafeArrayDestroy(void *p)
{
    SAFEARRAY *a = p;
    if (!a) return S_OK;
    if (a->cLocks) return DISP_E_ARRAYISLOCKED;
    HRESULT r = SafeArrayDestroyData(a);
    if (FAILED(r)) return r;
    return SafeArrayDestroyDescriptor(a);
}
static u32 WINAPI SafeArrayGetDim(SAFEARRAY *a) { return a ? a->cDims : 0; }
static u32 WINAPI SafeArrayGetElemsize(SAFEARRAY *a) { return a ? a->cbElements : 0; }
static HRESULT WINAPI SafeArrayGetLBound(SAFEARRAY *a, u32 dim, int *out)
{
    if (!a || !out) return E_INVALIDARG;
    if (dim < 1 || dim > a->cDims) return DISP_E_BADINDEX;
    *out = a->rgsabound[a->cDims - dim].lLbound;
    return S_OK;
}
static HRESULT WINAPI SafeArrayGetUBound(SAFEARRAY *a, u32 dim, int *out)
{
    if (!a || !out) return E_INVALIDARG;
    if (dim < 1 || dim > a->cDims) return DISP_E_BADINDEX;
    const SAFEARRAYBOUND *b = &a->rgsabound[a->cDims - dim];
    *out = b->lLbound + (int)b->cElements - 1;
    return S_OK;
}
static HRESULT WINAPI SafeArrayLock(SAFEARRAY *a) { if (!a) return E_INVALIDARG; if (a->cLocks >= 0xFFFF) return E_UNEXPECTED; a->cLocks++; return S_OK; }
static HRESULT WINAPI SafeArrayUnlock(SAFEARRAY *a) { if (!a) return E_INVALIDARG; if (!a->cLocks) return E_UNEXPECTED; a->cLocks--; return S_OK; }
static HRESULT WINAPI SafeArrayAccessData(SAFEARRAY *a, void **out) { if (!a || !out) return E_INVALIDARG; HRESULT r = SafeArrayLock(a); *out = SUCCEEDED(r) ? a->pvData : NULL; return r; }
static HRESULT WINAPI SafeArrayUnaccessData(SAFEARRAY *a) { return SafeArrayUnlock(a); }
static HRESULT WINAPI SafeArrayPtrOfIndex(SAFEARRAY *a, const int *idx, void **out)
{
    if (!a || !idx || !out) return E_INVALIDARG;
    u64 cell = 0, stride = 1;
    for (int d = 0; d < a->cDims; d++) {                         /* idx[0] = the first (leftmost) dimension, which varies fastest */
        const SAFEARRAYBOUND *b = &a->rgsabound[a->cDims - 1 - d];
        s64 k = (s64)idx[d] - b->lLbound;
        if (k < 0 || k >= b->cElements) return DISP_E_BADINDEX;
        cell += (u64)k * stride;
        stride *= b->cElements;
    }
    *out = (u8 *)a->pvData + cell * a->cbElements;
    return S_OK;
}
static HRESULT WINAPI SafeArrayGetElement(SAFEARRAY *a, const int *idx, void *out)
{
    void *p;
    HRESULT r = SafeArrayPtrOfIndex(a, idx, &p);
    if (FAILED(r)) return r;
    if (!out) return E_INVALIDARG;
    if (a->fFeatures & FADF_BSTR) { BSTR s = *(BSTR *)p; *(BSTR *)out = s ? SysAllocStringByteLen((const char *)s, SysStringByteLen(s)) : NULL; if (s && !*(BSTR *)out) return E_OUTOFMEMORY; }
    else if (a->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) { IUnknown *u = *(IUnknown **)p; if (u) u->lpVtbl->AddRef(u); *(IUnknown **)out = u; }
    else if (a->fFeatures & FADF_VARIANT) { VariantInit((VARIANT *)out); return VariantCopy((VARIANT *)out, (const VARIANT *)p); }
    else memcpy(out, p, a->cbElements);
    return S_OK;
}
static HRESULT WINAPI SafeArrayPutElement(SAFEARRAY *a, const int *idx, void *in)
{
    void *p;
    HRESULT r = SafeArrayPtrOfIndex(a, idx, &p);
    if (FAILED(r)) return r;
    if (a->fFeatures & FADF_BSTR) {
        BSTR s = (BSTR)in, n = s ? SysAllocStringByteLen((const char *)s, SysStringByteLen(s)) : NULL;
        if (s && !n) return E_OUTOFMEMORY;
        SysFreeString(*(BSTR *)p);
        *(BSTR *)p = n;
    } else if (a->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) {
        IUnknown *u = in, *old = *(IUnknown **)p;
        if (u) u->lpVtbl->AddRef(u);
        *(IUnknown **)p = u;
        if (old) old->lpVtbl->Release(old);
    } else if (a->fFeatures & FADF_VARIANT) return VariantCopy((VARIANT *)p, (const VARIANT *)in);
    else { if (!in) return E_INVALIDARG; memcpy(p, in, a->cbElements); }
    return S_OK;
}
static HRESULT WINAPI SafeArrayCopyData(SAFEARRAY *s, SAFEARRAY *d)
{
    if (!s || !d || s->cDims != d->cDims || s->cbElements != d->cbElements || sa_count(s) != sa_count(d)) return E_INVALIDARG;
    sa_clear_elems(d, 0, sa_count(d));
    u64 n = sa_count(s);
    for (u64 i = 0; i < n; i++) {
        u8 *sp = (u8 *)s->pvData + i * s->cbElements, *dp = (u8 *)d->pvData + i * d->cbElements;
        if (s->fFeatures & FADF_BSTR) { BSTR b = *(BSTR *)sp; *(BSTR *)dp = b ? SysAllocStringByteLen((const char *)b, SysStringByteLen(b)) : NULL; }
        else if (s->fFeatures & (FADF_UNKNOWN | FADF_DISPATCH)) { IUnknown *u = *(IUnknown **)sp; if (u) u->lpVtbl->AddRef(u); *(IUnknown **)dp = u; }
        else if (s->fFeatures & FADF_VARIANT) { VariantInit((VARIANT *)dp); VariantCopy((VARIANT *)dp, (const VARIANT *)sp); }
        else memcpy(dp, sp, s->cbElements);
    }
    return S_OK;
}
static HRESULT WINAPI SafeArrayCopy(void *p, void **out)
{
    SAFEARRAY *s = p, *d;
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!s) return S_OK;
    HRESULT r = SafeArrayAllocDescriptor(s->cDims, &d);
    if (FAILED(r)) return r;
    memcpy((u8 *)d - SA_PREFIX, (u8 *)s - SA_PREFIX, SA_PREFIX);
    d->fFeatures = s->fFeatures & ~(FADF_STATIC | FADF_AUTO | FADF_EMBEDDED);
    d->cbElements = s->cbElements;
    memcpy(d->rgsabound, s->rgsabound, s->cDims * sizeof(SAFEARRAYBOUND));
    if (s->pvData) {
        if (FAILED(r = SafeArrayAllocData(d)) || FAILED(r = SafeArrayCopyData(s, d))) { SafeArrayDestroy(d); return r; }
    }
    *out = d;
    return S_OK;
}
static HRESULT WINAPI SafeArrayRedim(SAFEARRAY *a, const SAFEARRAYBOUND *nb)
{
    if (!a || !nb) return E_INVALIDARG;
    if (a->cLocks || (a->fFeatures & FADF_FIXEDSIZE)) return DISP_E_ARRAYISLOCKED;
    u64 old = sa_count(a);
    SAFEARRAYBOUND save = a->rgsabound[0];
    a->rgsabound[0] = *nb;                                       /* the last (slowest) dimension */
    u64 now = sa_count(a);
    if (now < old) sa_clear_elems(a, now, old);
    u64 bytes = now * a->cbElements;
    if (!bytes) bytes = 1;
    void *d = proc_alloc(bytes);
    if (!d) { a->rgsabound[0] = save; return E_OUTOFMEMORY; }
    memset(d, 0, bytes);
    if (a->pvData) memcpy(d, a->pvData, (now < old ? now : old) * a->cbElements);
    proc_free(a->pvData);
    a->pvData = d;
    return S_OK;
}

/* ==== type libraries and error info ======================================================================= */
static HRESULT WINAPI LoadTypeLib(const wchar *f, void **out) { (void)f; if (out) *out = NULL; return TYPE_E_CANTLOADLIBRARY; }
static HRESULT WINAPI LoadTypeLibEx(const wchar *f, int k, void **out) { (void)k; return LoadTypeLib(f, out); }
static HRESULT WINAPI LoadRegTypeLib(const GUID *g, u16 a, u16 b, u32 l, void **out) { (void)g; (void)a; (void)b; (void)l; if (out) *out = NULL; return TYPE_E_CANTLOADLIBRARY; }
static HRESULT WINAPI RegisterTypeLib(void *tl, const wchar *a, const wchar *b) { (void)tl; (void)a; (void)b; return S_OK; }
static HRESULT WINAPI UnRegisterTypeLib(const GUID *g, u16 a, u16 b, u32 l, int k) { (void)g; (void)a; (void)b; (void)l; (void)k; return S_OK; }
static HRESULT WINAPI CreateErrorInfo(void **out) { if (out) *out = NULL; return E_NOTIMPL; }
typedef HRESULT (WINAPI *seterr_fn)(u32, IUnknown *);
typedef HRESULT (WINAPI *geterr_fn)(u32, IUnknown **);
static HRESULT WINAPI SetErrorInfo_(u32 r, IUnknown *e) { DLLFN(f, "ole32.dll", "SetErrorInfo", seterr_fn); return f ? f(r, e) : S_OK; }
static HRESULT WINAPI GetErrorInfo_(u32 r, IUnknown **e) { DLLFN(f, "ole32.dll", "GetErrorInfo", geterr_fn); if (f) return f(r, e); if (e) *e = NULL; return S_FALSE; }
static u32 WINAPI OaBuildVersion(void) { return 0x000A0000 | 22631; }
static HRESULT WINAPI DispGetParam(void *dp, u32 pos, VARTYPE vt, VARIANT *out, u32 *err)
{
    typedef struct { VARIANT *rgvarg; int *rgdispidNamedArgs; u32 cArgs, cNamedArgs; } DISPPARAMS_;
    DISPPARAMS_ *p = dp;
    if (!p || !out) return E_INVALIDARG;
    if (pos >= p->cArgs) return (HRESULT)0x80020004;              /* DISP_E_PARAMNOTFOUND */
    HRESULT r = VariantChangeType(out, &p->rgvarg[p->cArgs - 1 - pos], 0, vt);
    if (FAILED(r) && err) *err = pos;
    return r;
}

/* ==== ordinals (programs may import oleaut32 by number) ================================================ */
static const struct { u16 ord; const char *name; } oa_ordinals[] = {
    { 2, "SysAllocString" }, { 3, "SysReAllocString" }, { 4, "SysAllocStringLen" }, { 5, "SysReAllocStringLen" },
    { 6, "SysFreeString" }, { 7, "SysStringLen" }, { 8, "VariantInit" }, { 9, "VariantClear" }, { 10, "VariantCopy" },
    { 11, "VariantCopyInd" }, { 12, "VariantChangeType" }, { 13, "VariantTimeToDosDateTime" }, { 14, "DosDateTimeToVariantTime" },
    { 15, "SafeArrayCreate" }, { 16, "SafeArrayDestroy" }, { 17, "SafeArrayGetDim" }, { 18, "SafeArrayGetElemsize" },
    { 19, "SafeArrayGetUBound" }, { 20, "SafeArrayGetLBound" }, { 21, "SafeArrayLock" }, { 22, "SafeArrayUnlock" },
    { 23, "SafeArrayAccessData" }, { 24, "SafeArrayUnaccessData" }, { 25, "SafeArrayGetElement" }, { 26, "SafeArrayPutElement" },
    { 27, "SafeArrayCopy" }, { 28, "DispGetParam" }, { 35, "GetActiveObject" }, { 102, "VarCyFromR8" }, { 113, "VarBstrFromCy" }, { 36, "SafeArrayAllocDescriptor" }, { 37, "SafeArrayAllocData" },
    { 38, "SafeArrayDestroyDescriptor" }, { 39, "SafeArrayDestroyData" }, { 40, "SafeArrayRedim" }, { 41, "SafeArrayAllocDescriptorEx" },
    { 77, "SafeArrayGetVartype" }, { 147, "VariantChangeTypeEx" }, { 148, "SafeArrayPtrOfIndex" }, { 149, "SysStringByteLen" },
    { 150, "SysAllocStringByteLen" }, { 161, "LoadTypeLib" }, { 162, "LoadRegTypeLib" }, { 163, "RegisterTypeLib" },
    { 183, "LoadTypeLibEx" }, { 184, "SystemTimeToVariantTime" }, { 185, "VariantTimeToSystemTime" }, { 186, "UnRegisterTypeLib" },
    { 200, "GetErrorInfo" }, { 201, "SetErrorInfo" }, { 202, "CreateErrorInfo" }, { 277, "VarI4FromStr" }, { 284, "VarR8FromStr" },
    { 313, "VarBstrCat" }, { 314, "VarBstrCmp" }, { 411, "SafeArrayCreateVector" }, { 414, "SafeArrayCreateEx" },
};
const char *builtin_ordinal_name(const char *dll, u16 ord);
const char *uxtheme_ordinal_name(u16 o) __attribute__((weak));                   /* win32/uxtheme */
const char *absent_ordinal_name(const char *dll, u16 o) __attribute__((weak));   /* win32/absent */
/* documented by number, or exported by both name and number */
static const struct { u16 ord; const char *name; } cc_ordinals[] = {
    { 2, "MenuHelp" }, { 3, "ShowHideMenuCtl" }, { 4, "GetEffectiveClientRect" }, { 5, "DrawStatusTextA" }, { 6, "CreateStatusWindowA" }, { 7, "CreateToolbar" }, { 13, "MakeDragList" }, { 14, "LBItemFromPt" }, { 15, "DrawInsert" },
    { 16, "CreateUpDownControl" }, { 17, "InitCommonControls" }, { 380, "LoadIconMetric" }, { 381, "LoadIconWithScaleDown" }, { 410, "SetWindowSubclass" }, { 411, "GetWindowSubclass" }, { 412, "RemoveWindowSubclass" }, { 413, "DefSubclassProc" },
}, sh_ordinals[] = {
    { 6, "ExtractIconExW" }, { 16, "ILFindLastID" }, { 17, "ILRemoveLastID" }, { 18, "ILClone" }, { 21, "ILIsEqual" }, { 25, "ILCombine" }, { 28, "SHILCreateFromPath" }, { 89, "SHCloneSpecialIDList" }, { 92, "SHGetRealIDL" }, { 102, "SHCoCreateInstance" }, { 147, "SHCLSIDFromString" }, { 152, "ILGetSize" }, { 155, "ILFree" }, { 157, "ILCreateFromPathW" }, { 162, "SHSimpleIDListFromPath" }, { 165, "SHCreateDirectory" }, { 175, "SHGetSpecialFolderPathW" }, { 195, "SHFree" }, { 196, "SHAlloc" },
    { 680, "IsUserAnAdmin" }, { 727, "SHGetImageList" },
};
const char *media_ordinal_name(const char *dll, u16 ord) __attribute__((weak));   /* win32/dsound: dsound.dll's ordinals */
const char *builtin_ordinal_name(const char *dll, u16 ord)
{
    if (!stricmp_(dll, "uxtheme.dll")) return uxtheme_ordinal_name ? uxtheme_ordinal_name(ord) : NULL;
    if (!stricmp_(dll, "comctl32.dll")) { for (size_t i = 0; i < sizeof cc_ordinals / sizeof cc_ordinals[0]; i++) if (cc_ordinals[i].ord == ord) return cc_ordinals[i].name; return NULL; }
    if (!stricmp_(dll, "shell32.dll")) { for (size_t i = 0; i < sizeof sh_ordinals / sizeof sh_ordinals[0]; i++) if (sh_ordinals[i].ord == ord) return sh_ordinals[i].name; return NULL; }
    if (absent_ordinal_name && absent_ordinal_name(dll, ord)) return absent_ordinal_name(dll, ord);
    if (stricmp_(dll, "oleaut32.dll")) return media_ordinal_name ? media_ordinal_name(dll, ord) : NULL;
    for (size_t i = 0; i < sizeof oa_ordinals / sizeof oa_ordinals[0]; i++) if (oa_ordinals[i].ord == ord) return oa_ordinals[i].name;
    return NULL;
}

#define E(n) { #n, (void *)n }
static const export_t oleaut32_exports[] = {
    E(CreateErrorInfo), E(DispGetParam), E(DosDateTimeToVariantTime), { "GetErrorInfo", (void *)GetErrorInfo_ }, E(LoadRegTypeLib),
    E(LoadTypeLib), E(LoadTypeLibEx), E(OaBuildVersion), E(RegisterTypeLib), E(SafeArrayAccessData), E(SafeArrayAllocData),
    E(SafeArrayAllocDescriptor), E(SafeArrayAllocDescriptorEx), E(SafeArrayCopy), E(SafeArrayCopyData), E(SafeArrayCreate),
    E(SafeArrayCreateEx), E(SafeArrayCreateVector), E(SafeArrayDestroy), E(SafeArrayDestroyData), E(SafeArrayDestroyDescriptor),
    E(SafeArrayGetDim), E(SafeArrayGetElement), E(SafeArrayGetElemsize), E(SafeArrayGetLBound), E(SafeArrayGetUBound),
    E(SafeArrayGetVartype), E(SafeArrayLock), E(SafeArrayPtrOfIndex), E(SafeArrayPutElement), E(SafeArrayRedim),
    E(SafeArrayUnaccessData), E(SafeArrayUnlock), { "SetErrorInfo", (void *)SetErrorInfo_ }, E(SysAllocString), E(SysAllocStringByteLen),
    E(SysAllocStringLen), E(SysFreeString), E(SysReAllocString), E(SysReAllocStringLen), E(SysStringByteLen), E(SysStringLen),
    E(SystemTimeToVariantTime), E(UnRegisterTypeLib), E(VarBstrCat), E(VarBstrCmp), E(VarBstrFromBool), E(VarBstrFromCy), E(VarCyFromR8), E(GetActiveObject), E(VarBstrFromDate),
    E(VarBstrFromI4), E(VarBstrFromR8), E(VarDateFromStr), E(VarI4FromStr), E(VarR8FromStr), E(VariantChangeType),
    E(VariantChangeTypeEx), E(VariantClear), E(VariantCopy), E(VariantCopyInd), E(VariantInit), E(VariantTimeToDosDateTime),
    E(VariantTimeToSystemTime),
    { NULL, NULL }
};
USER_DLL(oleaut32, "oleaut32.dll", oleaut32_exports);
