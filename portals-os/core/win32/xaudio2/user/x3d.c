/*
 * x3d.c - X3DAudio: where a sound is heard. X3DAudioCalculate turns the
 * positions of a listener and an emitter into the output matrix, delays,
 * low-pass and reverb levels and the Doppler factor a program then sets on
 * its XAudio2 voices. Panning: constant power between the two speakers
 * around the direction; inside the emitter's inner radius the sound moves to
 * all speakers. Distance: 1/d from CurveDistanceScaler on, or the program's
 * curves; cones of listener and emitter. Left-handed coordinates, as in
 * Direct3D (x right, y up, z ahead).
 */
#include "xa2.h"

typedef struct { float x, y, z; } vec;
#pragma pack(push, 1)
typedef struct { float InnerAngle, OuterAngle, InnerVolume, OuterVolume, InnerLPF, OuterLPF, InnerReverb, OuterReverb; } cone;
typedef struct { float Distance, DSPSetting; } point;
typedef struct { const point *p; u32 n; } curve;
typedef struct { vec front, top, pos, vel; const cone *cn; } listener;
typedef struct { const cone *cn; vec front, top, pos, vel; float inner, inner_angle; u32 ch; float radius; const float *azimuth; const curve *vol, *lfe, *lpf, *lpfr, *rev; float dist, doppler; } emitter;
typedef struct { float *m, *delay; u32 sc, dc; float lpf, lpfr, reverb, doppler, angle, distance, ev, lv; } dsp;
typedef struct { u32 mask, count, lfe; float c, inv; } handle;                    /* X3DAUDIO_HANDLE: 20 bytes */
#pragma pack(pop)
#define PI 3.14159265358979f

float xa_sin(float x)
{
    x -= (float)(s64)(x / (2 * PI)) * 2 * PI;
    if (x > PI) x -= 2 * PI; else if (x < -PI) x += 2 * PI;
    if (x > PI / 2) x = PI - x; else if (x < -PI / 2) x = -PI - x;
    const float q = x * x;
    return x * (1 + q * (-1.0f / 6 + q * (1.0f / 120 + q * (-1.0f / 5040 + q * (1.0f / 362880)))));
}
float xa_cos(float x) { return xa_sin(x + PI / 2); }
static float atan1(float z)                                                        /* |z| <= 1 */
{
    const float q = z * z;
    return z * (0.99997726f + q * (-0.33262347f + q * (0.19354346f + q * (-0.11643287f + q * (0.05265332f + q * -0.01172120f)))));
}
static float atan2_(float y, float x)
{
    const float ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
    if (ax == 0 && ay == 0) return 0;
    float a = ay <= ax ? atan1(ay / ax) : PI / 2 - atan1(ax / ay);
    if (x < 0) a = PI - a;
    return y < 0 ? -a : a;
}
static float dot(vec a, vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static vec cross(vec a, vec b) { return (vec){ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float len(vec a) { return __builtin_sqrtf(dot(a, a)); }
static float acos_(float c) { c = c > 1 ? 1 : c < -1 ? -1 : c; return atan2_(__builtin_sqrtf(1 - c * c), c); }

/* azimuth of each speaker bit, clockwise from ahead; -1: the LFE; -2: not on the horizontal circle */
static const float spk[18] = { -PI / 4, PI / 4, 0, -1, -3 * PI / 4, 3 * PI / 4, -PI / 8, PI / 8, PI, -PI / 2, PI / 2, -2, -2, -2, -2, -2, -2, -2 };

HRESULT WINAPI X3DAudioInitialize(u32 mask, float c, void *hv)
{
    handle *h = hv;
    if (!h || !mask || !(c > 0)) return E_INVALIDARG;
    memset(h, 0, sizeof *h);
    h->mask = mask; h->c = c; h->inv = 1 / c; h->lfe = 0xFFFFFFFFu;
    for (int b = 0; b < 32; b++) if (mask >> b & 1) { if (b == 3) h->lfe = h->count; h->count++; }
    return S_OK;
}

static float at_curve(const curve *c, float d, float def)                           /* d: distance / CurveDistanceScaler */
{
    if (!c || !c->p || !c->n) return def;
    if (d <= c->p[0].Distance) return c->p[0].DSPSetting;
    for (u32 i = 1; i < c->n; i++)
        if (d <= c->p[i].Distance) {
            const float a = c->p[i - 1].Distance, w = c->p[i].Distance - a, t = w > 0 ? (d - a) / w : 1;
            return c->p[i - 1].DSPSetting + (c->p[i].DSPSetting - c->p[i - 1].DSPSetting) * t;
        }
    return c->p[c->n - 1].DSPSetting;
}
static float in_cone(const cone *c, float angle, float in, float out)                 /* angle: from the axis */
{
    if (!c) return 1;
    const float i = c->InnerAngle / 2, o = c->OuterAngle / 2;
    if (angle <= i) return in;
    if (angle >= o || o <= i) return out;
    return in + (out - in) * (angle - i) / (o - i);
}

/* add a point source at azimuth az, share 'spread' of it over all speakers alike */
static void pan(const handle *h, float az, float spread, float g, float *m, u32 step, u32 dc)
{
    int bit[32], n = 0;
    float ang[32];
    u32 idx[32], k = 0;
    for (int b = 0; b < 32; b++) {
        if (!(h->mask >> b & 1)) continue;
        if (b < 18 && b != 3 && spk[b] > -2 && k < dc) { bit[n] = b; ang[n] = spk[b]; idx[n++] = k; }
        k++;
    }
    if (!n) { if (h->count == 1) m[0] += g; return; }
    if (n == 1) { m[idx[0] * step] += g; return; }
    if (n == 2 && bit[0] == 0 && bit[1] == 1) { ang[0] = -PI / 2; ang[1] = PI / 2; }           /* stereo: the speakers left and right of the head */
    while (az > PI) az -= 2 * PI;
    while (az < -PI) az += 2 * PI;
    /* the nearest speaker on either side */
    int l = 0, r = 0;
    float dl = 100, dr = 100;
    for (int i = 0; i < n; i++) {
        float d = ang[i] - az;
        while (d < 0) d += 2 * PI;
        while (d >= 2 * PI) d -= 2 * PI;
        if (d < dr) { dr = d; r = i; }
        d = d == 0 ? 0 : 2 * PI - d;
        if (d < dl) { dl = d; l = i; }
    }
    const float even = 1 / __builtin_sqrtf((float)n);
    float w[32];
    memset(w, 0, sizeof w);
    if (l == r) w[l] = 1;
    else { const float t = dl / (dl + dr) * PI / 2; w[l] = xa_cos(t); w[r] = xa_sin(t); }
    for (int i = 0; i < n; i++) m[idx[i] * step] += g * (w[i] + (even - w[i]) * spread);
}

void WINAPI X3DAudioCalculate(const void *hv, const void *lv, const void *ev, u32 flags, void *dv)
{
    const handle *h = hv;
    const listener *L = lv;
    const emitter *E = ev;
    dsp *D = dv;
    if (!h || !L || !E || !D) return;
    vec d = { E->pos.x - L->pos.x, E->pos.y - L->pos.y, E->pos.z - L->pos.z };
    const float dist = len(d), sc = E->dist > 0 ? E->dist : 1, nd = dist / sc;
    const vec u = dist > 1e-6f ? (vec){ d.x / dist, d.y / dist, d.z / dist } : L->front;            /* listener -> emitter */
    const vec right = cross(L->top, L->front);
    const float x = dot(u, right), z = dot(u, L->front), az = atan2_(x, z);
    D->distance = dist;
    /* how much of the emitter surrounds the listener */
    float spread = dist < 1e-6f ? 1 : E->inner > 0 && dist < E->inner ? 1 - dist / E->inner : 0;
    const float flat = __builtin_sqrtf(x * x + z * z);                                              /* overhead sounds have no direction */
    if (dist >= 1e-6f && 1 - flat > spread) spread = 1 - flat;
    const float la = dist > 1e-6f ? acos_(z) : 0, ea = dist > 1e-6f ? acos_(-dot(u, E->front)) : 0;
    const float cv = in_cone(L->cn, la, L->cn ? L->cn->InnerVolume : 1, L->cn ? L->cn->OuterVolume : 1) * in_cone(E->cn, ea, E->cn ? E->cn->InnerVolume : 1, E->cn ? E->cn->OuterVolume : 1);
    if ((flags & 0x1) && D->m) {                                                                     /* X3DAUDIO_CALCULATE_MATRIX */
        const float g = at_curve(E->vol, nd, nd > 1 ? 1 / nd : 1) * cv, gl = at_curve(E->lfe, nd, nd > 1 ? 1 / nd : 1) * cv;
        memset(D->m, 0, sizeof(float) * D->sc * D->dc);
        for (u32 s = 0; s < D->sc; s++) {
            float a = az;
            if (D->sc > 1 && E->azimuth) {
                if (E->azimuth[s] >= 2 * PI - 1e-4f) {                                               /* X3DAUDIO_2PI: this channel is the LFE */
                    if (h->lfe < D->dc) D->m[h->lfe * D->sc + s] = gl;
                    continue;
                }
                /* the channel points sit on a circle around the emitter */
                const float ca = E->azimuth[s], r = E->radius;
                const vec er = cross(E->top, E->front), f = E->front;
                const vec p = { d.x + r * (er.x * xa_sin(ca) + f.x * xa_cos(ca)), d.y + r * (er.y * xa_sin(ca) + f.y * xa_cos(ca)), d.z + r * (er.z * xa_sin(ca) + f.z * xa_cos(ca)) };
                if (len(p) > 1e-6f) a = atan2_(dot(p, right), dot(p, L->front));
            }
            pan(h, a, spread, g, D->m + s, D->sc, D->dc);
            if ((flags & 0x20000) && h->lfe < D->dc) D->m[h->lfe * D->sc + s] += gl;                    /* REDIRECT_TO_LFE */
        }
        if ((flags & 0x10000) && (h->mask & 4)) {                                                    /* ZEROCENTER: to left and right instead */
            const u32 c = (h->mask & 1) + (h->mask >> 1 & 1);
            for (u32 s = 0; s < D->sc && c == 2 && D->dc > 2; s++) { const float v = D->m[2 * D->sc + s] * 0.70710678f; D->m[s] += v; D->m[D->sc + s] += v; D->m[2 * D->sc + s] = 0; }
        }
    }
    if ((flags & 0x2) && D->delay) {                                                                 /* DELAY: between the ears, in ms */
        for (u32 i = 0; i < D->dc; i++) D->delay[i] = 0;
        if (h->mask == 3 && D->dc >= 2) { const float t = x * 0.3f * 1000 * h->inv; D->delay[x > 0 ? 0 : 1] = t < 0 ? -t : t; }
    }
    static const point p1[2] = { { 0, 1 }, { 1, 0.75f } }, p2[2] = { { 0, 0.75f }, { 1, 0.75f } }, p3[2] = { { 0, 1 }, { 1, 0 } };
    static const curve c1 = { p1, 2 }, c2 = { p2, 2 }, c3 = { p3, 2 };
#define CONES(f) in_cone(L->cn, la, L->cn ? L->cn->Inner##f : 1, L->cn ? L->cn->Outer##f : 1) * in_cone(E->cn, ea, E->cn ? E->cn->Inner##f : 1, E->cn ? E->cn->Outer##f : 1)
    if (flags & 0x4) D->lpf = at_curve(E->lpf ? E->lpf : &c1, nd, 1) * CONES(LPF);
    if (flags & 0x8) D->lpfr = at_curve(E->lpfr ? E->lpfr : &c2, nd, 1);
    if (flags & 0x10) D->reverb = at_curve(E->rev ? E->rev : &c3, nd, 1) * CONES(Reverb);
    if (flags & 0x20) {                                                                             /* DOPPLER */
        const vec w = { -u.x, -u.y, -u.z };                                                          /* emitter -> listener */
        D->ev = dot(E->vel, w); D->lv = dot(L->vel, w);
        const float mx = h->c * 0.99f, k = E->doppler;
        float a = D->lv * k, b = D->ev * k;
        a = a > mx ? mx : a < -mx ? -mx : a; b = b > mx ? mx : b < -mx ? -mx : b;
        D->doppler = dist > 1e-6f ? (h->c - a) / (h->c - b) : 1;
    }
    if (flags & 0x40) D->angle = ea;
}
