/*
 * fx.c - the two effects XAudio2 comes with, as XAPOs: the volume meter
 * (CreateAudioVolumeMeter: peak and RMS levels) and the reverb
 * (CreateAudioReverb): four damped comb filters and two all-pass filters per
 * output channel with the decay time, gains and wet/dry mix of
 * XAUDIO2FX_REVERB_PARAMETERS. It is a plausible room, not a copy of
 * Microsoft's sound; the other parameters are kept but have no effect.
 */
#include "xa2.h"

#define COMBS 4
#define RATE_MAX 200000
typedef struct { float *d; u32 n, at; float lp; } line_t;
typedef struct fx {
    const void *vtbl, *pvtbl;
    volatile u32 refs;
    int reverb;
    u32 ch, outch, rate;
    float peak[MAXCH], rms[MAXCH];
    u8 par[64]; u32 npar;                           /* the reverb's parameters as the program gave them (56 or, since 2.9, 57 bytes) */
    float wet, gain, fb[COMBS], damp;
    float *mem; line_t comb[MAXCH][COMBS], ap[MAXCH][2], pre;
} fx;
#define FROM_P(p) ((fx *)((u8 *)(p) - __builtin_offsetof(fx, pvtbl)))

static void lines(fx *f)
{   /* delay lengths in 1/100000 s, a little different for every channel */
    static const u16 cl[COMBS] = { 2970, 3710, 4110, 4370 }, al[2] = { 500, 170 };
    if (f->mem) proc_free(f->mem);
    const u32 per = f->rate / 4;                       /* room for all lines of a channel */
    f->mem = proc_alloc(((size_t)per * f->outch + f->rate / 2) * 4);
    if (!f->mem) return;
    memset(f->mem, 0, ((size_t)per * f->outch + f->rate / 2) * 4);
    float *m = f->mem;
    for (u32 c = 0; c < f->outch; c++) {
        m = f->mem + (size_t)per * c;
        for (int i = 0; i < COMBS; i++) { line_t *l = &f->comb[c][i]; l->n = (u32)((u64)(cl[i] + 37 * c) * f->rate / 100000) + 1; l->d = m; m += l->n; l->at = 0; l->lp = 0; }
        for (int i = 0; i < 2; i++) { line_t *l = &f->ap[c][i]; l->n = (u32)((u64)(al[i] + 11 * c) * f->rate / 100000) + 1; l->d = m; m += l->n; l->at = 0; }
    }
    f->pre.d = f->mem + (size_t)per * f->outch; f->pre.at = 0; f->pre.n = 1;
}
static void params(fx *f)
{
    float v[8]; u32 refl;
    const u32 o = f->npar >= 57 ? 21 : 20;             /* 2.9 has a SideDelay byte more */
    memcpy(&f->wet, f->par, 4); memcpy(&refl, f->par + 4, 4); memcpy(v, f->par + o, 32);
    f->wet = f->wet >= 0 && f->wet <= 100 ? f->wet / 100 : 1;
    const float decay = v[5] >= 0.1f && v[5] <= 60 ? v[5] : 1, gain = v[4] >= -100 && v[4] <= 20 ? v[4] : 0, room = v[1] >= -100 && v[1] <= 0 ? v[1] : 0;
    f->gain = m_db_to_lin(gain + room) * 0.35f;
    f->damp = 0.25f;
    for (int i = 0; i < COMBS; i++) f->fb[i] = f->rate ? (float)m_pow10(-3.0 * f->comb[0][i].n / f->rate / decay) : 0;
    u32 pre = (refl > 300 ? 300 : refl) + (f->par[8] > 85 ? 85 : f->par[8]);
    f->pre.n = (u32)((u64)pre * f->rate / 1000) + 1;
    if (f->pre.n > f->rate / 2) f->pre.n = f->rate / 2 ? f->rate / 2 : 1;
    if (f->pre.at >= f->pre.n) f->pre.at = 0;
}

static HRESULT qi(fx *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IXAPO_) || guid_eq(iid, &IID_IXAPO27_)) *out = f;
    else if (guid_eq(iid, &IID_IXAPOParameters_) || guid_eq(iid, &IID_IXAPO27Parameters_)) *out = &f->pvtbl;
    else { *out = NULL; return E_NOINTERFACE; }
    m_inc(&f->refs);
    return S_OK;
}
static u32 rel(fx *f) { u32 n = m_dec(&f->refs); if (!n) { if (f->mem) proc_free(f->mem); proc_free(f); } return n; }
static HRESULT WINAPI x_qi(fx *f, const IID *iid, void **out) { return qi(f, iid, out); }
static u32 WINAPI x_addref(fx *f) { return m_inc(&f->refs); }
static u32 WINAPI x_release(fx *f) { return rel(f); }
static HRESULT WINAPI x_props(fx *f, void **out) { (void)f; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI x_fmt(fx *f, const WAVEFORMATEX_ *o, const WAVEFORMATEX_ *w, WAVEFORMATEX_ **s) { (void)f; (void)o; if (s) *s = NULL; return w && w->wBitsPerSample == 32 ? S_OK : E_FORMAT_; }
static HRESULT WINAPI x_init(fx *f, const void *d, u32 n) { (void)f; (void)d; (void)n; return S_OK; }
static void WINAPI x_reset(fx *f) { if (f->reverb && f->rate) { lines(f); params(f); } }
static HRESULT WINAPI x_lock(fx *f, u32 ni, const XAPO_LOCK *in, u32 no, const XAPO_LOCK *out)
{
    if (ni != 1 || no != 1 || !in || !out || !in->pFormat || !out->pFormat) return E_INVALIDARG;
    f->ch = in->pFormat->nChannels; f->outch = out->pFormat->nChannels; f->rate = in->pFormat->nSamplesPerSec;
    if (!f->ch || f->ch > MAXCH || !f->outch || f->outch > MAXCH || f->rate < 1000 || f->rate > RATE_MAX) return E_INVALIDARG;
    if (!f->reverb) return f->ch == f->outch ? S_OK : E_INVALIDARG;
    lines(f);
    if (!f->mem) return E_OUTOFMEMORY;
    params(f);
    return S_OK;
}
static void WINAPI x_unlock(fx *f) { (void)f; }
static void WINAPI x_process(fx *f, u32 ni, const XAPO_BUF *in, u32 no, XAPO_BUF *out, BOOL on)
{
    (void)ni; (void)no;
    const u32 n = in->ValidFrameCount, ch = f->ch, oc = f->outch;
    const float *x = in->pBuffer;
    float *y = out->pBuffer;
    out->ValidFrameCount = n; out->BufferFlags = in->BufferFlags;
    if (!f->reverb) {
        for (u32 c = 0; c < ch; c++) {
            float p = 0, s = 0;
            for (u32 i = 0; i < n && in->BufferFlags; i++) { float v = x[i * ch + c]; s += v * v; if (v < 0) v = -v; if (v > p) p = v; }
            f->peak[c] = p; f->rms[c] = n ? (float)__builtin_sqrtf(s / (float)n) : 0;
        }
        if (y != x) memcpy(y, x, (size_t)n * ch * 4);
        return;
    }
    const float wet = on && f->mem ? f->wet : 0, dry = 1 - wet;
    for (u32 i = 0; i < n; i++, x += ch, y += oc) {
        float in1[MAXCH], mono = 0;
        for (u32 c = 0; c < ch; c++) { in1[c] = x[c]; mono += x[c]; }
        mono /= (float)ch;
        if (f->mem) { float *p = &f->pre.d[f->pre.at]; float t = *p; *p = mono + 1e-20f; mono = t; if (++f->pre.at >= f->pre.n) f->pre.at = 0; }
        for (u32 c = 0; c < oc; c++) {
            float r = 0;
            if (f->mem) {
                for (int k = 0; k < COMBS; k++) {
                    line_t *l = &f->comb[c][k];
                    const float o = l->d[l->at];
                    l->lp = o + (l->lp - o) * f->damp;
                    l->d[l->at] = mono + l->lp * f->fb[k];
                    if (++l->at >= l->n) l->at = 0;
                    r += o;
                }
                for (int k = 0; k < 2; k++) {
                    line_t *l = &f->ap[c][k];
                    const float o = l->d[l->at], v = r + o * 0.5f;
                    l->d[l->at] = v; r = o - v * 0.5f;
                    if (++l->at >= l->n) l->at = 0;
                }
            }
            y[c] = in1[c < ch ? c : ch - 1] * dry + r * f->gain * wet;
        }
    }
    if (f->mem) out->BufferFlags = 1;                                          /* the tail goes on */
}
static u32 WINAPI x_calc(fx *f, u32 n) { (void)f; return n; }
static const void *const x_vtbl[] = { x_qi, x_addref, x_release, x_props, x_fmt, x_fmt, x_init, x_reset, x_lock, x_unlock, x_process, x_calc, x_calc };

static HRESULT WINAPI p_qi(void *p, const IID *iid, void **out) { return qi(FROM_P(p), iid, out); }
static u32 WINAPI p_addref(void *p) { return m_inc(&FROM_P(p)->refs); }
static u32 WINAPI p_release(void *p) { return rel(FROM_P(p)); }
static void WINAPI p_set(void *p, const void *d, u32 n)
{
    fx *f = FROM_P(p);
    if (!f->reverb || !d || (n != 52 && n != 56 && n != 57)) return;
    memset(f->par, 0, sizeof f->par);
    memcpy(f->par, d, n); f->npar = n;
    params(f);
}
static void WINAPI p_get(void *p, void *d, u32 n)
{
    fx *f = FROM_P(p);
    if (!d) return;
    if (f->reverb) { memcpy(d, f->par, n < sizeof f->par ? n : sizeof f->par); return; }
#pragma pack(push, 1)
    typedef struct { float *peak, *rms; u32 ch; } levels;                           /* XAUDIO2FX_VOLUMEMETER_LEVELS */
#pragma pack(pop)
    if (n != sizeof(levels)) return;
    levels *l = d;
    for (u32 c = 0; c < l->ch; c++) { if (l->peak) l->peak[c] = c < f->ch ? f->peak[c] : 0; if (l->rms) l->rms[c] = c < f->ch ? f->rms[c] : 0; }
}
static const void *const p_vtbl[] = { p_qi, p_addref, p_release, p_set, p_get };

HRESULT xa_create_effect(int reverb, IUnknown **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    fx *f = proc_alloc(sizeof *f);
    if (!f) return E_OUTOFMEMORY;
    memset(f, 0, sizeof *f);
    f->vtbl = x_vtbl; f->pvtbl = p_vtbl; f->refs = 1; f->reverb = reverb;
    /* the defaults of xaudio2fx.h: 100% wet, 5 ms reflections and reverb delay, decay 1 s, gains 0 dB */
    static const float d[8] = { 5000, 0, 0, 0, 0, 1, 100, 100 };
    static const u8 b[12] = { 5, 5, 6, 6, 27, 27, 8, 8, 8, 4, 8, 4 };
    const float wet = 100; const u32 refl = 5;
    memcpy(f->par, &wet, 4); memcpy(f->par + 4, &refl, 4); memcpy(f->par + 8, b, 12); memcpy(f->par + 20, d, 32);
    f->npar = 56;
    *out = (IUnknown *)f;
    return S_OK;
}
