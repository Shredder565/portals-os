/*
 * ucrtmath.h - the rest of the C99 mathematics of the Universal CRT (included by ucrt.c, whose functions it uses):
 * complex numbers, the floating point environment, the long double names (long double is double for Microsoft's
 * compiler) and float versions that few programs use.
 * Complex numbers are structures there: _Dcomplex and _Lcomplex (two doubles) go by reference, _Fcomplex (two floats)
 * in one integer register; GCC does the same for these structures with the Windows calling convention.
 */
typedef struct { double r, i; } dcx;
typedef struct { float r, i; } fcx;
static dcx cx(double r, double i) { dcx z = { r, i }; return z; }
static dcx c_mul(dcx a, dcx b) { return cx(a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r); }
static dcx c_div(dcx a, dcx b)
{
    ld d = (ld)b.r * b.r + (ld)b.i * b.i;
    return cx((double)(((ld)a.r * b.r + (ld)a.i * b.i) / d), (double)(((ld)a.i * b.r - (ld)a.r * b.i) / d));
}
static double WINAPI crt_cabs(dcx z) { return crt_hypot(z.r, z.i); }
static double WINAPI crt_carg(dcx z) { return crt_atan2(z.i, z.r); }
static double WINAPI crt_creal(dcx z) { return z.r; }
static double WINAPI crt_cimag(dcx z) { return z.i; }
static dcx WINAPI crt_conj(dcx z) { return cx(z.r, -z.i); }
static double WINAPI crt_norm(dcx z) { return z.r * z.r + z.i * z.i; }
static dcx WINAPI crt_cproj(dcx z) { return isinf_(z.r) || isinf_(z.i) ? cx(__builtin_inf(), crt_copysign(0, z.i)) : z; }
static dcx WINAPI crt_cexp(dcx z)
{
    double e = crt_exp(z.r);
    if (z.i == 0) return cx(e, z.i);
    if (isinf_(z.r) && z.r < 0) return cx(0 * crt_cos(z.i), 0 * crt_sin(z.i));
    return cx(e * crt_cos(z.i), e * crt_sin(z.i));
}
static dcx WINAPI crt_clog(dcx z)
{
    double a = z.r < 0 ? -z.r : z.r, b = z.i < 0 ? -z.i : z.i;
    if (a < b) { double t = a; a = b; b = t; }
    ld m = (ld)a * a + (ld)b * b;
    double re = a > 0.5 && a < 2 && b < 2 ? 0.5 * crt_log1p((double)(((ld)a - 1) * ((ld)a + 1) + (ld)b * b)) : m == 0 ? -__builtin_inf() : (double)(x_fyl2x(m, LN2L) / 2);
    if (isinf_(a) || isinf_(b)) re = __builtin_inf();
    return cx(re, crt_carg(z));
}
static dcx WINAPI crt_clog10(dcx z) { z = crt_clog(z); return cx(z.r * 0.43429448190325182765, z.i * 0.43429448190325182765); }
static dcx WINAPI crt_csqrt(dcx z)
{
    if (z.r == 0 && z.i == 0) return cx(0, z.i);
    if (isinf_(z.i)) return cx(__builtin_inf(), z.i);
    if (isinf_(z.r)) return z.r > 0 ? cx(z.r, isnan_(z.i) ? z.i : crt_copysign(0, z.i)) : cx(isnan_(z.i) ? z.i : 0, crt_copysign(__builtin_inf(), z.i));
    ld m = x_fsqrt((ld)z.r * z.r + (ld)z.i * z.i), t = x_fsqrt((m + (z.r < 0 ? -(ld)z.r : z.r)) / 2);
    double big = (double)t, small = (double)((ld)z.i / (2 * t));
    if (z.r >= 0) return cx(big, small);
    return cx(small < 0 ? -small : small, crt_copysign(big, z.i));
}
static dcx WINAPI crt_cpow(dcx a, dcx b)
{
    if (b.r == 0 && b.i == 0) return cx(1, 0);
    if (a.r == 0 && a.i == 0) return b.r > 0 ? cx(0, 0) : cx(__builtin_nan(""), __builtin_nan(""));
    if (b.i == 0 && b.r == crt_trunc(b.r) && b.r >= -64 && b.r <= 64) {          /* whole powers exactly like repeated products */
        int n = (int)(b.r < 0 ? -b.r : b.r);
        dcx r = cx(1, 0), p = a;
        for (; n; n >>= 1) { if (n & 1) r = c_mul(r, p); p = c_mul(p, p); }
        return b.r < 0 ? c_div(cx(1, 0), r) : r;
    }
    return crt_cexp(c_mul(b, crt_clog(a)));
}
static dcx WINAPI crt_csinh(dcx z) { return z.i == 0 ? cx(crt_sinh(z.r), z.i) : cx(crt_sinh(z.r) * crt_cos(z.i), crt_cosh(z.r) * crt_sin(z.i)); }
static dcx WINAPI crt_ccosh(dcx z) { return z.i == 0 ? cx(crt_cosh(z.r), z.r * z.i) : cx(crt_cosh(z.r) * crt_cos(z.i), crt_sinh(z.r) * crt_sin(z.i)); }
static dcx WINAPI crt_ctanh(dcx z)
{
    if (z.r > 22 || z.r < -22) return cx(crt_copysign(1, z.r), isinf_(z.i) ? 0 : 4 * crt_sin(z.i) * crt_cos(z.i) * crt_exp(-2 * (z.r < 0 ? -z.r : z.r)));
    double t = crt_tan(z.i), s = crt_sinh(z.r), b = 1 + t * t, r = crt_sqrt(1 + s * s), d = 1 + b * s * s;
    return isinf_(t) ? cx(r / s, 1 / t) : cx(b * r * s / d, t / d);
}
static dcx WINAPI crt_csin(dcx z) { z = crt_csinh(cx(-z.i, z.r)); return cx(z.i, -z.r); }          /* sin z = -i sinh(iz) */
static dcx WINAPI crt_ccos(dcx z) { return crt_ccosh(cx(-z.i, z.r)); }
static dcx WINAPI crt_ctan(dcx z) { z = crt_ctanh(cx(-z.i, z.r)); return cx(z.i, -z.r); }
static dcx WINAPI crt_casinh(dcx z)                                                                /* log(z + sqrt(z^2 + 1)), on the side without cancellation */
{
    int neg = z.r < 0 || (z.r == 0 && crt_copysign(1, z.r) < 0);
    if (neg) z = cx(-z.r, -z.i);
    dcx q = crt_csqrt(cx((z.r - z.i) * (z.r + z.i) + 1, 2 * z.r * z.i)), l = crt_clog(cx(z.r + q.r, z.i + q.i));
    return neg ? cx(-l.r, -l.i) : l;
}
static dcx WINAPI crt_casin(dcx z) { z = crt_casinh(cx(-z.i, z.r)); return cx(z.i, -z.r); }
static dcx WINAPI crt_cacos(dcx z)
{
    dcx a = crt_csqrt(cx(1 - z.r, -z.i)), b = crt_csqrt(cx(1 + z.r, z.i));
    return cx(2 * crt_atan2(a.r, b.r), crt_asinh(b.r * a.i - b.i * a.r));
}
static dcx WINAPI crt_cacosh(dcx z)
{
    dcx a = crt_csqrt(cx(z.r - 1, z.i)), b = crt_csqrt(cx(z.r + 1, z.i));
    return cx(crt_asinh(a.r * b.r + a.i * b.i), 2 * crt_atan2(a.i, b.r));
}
static dcx WINAPI crt_catanh(dcx z)
{
    double i2 = z.i * z.i, a = 1 - z.r;
    return cx(0.25 * crt_log1p(4 * z.r / (a * a + i2)), 0.5 * crt_atan2(2 * z.i, a * (1 + z.r) - i2));
}
static dcx WINAPI crt_catan(dcx z) { z = crt_catanh(cx(-z.i, z.r)); return cx(z.i, -z.r); }
static dcx WINAPI crt__Cbuild(double r, double i) { return cx(r, i); }
static dcx WINAPI crt__Cmulcc(dcx a, dcx b) { return c_mul(a, b); }
static dcx WINAPI crt__Cmulcr(dcx a, double b) { return cx(a.r * b, a.i * b); }
#define CF1(n) static fcx WINAPI crt_##n##f(fcx z) { dcx r = crt_##n(cx(z.r, z.i)); fcx f = { (float)r.r, (float)r.i }; return f; }
CF1(conj) CF1(cproj) CF1(cexp) CF1(clog) CF1(clog10) CF1(csqrt) CF1(csinh) CF1(ccosh) CF1(ctanh) CF1(csin) CF1(ccos) CF1(ctan)
CF1(casinh) CF1(casin) CF1(cacos) CF1(cacosh) CF1(catanh) CF1(catan)
static float WINAPI crt_cabsf(fcx z) { return (float)crt_hypot(z.r, z.i); }
static float WINAPI crt_cargf(fcx z) { return (float)crt_atan2(z.i, z.r); }
static float WINAPI crt_crealf(fcx z) { return z.r; }
static float WINAPI crt_cimagf(fcx z) { return z.i; }
static float WINAPI crt_normf(fcx z) { return z.r * z.r + z.i * z.i; }
static fcx WINAPI crt_cpowf(fcx a, fcx b) { dcx r = crt_cpow(cx(a.r, a.i), cx(b.r, b.i)); fcx f = { (float)r.r, (float)r.i }; return f; }
static fcx WINAPI crt__FCbuild(float r, float i) { fcx f = { r, i }; return f; }
static fcx WINAPI crt__FCmulcc(fcx a, fcx b) { fcx f = { a.r * b.r - a.i * b.i, a.r * b.i + a.i * b.r }; return f; }
static fcx WINAPI crt__FCmulcr(fcx a, float b) { fcx f = { a.r * b, a.i * b }; return f; }

/* how two numbers compare: _FP_LT 1, _FP_EQ 2, _FP_GT 4, 0 with a NaN */
static int WINAPI crt__dpcomp(double x, double y) { return x < y ? 1 : x == y ? 2 : x > y ? 4 : 0; }
static int WINAPI crt__fdpcomp(float x, float y) { return x < y ? 1 : x == y ? 2 : x > y ? 4 : 0; }
static double WINAPI crt_remquo(double x, double y, int *q)
{
    double r = crt_remainder(x, y);
    *q = 0;
    if (!isnan_(r) && y != 0) { ld n = ((ld)x - r) / y; ld m = n < 0 ? -n : n; m -= 128 * crt_floor((double)(m / 128)); *q = n < 0 ? -(int)(m + 0.5L) : (int)(m + 0.5L); }
    return r;
}
static float WINAPI crt_remquof(float x, float y, int *q) { return (float)crt_remquo(x, y, q); }
static float WINAPI crt_nextafterf(float x, float y)
{
    if (x != x || y != y) return x + y;
    if (x == y) return y;
    u32 b;
    memcpy(&b, &x, 4);
    if (x == 0) { b = 1; float r; memcpy(&r, &b, 4); return y > 0 ? r : -r; }
    if ((x < y) == (x > 0)) b++; else b--;
    memcpy(&x, &b, 4);
    return x;
}
static float WINAPI crt_nexttowardf(float x, double y) { return x == y ? (float)y : crt_nextafterf(x, x < y ? __builtin_inff() : -__builtin_inff()); }
static int WINAPI crt_ilogbf(float x) { return crt_ilogb(x); }
static float WINAPI crt_logbf(float x) { return (float)crt_logb(x); }
static float WINAPI crt_scalbnf(float x, int e) { return (float)crt_ldexp(x, e); }
static long WINAPI crt_lrintf(float x) { return crt_lrint(x); }
static long long WINAPI crt_llrintf(float x) { return crt_llrint(x); }
static long long WINAPI crt_llroundf(float x) { return crt_llround(x); }
static float WINAPI crt__chgsignf(float x) { return -x; }
static int WINAPI crt__finitef(float x) { return crt__finite(x); }
static int WINAPI crt__isnanf(float x) { return x != x; }

/* Bessel functions by their integral, sum over a full period (it converges faster than any power) */
static double WINAPI crt__jn(int n, double x)
{
    if (x > 1e4 || x < -1e4) { double a = x < 0 ? -x : x, r = crt_sqrt(0.63661977236758134308 / a) * crt_cos(a - n * 1.57079632679489661923 - 0.78539816339744830962); return x < 0 && (n & 1) ? -r : r; }
    int m = 64 + 2 * (int)(x < 0 ? -x : x) + 2 * (n < 0 ? -n : n);
    ld s = 0;
    for (int k = 0; k < m; k++) { double t = 3.14159265358979323846 * (k + 0.5) / m; s += crt_cos(n * t - x * crt_sin(t)); }
    return (double)(s / m);
}
static double WINAPI crt__j0(double x) { return crt__jn(0, x); }
static double WINAPI crt__j1(double x) { return crt__jn(1, x); }

/* the floating point environment: { control, status } with the CRT's bits; the exceptions live in MXCSR and x87 */
typedef struct { u32 ctl, stat; } fenv_;
static u32 fe_in(u32 m) { return (m & 1 ? 0x10u : 0) | (m & 4 ? 8u : 0) | (m & 8 ? 4u : 0) | (m & 16 ? 2u : 0) | (m & 32 ? 1u : 0); }     /* MXCSR IE ZE OE UE PE -> FE_* */
static u32 fe_out(u32 f) { return (f & 0x10 ? 1u : 0) | (f & 8 ? 4u : 0) | (f & 4 ? 8u : 0) | (f & 2 ? 16u : 0) | (f & 1 ? 32u : 0); }
static u32 mxcsr(void) { u32 m; __asm__ volatile("stmxcsr %0" : "=m"(m)); return m; }
static void mxcsr_set(u32 m) { __asm__ volatile("ldmxcsr %0" : : "m"(m)); }
static u32 x87_status(void) { u16 s; __asm__ volatile("fnstsw %0" : "=m"(s)); return s & 0x3F; }
static int WINAPI crt_fetestexcept(int f) { return (int)(fe_in(mxcsr() | x87_status()) & (u32)f); }
static int WINAPI crt_feclearexcept(int f)
{
    u32 st = x87_status();
    if (st & fe_out((u32)f)) __asm__ volatile("fnclex");      /* (all of the x87's: those that stay go to MXCSR) */
    mxcsr_set((mxcsr() | st) & ~(fe_out((u32)f) | ((f & 0x1F) == 0x1F ? 2u : 0)));
    return 0;
}
static int WINAPI crt_fegetexceptflag(u32 *o, int f) { *o = (u32)crt_fetestexcept(f); return 0; }
static int WINAPI crt_fesetexceptflag(const u32 *v, int f) { crt_feclearexcept(f); mxcsr_set(mxcsr() | fe_out(*v & (u32)f)); return 0; }
static int WINAPI crt_feraiseexcept(int f) { mxcsr_set(mxcsr() | fe_out((u32)f)); return 0; }
static int WINAPI crt_fesetround(int r)
{
    if (r & ~0x300) return 1;
    u16 cw;
    u32 v = (u32)r >> 8;                                       /* FE_DOWNWARD 0x100, FE_UPWARD 0x200, FE_TOWARDZERO 0x300: as the CPU numbers them */
    mxcsr_set((mxcsr() & ~0x6000u) | v << 13);
    __asm__ volatile("fnstcw %0" : "=m"(cw));
    cw = (u16)((cw & ~0xC00) | v << 10);
    __asm__ volatile("fldcw %0" : : "m"(cw));
    return 0;
}
static int WINAPI crt_fegetenv(fenv_ *e) { u32 m = mxcsr(); e->ctl = m & 0xFFC0; e->stat = fe_in(m | x87_status()); return 0; }
static int WINAPI crt_fesetenv(const fenv_ *e)
{
    crt_feclearexcept(0x1F);
    crt_fesetround((int)((e->ctl >> 13 & 3) << 8));
    mxcsr_set((e->ctl ? e->ctl & 0xFFC0 : 0x1F80) | fe_out(e->stat));
    return 0;
}
static int WINAPI crt_feholdexcept(fenv_ *e) { crt_fegetenv(e); crt_feclearexcept(0x1F); return 0; }
static int WINAPI crt_feupdateenv(const fenv_ *e) { u32 f = (u32)crt_fetestexcept(0x1F); crt_fesetenv(e); mxcsr_set(mxcsr() | fe_out(f)); return 0; }

static int WINAPI crt___conio_common_vcprintf(u64 opt, const char *fmt, void *loc, va_list ap)
{
    typedef int (WINAPI *vsp_fn)(u64, char *, size_t, const char *, void *, va_list);
    static vsp_fn f;
    if (!f) f = (vsp_fn)find_export(find_dll("ucrtbase.dll"), "__stdio_common_vsprintf");
    char b[2048];
    int n = f ? f(opt | 2, b, sizeof b, fmt, loc, ap) : -1;
    typedef int (WINAPI *cputs_fn)(const char *);
    if (n > 0) ((cputs_fn)find_export(find_dll("ucrtbase.dll"), "_cputs"))(b);
    return n;
}

#define L(n) { #n "l", (void *)crt_##n }                      /* long double = double */
#define CX3(n) X(n), X(n##f), L(n)
static const export_t ucrtmath_exports[] = {
    CX3(cabs), CX3(cacos), CX3(cacosh), CX3(carg), CX3(casin), CX3(casinh), CX3(catan), CX3(catanh), CX3(ccos), CX3(ccosh), CX3(cexp), CX3(cimag),
    CX3(clog), CX3(clog10), CX3(conj), CX3(cpow), CX3(cproj), CX3(creal), CX3(csin), CX3(csinh), CX3(csqrt), CX3(ctan), CX3(ctanh), CX3(norm),
    X(_Cbuild), X(_FCbuild), A("_LCbuild", crt__Cbuild), X(_Cmulcc), X(_Cmulcr), X(_FCmulcc), X(_FCmulcr), A("_LCmulcc", crt__Cmulcc), A("_LCmulcr", crt__Cmulcr), A("_cabs", crt_cabs),
    X(_dpcomp), X(_fdpcomp), A("_ldpcomp", crt__dpcomp), A("_ldsign", crt__dsign), A("_ldtest", crt__dtest), A("_ldclass", crt__dclass),
    X(remquo), X(remquof), L(remquo), X(nextafterf), X(nexttowardf), A("nexttowardl", crt_nextafter), X(ilogbf), X(logbf), X(scalbnf), A("scalblnf", crt_scalbnf),
    X(lrintf), X(llrintf), X(llroundf), A("nearbyintf", crt_rintf), X(_chgsignf), X(_finitef), X(_isnanf), A("_logbf", crt_logbf), A("_nextafterf", crt_nextafterf),
    A("_scalbf", crt_scalbnf), X(_jn), X(_j0), X(_j1),
    L(acos), L(asin), L(atan), L(atan2), L(ceil), L(cos), L(cosh), L(exp), L(fabs), L(floor), L(fmod), L(ldexp), L(log), L(log10), L(modf), L(pow), L(sin), L(sinh),
    L(sqrt), L(tan), L(tanh), L(acosh), L(asinh), L(atanh), L(cbrt), L(copysign), L(erf), L(erfc), L(exp2), L(expm1), L(fdim), L(fma), L(fmax), L(fmin), L(frexp),
    L(hypot), L(ilogb), L(lgamma), L(llrint), L(llround), L(log1p), L(log2), L(logb), L(lrint), L(lround), L(nan), A("nearbyintl", crt_rint), L(nextafter), L(remainder),
    L(rint), L(round), A("scalblnl", crt_scalbn), L(scalbn), L(tgamma), L(trunc),
    X(fetestexcept), X(feclearexcept), X(fegetexceptflag), X(fesetexceptflag), X(feraiseexcept), X(fesetround), X(fegetenv), X(fesetenv), X(feholdexcept), X(feupdateenv),
    X(__conio_common_vcprintf),
    { NULL, NULL }
};
USER_DLL(ucrtmath, "ucrtbase.dll", ucrtmath_exports);
