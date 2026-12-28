/*
 * xaudio2.c - XAudio2 (xaudio2_9.dll, xaudio2_8.dll, and XAudio2 2.4-2.7
 * through CoCreateInstance) inside portals.dll.
 *
 * The graph: source voices -> submix voices (in order of their processing
 * stage) -> the mastering voice. One engine thread per IXAudio2 object works
 * in quanta of 10 ms: it asks every running source voice's queue for as many
 * samples as the frequency ratio needs, converts them to float, resamples
 * (4-point Hermite interpolation), filters, applies effects, volumes and the
 * output matrices (changes are ramped over one quantum, so that they do not
 * click) and adds the result to the destination voices; the mastering voice
 * becomes one float stream of the kernel mixer (../../winmm/wave_abi.h), kept
 * about 50 ms ahead.
 *
 * Source formats: PCM 8/16/24/32-bit, 32-bit float, Microsoft ADPCM; not
 * xWMA and XMA. Buffers: play and loop regions, loop counts, end of stream.
 * Operation sets are recorded and applied by CommitChanges. Effects: any
 * XAPO (IXAPO / IXAPOParameters) with float data; fx.c has the volume meter
 * and a simple reverb.
 *
 * Locks: 'lk' guards the data and is never held while a callback runs;
 * 'pass' is held by the engine thread for a whole pass, so that DestroyVoice,
 * StopEngine and UnregisterForCallbacks return when no callback can come any
 * more (called from a callback they do not wait).
 */
#include "xa2.h"
#include "../../winmm/wave_abi.h"

USER_SYSCALL(XaSndOpen, 0x1C00);
USER_SYSCALL(XaSndWrite, 0x1C01);
USER_SYSCALL(XaSndPos, 0x1C03);
USER_SYSCALL(XaSndCtl, 0x1C05);
USER_SYSCALL(XaSndInfo, 0x1C06);

#define LEAD_QUANTA 5
#define MAXQ 2000                                   /* frames in a quantum at 200 kHz */
#define CACHE 256
enum { V_SOURCE, V_SUBMIX, V_MASTER };
enum { F_U8 = 1, F_S16, F_S24, F_S32, F_FLOAT, F_ADPCM };

/* ---- interfaces the program implements ---- */
typedef struct { const void *const *v; } cbobj;
typedef void (WINAPI *cb0)(void *);
typedef void (WINAPI *cb_ctx)(void *, void *);
typedef void (WINAPI *cb_u32)(void *, u32);
enum { CB_PASSSTART, CB_PASSEND, CB_STREAMEND, CB_BUFSTART, CB_BUFEND, CB_LOOPEND, CB_ERROR };

typedef struct { XBUFFER b; u32 end, loop_begin, loop_end, loops, pos; int begun; } qbuf;
typedef struct { float l[MAXCH], b[MAXCH]; } fstate;
typedef struct {
    voice *dst; u32 flags;
    float m[MAXCH * MAXCH], prev[MAXCH * MAXCH]; int have_prev;      /* [destination * source channels + source] */
    XFILTER f; fstate fs;
} send_t;
typedef struct { ixapo *x; ixapop *p; int on; u32 in, out; } fx_t;
typedef struct engine engine;
struct voice {
    const void *vtbl;
    engine *e;
    voice *next;
    int type, dead;
    u32 flags, ch, rate, outch, stage;
    float vol, chvol[MAXCH];
    send_t *s; u32 nsend;
    XFILTER f; fstate fs;
    fx_t *fx; u32 nfx;
    float *mix;                                     /* submix, master: input accumulator of a quantum */
    float last[MAXCH];                              /* submix: the last frame, for rate conversion */
    float gprev[MAXCH]; int have_gprev;             /* master: ramp */
    /* source voices */
    cbobj *cb;
    int fmt, running;
    u32 block, spb, bytes;                          /* ADPCM block and samples in it; bytes per sample */
    float ratio, maxratio;
    qbuf q[MAXBUFFERS]; u32 head, nq;
    u64 played;
    float *cache; u32 cpos, cn;
    float hist[4][MAXCH]; double frac; int quiet;   /* quiet: frames of silence in hist */
    s16 *adpcm; const u8 *adpcm_at;
};
typedef struct { voice *v; int kind; void *ctx; } event;
typedef struct { u32 set; int kind; voice *v, *dst; u32 a, b; XFILTER f; float *data; u32 n; } op;
enum { OP_START, OP_STOP, OP_EXITLOOP, OP_RATIO, OP_VOLUME, OP_CHVOL, OP_MATRIX, OP_FILTER, OP_OUTFILTER, OP_FXON, OP_FXPARAM };
struct engine {
    const void *vtbl;
    volatile u32 refs;
    int v27, stopped;
    ulock_t lk, pass;
    voice *voices, *master;
    u64 q;                                          /* quantum number */
    u64 h; HANDLE ev, thread; volatile u32 quit; u32 tid;
    u64 written;
    cbobj *cbs[8];
    event *evs; u32 nev, capev;
    op *ops; u32 nop, capop;
    float *a, *b;                                   /* scratch: MAXQ * MAXCH */
    u32 glitches; u32 last_under;
};

static u32 frames_of(const engine *e, u32 rate) { return (u32)((e->q + 1) * rate / 100 - e->q * rate / 100); }
static void add_event(voice *v, int kind, void *ctx)
{
    engine *e = v->e;
    if (!v->cb) return;
    if (e->nev == e->capev) {
        u32 n = e->capev ? e->capev * 2 : 64;
        event *t = proc_realloc(e->evs, n * sizeof *t);
        if (!t) return;
        e->evs = t; e->capev = n;
    }
    e->evs[e->nev++] = (event){ v, kind, ctx };
}

/* ==== source data ============================================================================= */
static const s16 ad_c1[7] = { 256, 512, 0, 192, 240, 460, 392 }, ad_c2[7] = { 0, -256, 0, 64, 0, -208, -232 };
static void adpcm_block(voice *v, const u8 *p)                       /* one Microsoft ADPCM block into v->adpcm */
{
    static const s16 adapt[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
    const u32 ch = v->ch;
    s32 c1[2], c2[2], dl[2], s1[2], s2[2];
    s16 *o = v->adpcm;
    for (u32 c = 0; c < ch; c++) { u32 k = p[c] > 6 ? 6 : p[c]; c1[c] = ad_c1[k]; c2[c] = ad_c2[k]; }
    p += ch;
#define LE16(q) ((s16)((q)[0] | (q)[1] << 8))
    for (u32 c = 0; c < ch; c++) { dl[c] = LE16(p + 2 * c); s1[c] = LE16(p + 2 * ch + 2 * c); s2[c] = LE16(p + 4 * ch + 2 * c); }
#undef LE16
    p += 6 * ch;
    for (u32 c = 0; c < ch; c++) { o[c] = (s16)s2[c]; o[ch + c] = (s16)s1[c]; }
    const u32 n = (v->spb - 2) * ch;
    for (u32 i = 0; i < n; i++) {
        u32 c = i % ch, nb = i & 1 ? p[i >> 1] & 15 : p[i >> 1] >> 4;
        s32 x = (s32)((u32)(s1[c] * c1[c]) + (u32)(s2[c] * c2[c])) / 256 + (s32)(nb & 8 ? (s32)nb - 16 : (s32)nb) * dl[c];
        x = x > 32767 ? 32767 : x < -32768 ? -32768 : x;
        s2[c] = s1[c]; s1[c] = x;
        o[2 * ch + i] = (s16)x;
        dl[c] = adapt[nb] * dl[c] / 256;
        if (dl[c] < 16) dl[c] = 16;
        if (dl[c] > 1 << 20) dl[c] = 1 << 20;
    }
}
static void decode(voice *v, const u8 *data, u32 pos, u32 n, float *o)
{
    const u32 ch = v->ch, cnt = n * ch;
    if (v->fmt == F_ADPCM) {
        for (u32 i = 0; i < n; i++) {
            const u8 *bl = data + (size_t)((pos + i) / v->spb) * v->block;
            if (bl != v->adpcm_at) { adpcm_block(v, bl); v->adpcm_at = bl; }
            const s16 *s = v->adpcm + (size_t)((pos + i) % v->spb) * ch;
            for (u32 c = 0; c < ch; c++) *o++ = (float)s[c] * (1.0f / 32768);
        }
        return;
    }
    const u8 *p = data + (size_t)pos * v->bytes * ch;
    switch (v->fmt) {
    case F_U8: for (u32 i = 0; i < cnt; i++) o[i] = (float)((int)p[i] - 128) * (1.0f / 128); break;
    case F_S16: for (u32 i = 0; i < cnt; i++) { s16 s; memcpy(&s, p + 2 * (size_t)i, 2); o[i] = (float)s * (1.0f / 32768); } break;
    case F_S24: for (u32 i = 0; i < cnt; i++, p += 3) o[i] = (float)((s32)((u32)p[0] << 8 | (u32)p[1] << 16 | (u32)p[2] << 24) >> 8) * (1.0f / 8388608); break;
    case F_S32: for (u32 i = 0; i < cnt; i++) { s32 s; memcpy(&s, p + 4 * (size_t)i, 4); o[i] = (float)s * (1.0f / 2147483648.0f); } break;
    default: memcpy(o, p, (size_t)cnt * 4);
    }
}
static void pop_buffer(voice *v)
{
    qbuf *b = &v->q[v->head];
    add_event(v, CB_BUFEND, b->b.pContext);
    if (b->b.Flags & END_OF_STREAM) { add_event(v, CB_STREAMEND, NULL); v->played = 0; }
    v->head = (v->head + 1) % MAXBUFFERS;
    v->nq--;
}
/* the next frames of the queue into the cache; 0 if it is empty */
static u32 refill(voice *v)
{
    v->cpos = v->cn = 0;
    while (v->nq) {
        qbuf *b = &v->q[v->head];
        if (!b->begun) { b->begun = 1; add_event(v, CB_BUFSTART, b->b.pContext); }
        u32 end = b->loops ? b->loop_end : b->end;
        if (b->pos >= end) {
            if (b->loops) {
                if (b->loops != LOOP_INFINITE) b->loops--;
                b->pos = b->loop_begin;
                add_event(v, CB_LOOPEND, b->b.pContext);
                continue;
            }
            pop_buffer(v);
            continue;
        }
        u32 n = end - b->pos < CACHE ? end - b->pos : CACHE;
        decode(v, b->b.pAudioData, b->pos, n, v->cache);
        b->pos += n;
        return v->cn = n;
    }
    return 0;
}

/* n frames at the destination's rate into o (v->ch channels); returns 0 if all of it is silence */
static int source_pull(voice *v, u32 dst_rate, u32 n, float *o)
{
    const u32 ch = v->ch;
    const double step = v->flags & VOICE_NOSRC ? 1.0 : (double)v->rate * (v->flags & VOICE_NOPITCH ? 1.0 : (double)v->ratio) / dst_rate;
    int sound = 0;
    for (u32 i = 0; i < n; i++, o += ch) {
        while (v->frac >= 1) {
            if (v->cpos == v->cn && !refill(v)) {                       /* starved: silence until there is data again */
                if (v->quiet < 4) { memmove(v->hist[0], v->hist[1], sizeof v->hist[0] * 3); memset(v->hist[3], 0, sizeof v->hist[3]); v->quiet++; }
                v->frac = v->quiet >= 4 ? 0 : v->frac - 1;
                if (v->quiet >= 4) break;
                continue;
            }
            memmove(v->hist[0], v->hist[1], sizeof v->hist[0] * 3);
            memcpy(v->hist[3], v->cache + (size_t)v->cpos++ * ch, ch * 4);
            v->played++; v->quiet = 0;
            v->frac -= 1;
        }
        if (v->quiet >= 4) { memset(o, 0, ch * 4); v->frac = 1; continue; }
        const float t = (float)v->frac;
        if (t == 0) memcpy(o, v->hist[1], ch * 4);
        else for (u32 c = 0; c < ch; c++) {                              /* Catmull-Rom between hist[1] and hist[2] */
            const float a = v->hist[0][c], b = v->hist[1][c], d = v->hist[2][c], e = v->hist[3][c];
            const float k1 = 0.5f * (d - a), k2 = a - 2.5f * b + 2 * d - 0.5f * e, k3 = 0.5f * (e - a) + 1.5f * (b - d);
            o[c] = ((k3 * t + k2) * t + k1) * t + b;
        }
        sound = 1;
        v->frac += step;
    }
    return sound;
}

/* ==== filter, effects, mixing ================================================================== */
static int transparent(const XFILTER *f) { return f->Type == 0 && f->Frequency >= 1.0f && f->OneOverQ >= 1.0f; }
static void filter(const XFILTER *f, fstate *s, float *x, u32 n, u32 ch)
{
    const float F = f->Frequency, Q = f->OneOverQ;
    for (u32 c = 0; c < ch; c++) {
        float l = s->l[c], b = s->b[c], *p = x + c;
        for (u32 i = 0; i < n; i++, p += ch) {
            if (f->Type >= 4) { l += F * (*p - l); *p = f->Type == 4 ? l : *p - l; continue; }      /* one pole */
            l += F * b;
            const float h = *p - l - Q * b;
            b += F * h;
            *p = f->Type == 0 ? l : f->Type == 1 ? b : f->Type == 2 ? h : l + h;
        }
        if (!(l > -1e10f && l < 1e10f && b > -1e10f && b < 1e10f)) l = b = 0;                           /* unstable parameters */
        s->l[c] = l > -1e-15f && l < 1e-15f ? 0 : l; s->b[c] = b > -1e-15f && b < 1e-15f ? 0 : b;
    }
}
/* the effect chain; the result is in *x (or the other scratch buffer), its channels are v->outch */
static float *effects(voice *v, float *x, float *tmp, u32 n, int *sound)
{
    for (u32 i = 0; i < v->nfx; i++) {
        fx_t *f = &v->fx[i];
        const int inplace = f->in == f->out;
        XAPO_BUF in = { x, *sound ? 1 : 0, n }, out = { inplace ? x : tmp, *sound ? 1 : 0, n };
        if (!*sound) memset(x, 0, (size_t)n * f->in * 4);
        if (!inplace) memset(tmp, 0, (size_t)n * f->out * 4);
        f->x->v->process(f->x, 1, &in, 1, &out, f->on);
        if (out.BufferFlags) *sound = 1;
        if (!inplace) { float *t = x; x = tmp; tmp = t; }
    }
    return x;
}
/* add src (sc channels, n frames) to a destination voice through the matrix of a send */
static void mix_send(voice *v, send_t *s, const float *x, u32 n, u32 n0, int sound)
{
    voice *d = s->dst;
    const u32 sc = v->outch, dc = d->ch;
    float want[MAXCH * MAXCH];
    int any = 0;
    for (u32 o = 0; o < dc; o++) for (u32 i = 0; i < sc; i++) {
        float g = s->m[o * sc + i] * v->vol * v->chvol[i];
        want[o * sc + i] = g;
        if (!s->have_prev) s->prev[o * sc + i] = g;
        any |= g != 0 || s->prev[o * sc + i] != 0;
    }
    s->have_prev = 1;
    if (sound && any) {
        for (u32 o = 0; o < dc; o++) for (u32 i = 0; i < sc; i++) {
            const float g0 = s->prev[o * sc + i], g1 = want[o * sc + i];
            if (g0 == 0 && g1 == 0) continue;
            float *m = d->mix + o;
            const float *p = x + i;
            if (n0 != n) {                                             /* a submix at another rate: linear interpolation */
                for (u32 k = 0; k < n; k++, m += dc) {
                    const float at = (float)k * (float)n0 / (float)n;
                    const u32 j = (u32)at;
                    const float a = j ? p[(j - 1) * sc] : v->last[i], b = p[j * sc];
                    *m += (a + (b - a) * (at - (float)j)) * (g0 + (g1 - g0) * (float)k / (float)n);
                }
            } else if (g0 == g1) for (u32 k = 0; k < n; k++, p += sc, m += dc) *m += *p * g1;
            else { const float st = (g1 - g0) / (float)n; float g = g0; for (u32 k = 0; k < n; k++, p += sc, m += dc) { g += st; *m += *p * g; } }
        }
    }
    memcpy(s->prev, want, sizeof(float) * dc * sc);
}
/* filter, effects, sends of a voice whose n frames are in x */
static void voice_out(voice *v, float *x, u32 n, int sound)
{
    engine *e = v->e;
    if ((v->flags & VOICE_USEFILTER) && !transparent(&v->f) && (sound || v->type != V_SOURCE)) filter(&v->f, &v->fs, x, n, v->ch);
    float *tmp = x == e->a ? e->b : e->a;
    x = effects(v, x, tmp, n, &sound);
    for (u32 i = 0; i < v->nsend; i++) {
        send_t *s = &v->s[i];
        const u32 dn = frames_of(e, s->dst->rate);
        const float *y = x;
        if ((s->flags & SEND_USEFILTER) && !transparent(&s->f)) {
            float *t = x == e->a ? e->b : e->a;
            memcpy(t, x, (size_t)n * v->outch * 4);
            filter(&s->f, &s->fs, t, n, v->outch);
            y = t;
        }
        mix_send(v, s, y, v->type == V_SOURCE ? n : dn, n, sound);
    }
    if (v->type == V_SUBMIX) memcpy(v->last, x + (size_t)(n - 1) * v->outch, v->outch * 4);
}

/* one quantum of the whole graph into e->a (lock held) */
static void quantum(engine *e)
{
    voice *m = e->master;
    for (voice *v = e->voices; v; v = v->next) if (v->type != V_SOURCE && v->mix) memset(v->mix, 0, (size_t)frames_of(e, v->rate) * v->ch * 4);
    for (voice *v = e->voices; v; v = v->next) {
        if (v->type != V_SOURCE || v->dead || !v->running) continue;
        if (!v->nq && v->cpos == v->cn && v->quiet >= 4 && !v->nfx) { continue; }
        const u32 rate = v->nsend ? v->s[0].dst->rate : m->rate, n = frames_of(e, rate);
        int sound = source_pull(v, rate, n, e->a);
        voice_out(v, e->a, n, sound);
    }
    /* submixes by processing stage */
    u32 stage = 0;
    for (;;) {
        u32 next = 0xFFFFFFFFu;
        for (voice *v = e->voices; v; v = v->next) {
            if (v->type != V_SUBMIX) continue;
            if (v->stage == stage) { const u32 n = frames_of(e, v->rate); memcpy(e->a, v->mix, (size_t)n * v->ch * 4); voice_out(v, e->a, n, 1); }
            else if (v->stage > stage && v->stage < next) next = v->stage;
        }
        if (next == 0xFFFFFFFFu) break;
        stage = next;
    }
    /* the mastering voice */
    const u32 n = frames_of(e, m->rate);
    int sound = 1;
    float *x = m->mix;
    if ((m->flags & VOICE_USEFILTER) && !transparent(&m->f)) filter(&m->f, &m->fs, x, n, m->ch);
    memcpy(e->a, x, (size_t)n * m->ch * 4);
    x = effects(m, e->a, e->b, n, &sound);
    for (u32 c = 0; c < m->ch; c++) {
        const float g1 = m->vol * m->chvol[c], g0 = m->have_gprev ? m->gprev[c] : g1, st = (g1 - g0) / (float)n;
        float g = g0;
        for (u32 i = 0; i < n; i++) { g += st; x[i * m->ch + c] *= st == 0 ? g1 : g; }
        m->gprev[c] = g1;
    }
    m->have_gprev = 1;
    if (x != e->a) memcpy(e->a, x, (size_t)n * m->ch * 4);
    e->q++;
}

/* ==== the engine thread ======================================================================== */
static void free_voice(voice *v)
{
    for (u32 i = 0; i < v->nfx; i++) { if (v->fx[i].x) { v->fx[i].x->v->unlock(v->fx[i].x); v->fx[i].x->v->release(v->fx[i].x); } if (v->fx[i].p) v->fx[i].p->v->release(v->fx[i].p); }
    if (v->fx) proc_free(v->fx);
    if (v->s) proc_free(v->s);
    if (v->mix) proc_free(v->mix);
    if (v->cache) proc_free(v->cache);
    if (v->adpcm) proc_free(v->adpcm);
    proc_free(v);
}
static void reap(engine *e)                                             /* voices destroyed from a callback */
{
    ulock(&e->lk);
    voice *dead = NULL;
    for (voice **p = &e->voices; *p; ) if ((*p)->dead) { voice *v = *p; *p = v->next; v->next = dead; dead = v; } else p = &(*p)->next;
    uunlock(&e->lk);
    while (dead) { voice *v = dead; dead = v->next; free_voice(v); }
}
static void do_pass(engine *e)
{
    voice *hot[256];
    u32 nh = 0;
    for (int i = 0; i < 8; i++) if (e->cbs[i]) ((cb0)e->cbs[i]->v[0])(e->cbs[i]);
    /* OnVoiceProcessingPassStart: how many bytes this pass still needs */
    ulock(&e->lk);
    u32 need[256];
    for (voice *v = e->voices; v && nh < 256; v = v->next) {
        if (v->type != V_SOURCE || !v->running || !v->cb || v->dead) continue;
        const u32 rate = v->nsend ? v->s[0].dst->rate : e->master->rate;
        u64 want = (u64)((double)frames_of(e, rate) * v->rate * v->ratio / rate) + 4, have = v->cn - v->cpos;
        for (u32 i = 0; i < v->nq && have < want; i++) { qbuf *b = &v->q[(v->head + i) % MAXBUFFERS]; have = b->loops ? want : have + (b->end > b->pos ? b->end - b->pos : 0); }
        u64 miss = want > have ? want - have : 0;
        need[nh] = v->fmt == F_ADPCM ? (u32)((miss + v->spb - 1) / v->spb * v->block) : (u32)(miss * v->ch * v->bytes);
        hot[nh++] = v;
    }
    uunlock(&e->lk);
    for (u32 i = 0; i < nh; i++) if (!hot[i]->dead) ((cb_u32)hot[i]->cb->v[CB_PASSSTART])(hot[i]->cb, need[i]);
    ulock(&e->lk);
    const u32 n = frames_of(e, e->master->rate), ch = e->master->ch;
    quantum(e);
    event *ev = e->evs;
    const u32 nev = e->nev;
    e->evs = NULL; e->nev = e->capev = 0;
    uunlock(&e->lk);
    u64 w = KCALL(XaSndWrite, e->h, KA(e->a), KA(n) * ch * 4, 100, 0, 0);
    if (w != (u64)-1) e->written += w;
    for (u32 i = 0; i < nev; i++) {
        voice *v = ev[i].v;
        if (v->dead) continue;
        if (ev[i].kind == CB_STREAMEND) ((cb0)v->cb->v[CB_STREAMEND])(v->cb);
        else ((cb_ctx)v->cb->v[ev[i].kind])(v->cb, ev[i].ctx);
    }
    if (ev) proc_free(ev);
    for (u32 i = 0; i < nh; i++) if (!hot[i]->dead) ((cb0)hot[i]->cb->v[CB_PASSEND])(hot[i]->cb);
    for (int i = 0; i < 8; i++) if (e->cbs[i]) ((cb0)e->cbs[i]->v[1])(e->cbs[i]);
    reap(e);
}
static u32 WINAPI engine_thread(void *arg)
{
    engine *e = arg;
    e->tid = current_tid_u();
    const u64 lead = (u64)e->master->rate / 100 * LEAD_QUANTA * e->master->ch * 4;
    while (!e->quit) {
        snd_pos p;
        memset(&p, 0, sizeof p);
        KCALL(XaSndPos, e->h, KA(&p), 0, 0, 0, 0);
        if (p.underruns != e->last_under) { e->last_under = p.underruns; e->glitches++; }
        if (e->stopped || e->written >= p.consumed + lead) { m_wait(e->ev, 10); continue; }
        ulock(&e->pass);
        if (!e->stopped && !e->quit && e->master) do_pass(e);
        uunlock(&e->pass);
    }
    return 0;
}
static int on_engine_thread(engine *e) { return e->thread && current_tid_u() == e->tid; }

/* ==== operation sets =========================================================================== */
static send_t *find_send(voice *v, voice *dst)
{
    if (!dst) return v->nsend == 1 ? &v->s[0] : NULL;
    for (u32 i = 0; i < v->nsend; i++) if (v->s[i].dst == dst) return &v->s[i];
    return NULL;
}
static void apply(op *o)                                                 /* lock held */
{
    voice *v = o->v;
    send_t *s;
    switch (o->kind) {
    case OP_START: v->running = 1; break;
    case OP_STOP: v->running = 0; break;
    case OP_EXITLOOP: if (v->nq) v->q[v->head].loops = 0; break;
    case OP_RATIO: v->ratio = o->data[0]; break;
    case OP_VOLUME: v->vol = o->data[0]; break;
    case OP_CHVOL: memcpy(v->chvol, o->data, o->n * 4); break;
    case OP_MATRIX: if ((s = find_send(v, o->dst)) && o->a == v->outch && o->b == s->dst->ch) memcpy(s->m, o->data, o->n * 4); break;
    case OP_FILTER: v->f = o->f; break;
    case OP_OUTFILTER: if ((s = find_send(v, o->dst))) s->f = o->f; break;
    case OP_FXON: if (o->a < v->nfx) v->fx[o->a].on = (int)o->b; break;
    case OP_FXPARAM: if (o->a < v->nfx && v->fx[o->a].p) v->fx[o->a].p->v->set(v->fx[o->a].p, o->data, o->b); break;
    }
}
/* do it now (set 0) or remember it for CommitChanges */
static HRESULT submit(op o, const void *data, u32 bytes)
{
    engine *e = o.v->e;
    if (o.v->dead) return XAUDIO2_E_INVALID_CALL;
    if (o.set == 0xFFFFFFFFu) return E_INVALIDARG;                          /* XAUDIO2_INVALID_OPSET */
    ulock(&e->lk);
    HRESULT hr = S_OK;
    if (!o.set) { o.data = (float *)data; apply(&o); }
    else {
        if (e->nop == e->capop) {
            u32 n = e->capop ? e->capop * 2 : 32;
            op *t = proc_realloc(e->ops, n * sizeof *t);
            if (t) { e->ops = t; e->capop = n; } else hr = E_OUTOFMEMORY;
        }
        o.data = NULL;
        if (hr == S_OK && bytes) { if ((o.data = proc_alloc(bytes))) memcpy(o.data, data, bytes); else hr = E_OUTOFMEMORY; }
        if (hr == S_OK) e->ops[e->nop++] = o;
    }
    uunlock(&e->lk);
    return hr;
}
static void commit(engine *e, u32 set)                                       /* 0: all */
{
    ulock(&e->lk);
    u32 k = 0;
    for (u32 i = 0; i < e->nop; i++) {
        op *o = &e->ops[i];
        if (set && o->set != set) { e->ops[k++] = *o; continue; }
        if (!o->v->dead) apply(o);
        if (o->data) proc_free(o->data);
    }
    e->nop = k;
    uunlock(&e->lk);
}
static void drop_ops(engine *e, voice *v)                                    /* lock held */
{
    u32 k = 0;
    for (u32 i = 0; i < e->nop; i++) { if (e->ops[i].v == v || e->ops[i].dst == v) { if (e->ops[i].data) proc_free(e->ops[i].data); } else e->ops[k++] = e->ops[i]; }
    e->nop = k;
}

/* ==== voices: common methods =================================================================== */
static void default_matrix(float *m, u32 sc, u32 dc)
{
    memset(m, 0, sizeof(float) * MAXCH * MAXCH);
#define M(d, s) m[(d) * sc + (s)]
    if (sc == dc) { for (u32 i = 0; i < sc; i++) M(i, i) = 1; return; }
    if (sc == 1) { for (u32 d = 0; d < dc && d < 2; d++) M(d, 0) = 1; return; }         /* mono: front left and right */
    if (dc == 1) { for (u32 s = 0; s < sc; s++) M(0, s) = sc > 3 && s == 3 ? 0 : 1.0f / (float)(sc > 3 ? sc - 1 : sc); return; }
    if (dc == 2 && sc >= 4) {                                                            /* quad, 5.1, 7.1 to stereo */
        const int lfe = sc >= 6;
        M(0, 0) = M(1, 1) = 1;
        if (lfe) M(0, 2) = M(1, 2) = 0.7071f;
        for (u32 s = lfe ? 4 : 2; s < sc; s++) M(s & 1, s) = 0.7071f;
        return;
    }
    for (u32 i = 0; i < sc && i < dc; i++) M(i, i) = 1;
#undef M
}
static HRESULT set_sends(voice *v, const XSENDS *l)
{
    engine *e = v->e;
    if (v->type == V_MASTER) return XAUDIO2_E_INVALID_CALL;
    XSEND def = { 0, e->master };
    u32 n = l ? l->SendCount : 1;
    const XSEND *p = l ? l->pSends : &def;
    if (n > MAXSENDS || (n && !p)) return E_INVALIDARG;
    if (!l && !e->master) return XAUDIO2_E_INVALID_CALL;
    send_t *s = n ? proc_alloc(sizeof *s * n) : NULL;
    if (n && !s) return E_OUTOFMEMORY;
    ulock(&e->lk);
    HRESULT hr = S_OK;
    for (u32 i = 0; i < n; i++) {
        memset(&s[i], 0, sizeof s[i]);
        voice *d = p[i].pOutputVoice;
        if (!d || d->type == V_SOURCE || d->e != e || d->dead || d == v || (d->type == V_SUBMIX && v->type == V_SUBMIX && d->stage <= v->stage) ||
            (i && d->rate != s[0].dst->rate)) { hr = XAUDIO2_E_INVALID_CALL; break; }
        s[i].dst = d; s[i].flags = p[i].Flags; s[i].f = (XFILTER){ 0, 1, 1 };
        default_matrix(s[i].m, v->outch, d->ch);
        send_t *o = v->nsend ? find_send(v, d) : NULL;                                   /* a send that stays keeps its levels */
        if (o) { memcpy(s[i].m, o->m, sizeof o->m); memcpy(s[i].prev, o->prev, sizeof o->prev); s[i].have_prev = o->have_prev; s[i].f = o->f; }
    }
    if (hr == S_OK) { send_t *t = v->s; v->s = s; v->nsend = n; s = t; }
    uunlock(&e->lk);
    if (s) proc_free(s);
    return hr;
}
static void free_chain(fx_t *f, u32 n)
{
    for (u32 i = 0; i < n; i++) { if (f[i].x) { f[i].x->v->unlock(f[i].x); f[i].x->v->release(f[i].x); } if (f[i].p) f[i].p->v->release(f[i].p); }
    if (f) proc_free(f);
}
static HRESULT set_chain(voice *v, const XCHAIN *c)
{
    engine *e = v->e;
    u32 n = c ? c->EffectCount : 0, ch = v->ch;
    if (n > 16 || (n && !c->pEffectDescriptors)) return E_INVALIDARG;
    fx_t *f = NULL;
    if (n) {
        if (!(f = proc_alloc(sizeof *f * n))) return E_OUTOFMEMORY;
        memset(f, 0, sizeof *f * n);
        const u32 rate = v->type == V_SOURCE && v->nsend ? v->s[0].dst->rate : v->type == V_SOURCE && e->master ? e->master->rate : v->rate;
        for (u32 i = 0; i < n; i++) {
            const XEFFECT *d = &c->pEffectDescriptors[i];
            HRESULT hr = E_INVALIDARG;
            if (d->pEffect && d->OutputChannels >= 1 && d->OutputChannels <= MAXCH) {
                f[i].in = ch; f[i].out = d->OutputChannels; f[i].on = d->InitialState != 0;
                hr = d->pEffect->lpVtbl->QueryInterface(d->pEffect, e->v27 ? &IID_IXAPO27_ : &IID_IXAPO_, (void **)&f[i].x);
                if (FAILED(hr)) hr = d->pEffect->lpVtbl->QueryInterface(d->pEffect, &IID_IXAPO_, (void **)&f[i].x);
                if (FAILED(hr)) f[i].x = NULL;
                else {
                    if (FAILED(d->pEffect->lpVtbl->QueryInterface(d->pEffect, e->v27 ? &IID_IXAPO27Parameters_ : &IID_IXAPOParameters_, (void **)&f[i].p)) &&
                        FAILED(d->pEffect->lpVtbl->QueryInterface(d->pEffect, &IID_IXAPOParameters_, (void **)&f[i].p))) f[i].p = NULL;
                    WAVEFORMATEX_ a = { 3, (u16)ch, rate, rate * ch * 4, (u16)(ch * 4), 32, 0 }, b = { 3, (u16)f[i].out, rate, rate * f[i].out * 4, (u16)(f[i].out * 4), 32, 0 };
                    XAPO_LOCK la = { &a, MAXQ }, lb = { &b, MAXQ };
                    hr = f[i].x->v->lock(f[i].x, 1, &la, 1, &lb);
                    if (FAILED(hr)) { f[i].x->v->release(f[i].x); f[i].x = NULL; }
                }
            }
            if (FAILED(hr)) { free_chain(f, n); return hr; }
            ch = d->OutputChannels;
        }
    }
    ulock(&e->lk);
    fx_t *old = v->fx;
    const u32 on = v->nfx;
    v->fx = f; v->nfx = n;
    if (ch != v->outch) {
        v->outch = ch;
        for (u32 i = 0; i < v->nsend; i++) { default_matrix(v->s[i].m, ch, v->s[i].dst->ch); v->s[i].have_prev = 0; }
    }
    uunlock(&e->lk);
    if (old) free_chain(old, on);
    return S_OK;
}

static void WINAPI v_details(voice *v, u32 *d)
{
    if (!d) return;
    const u32 fl = v->flags;
    *d++ = fl;
    if (!v->e->v27) *d++ = fl;                                                /* ActiveFlags: since 2.8 */
    d[0] = v->ch; d[1] = v->rate;
}
static HRESULT WINAPI v_setoutputs(voice *v, const XSENDS *l) { return set_sends(v, l); }
static HRESULT WINAPI v_setchain(voice *v, const XCHAIN *c) { return set_chain(v, c); }
static HRESULT WINAPI v_enable(voice *v, u32 i, u32 set) { return i < v->nfx ? submit((op){ .set = set, .kind = OP_FXON, .v = v, .a = i, .b = 1 }, NULL, 0) : XAUDIO2_E_INVALID_CALL; }
static HRESULT WINAPI v_disable(voice *v, u32 i, u32 set) { return i < v->nfx ? submit((op){ .set = set, .kind = OP_FXON, .v = v, .a = i, .b = 0 }, NULL, 0) : XAUDIO2_E_INVALID_CALL; }
static void WINAPI v_fxstate(voice *v, u32 i, BOOL *on) { if (on) *on = i < v->nfx && v->fx[i].on; }
static HRESULT WINAPI v_setfx(voice *v, u32 i, const void *p, u32 n, u32 set)
{
    if (i >= v->nfx || !v->fx[i].p) return XAUDIO2_E_INVALID_CALL;
    if (!p || !n || n > 65536) return E_INVALIDARG;
    return submit((op){ .set = set, .kind = OP_FXPARAM, .v = v, .a = i, .b = n }, p, n);
}
static HRESULT WINAPI v_getfx(voice *v, u32 i, void *p, u32 n)
{
    if (i >= v->nfx || !v->fx[i].p) return XAUDIO2_E_INVALID_CALL;
    if (!p || !n) return E_INVALIDARG;
    ulock(&v->e->lk); v->fx[i].p->v->get(v->fx[i].p, p, n); uunlock(&v->e->lk);
    return S_OK;
}
static int good_filter(const XFILTER *f) { return f && f->Type >= 0 && f->Type <= 5 && f->Frequency >= 0 && f->Frequency <= 1 && f->OneOverQ > 0 && f->OneOverQ <= 1.5f; }
static HRESULT WINAPI v_setfilter(voice *v, const XFILTER *f, u32 set)
{
    if (!(v->flags & VOICE_USEFILTER)) return XAUDIO2_E_INVALID_CALL;
    return good_filter(f) ? submit((op){ .set = set, .kind = OP_FILTER, .v = v, .f = *f }, NULL, 0) : E_INVALIDARG;
}
static void WINAPI v_getfilter(voice *v, XFILTER *f) { if (f) *f = v->f; }
static HRESULT WINAPI v_setoutfilter(voice *v, voice *d, const XFILTER *f, u32 set)
{
    send_t *s = find_send(v, d);
    if (!s || !(s->flags & SEND_USEFILTER)) return XAUDIO2_E_INVALID_CALL;
    return good_filter(f) ? submit((op){ .set = set, .kind = OP_OUTFILTER, .v = v, .dst = d, .f = *f }, NULL, 0) : E_INVALIDARG;
}
static void WINAPI v_getoutfilter(voice *v, voice *d, XFILTER *f) { send_t *s = find_send(v, d); if (f && s) *f = s->f; }
static int good_volume(float x) { return x >= -16777216.0f && x <= 16777216.0f; }     /* also no NaN */
static HRESULT WINAPI v_setvol(voice *v, float x, u32 set) { return good_volume(x) ? submit((op){ .set = set, .kind = OP_VOLUME, .v = v }, &x, 4) : E_INVALIDARG; }
static void WINAPI v_getvol(voice *v, float *x) { if (x) *x = v->vol; }
static HRESULT WINAPI v_setchvol(voice *v, u32 n, const float *x, u32 set)
{
    if (!x || n != v->outch) return E_INVALIDARG;
    for (u32 i = 0; i < n; i++) if (!good_volume(x[i])) return E_INVALIDARG;
    return submit((op){ .set = set, .kind = OP_CHVOL, .v = v, .n = n }, x, n * 4);
}
static void WINAPI v_getchvol(voice *v, u32 n, float *x) { if (x && n <= MAXCH) memcpy(x, v->chvol, n * 4); }
static HRESULT WINAPI v_setmatrix(voice *v, voice *d, u32 sc, u32 dc, const float *m, u32 set)
{
    ulock(&v->e->lk);
    send_t *s = find_send(v, d);
    const int ok = s && sc == v->outch && dc == s->dst->ch;
    uunlock(&v->e->lk);
    if (!s) return XAUDIO2_E_INVALID_CALL;
    if (!ok || !m) return E_INVALIDARG;
    for (u32 i = 0; i < sc * dc; i++) if (!good_volume(m[i])) return E_INVALIDARG;
    return submit((op){ .set = set, .kind = OP_MATRIX, .v = v, .dst = d, .a = sc, .b = dc, .n = sc * dc }, m, sc * dc * 4);
}
static HRESULT WINAPI v_getmatrix(voice *v, voice *d, u32 sc, u32 dc, float *m)       /* void since 2.8: the result is ignored there */
{
    HRESULT hr = XAUDIO2_E_INVALID_CALL;
    ulock(&v->e->lk);
    send_t *s = find_send(v, d);
    if (s && m && sc == v->outch && dc == s->dst->ch) { memcpy(m, s->m, sc * dc * 4); hr = S_OK; }
    uunlock(&v->e->lk);
    return hr;
}
static void engine_stop_stream(engine *e)
{
    if (e->thread) { e->quit = 1; m_set(e->ev); m_wait(e->thread, INFINITE_); m_close(e->thread); e->thread = NULL; }
    if (e->h) { m_close((HANDLE)e->h); e->h = 0; }
    if (e->ev) { m_close(e->ev); e->ev = NULL; }
}
static void WINAPI v_destroy(voice *v)
{
    engine *e = v->e;
    const int own = on_engine_thread(e);
    if (!own) ulock(&e->pass);                                              /* wait until no callback of it can be running */
    ulock(&e->lk);
    int used = 0;
    for (voice *o = e->voices; o; o = o->next) for (u32 i = 0; i < o->nsend && !o->dead; i++) used |= o->s[i].dst == v;
    if (used || v->dead) {
        uunlock(&e->lk);
        if (!own) uunlock(&e->pass);
        if (used) m_log("[xaudio2] DestroyVoice: another voice still sends to this one\n");
        return;
    }
    v->dead = 1; v->running = 0;
    drop_ops(e, v);
    if (v->type == V_MASTER) e->stopped = 1;
    uunlock(&e->lk);
    if (v->type == V_MASTER) {
        if (!own) { uunlock(&e->pass); engine_stop_stream(e); ulock(&e->pass); }
        ulock(&e->lk); e->master = NULL; uunlock(&e->lk);
    }
    if (!own) { reap(e); uunlock(&e->pass); }                                /* (else do_pass does it at its end) */
}

/* ==== source voices ============================================================================ */
static HRESULT WINAPI s_start(voice *v, u32 flags, u32 set) { return flags ? XAUDIO2_E_INVALID_CALL : submit((op){ .set = set, .kind = OP_START, .v = v }, NULL, 0); }
static HRESULT WINAPI s_stop(voice *v, u32 flags, u32 set) { return flags & ~0x20u ? XAUDIO2_E_INVALID_CALL : submit((op){ .set = set, .kind = OP_STOP, .v = v }, NULL, 0); }
static HRESULT WINAPI s_submit(voice *v, const XBUFFER *b, const void *wma)
{
    if (!b || !b->pAudioData || wma) return E_INVALIDARG;
    if (b->Flags & ~(u32)END_OF_STREAM || !b->AudioBytes || b->AudioBytes > 0x80000000u || b->LoopCount > LOOP_INFINITE) return E_INVALIDARG;
    u64 frames = v->fmt == F_ADPCM ? (u64)(b->AudioBytes / v->block) * v->spb : b->AudioBytes / (v->bytes * v->ch);
    if (frames > 0xFFFFFFFFu) frames = 0xFFFFFFFFu;
    if (!frames || b->PlayBegin >= frames || b->PlayLength > frames - b->PlayBegin) return XAUDIO2_E_INVALID_CALL;
    qbuf q;
    memset(&q, 0, sizeof q);
    q.b = *b;
    q.pos = b->PlayBegin;
    q.end = b->PlayLength ? b->PlayBegin + b->PlayLength : (u32)frames;
    if (b->LoopCount) {
        if (b->LoopBegin >= q.end || b->LoopLength > frames - b->LoopBegin) return XAUDIO2_E_INVALID_CALL;
        q.loop_begin = b->LoopBegin;
        q.loop_end = b->LoopLength ? b->LoopBegin + b->LoopLength : q.end;
        if (q.loop_end > q.end || q.loop_end <= b->PlayBegin) return XAUDIO2_E_INVALID_CALL;
        q.loops = b->LoopCount;
    } else if (b->LoopBegin || b->LoopLength) return XAUDIO2_E_INVALID_CALL;
    engine *e = v->e;
    ulock(&e->lk);
    HRESULT hr = S_OK;
    if (v->nq >= MAXBUFFERS || v->dead) hr = XAUDIO2_E_INVALID_CALL;
    else { v->q[(v->head + v->nq) % MAXBUFFERS] = q; v->nq++; v->adpcm_at = NULL; }
    uunlock(&e->lk);
    return hr;
}
static HRESULT WINAPI s_flush(voice *v)
{
    engine *e = v->e;
    ulock(&e->lk);
    const u32 keep = v->running && v->nq && v->q[v->head].begun;               /* what is playing goes on */
    while (v->nq > keep) {
        qbuf *b = &v->q[(v->head + keep) % MAXBUFFERS];
        add_event(v, CB_BUFEND, b->b.pContext);
        for (u32 i = keep; i + 1 < v->nq; i++) v->q[(v->head + i) % MAXBUFFERS] = v->q[(v->head + i + 1) % MAXBUFFERS];
        v->nq--;
    }
    if (!keep) v->cpos = v->cn = 0;
    uunlock(&e->lk);
    return S_OK;
}
static HRESULT WINAPI s_discont(voice *v)
{
    ulock(&v->e->lk);
    if (v->nq) v->q[(v->head + v->nq - 1) % MAXBUFFERS].b.Flags |= END_OF_STREAM;
    uunlock(&v->e->lk);
    return S_OK;
}
static HRESULT WINAPI s_exitloop(voice *v, u32 set) { return submit((op){ .set = set, .kind = OP_EXITLOOP, .v = v }, NULL, 0); }
static void s_state_(voice *v, XSTATE *s, u32 flags)
{
    if (!s) return;
    ulock(&v->e->lk);
    s->pCurrentBufferContext = v->nq ? v->q[v->head].b.pContext : NULL;
    s->BuffersQueued = v->nq;
    s->SamplesPlayed = flags & NOSAMPLESPLAYED ? 0 : v->played;
    uunlock(&v->e->lk);
}
static void WINAPI s_state(voice *v, XSTATE *s, u32 flags) { s_state_(v, s, flags); }
static void WINAPI s_state27(voice *v, XSTATE *s) { s_state_(v, s, 0); }
static HRESULT WINAPI s_setratio(voice *v, float r, u32 set)
{
    if (v->flags & VOICE_NOPITCH) return XAUDIO2_E_INVALID_CALL;
    if (!(r > 0)) return E_INVALIDARG;
    if (r < 1.0f / 1024) r = 1.0f / 1024;
    if (r > v->maxratio) r = v->maxratio;
    return submit((op){ .set = set, .kind = OP_RATIO, .v = v }, &r, 4);
}
static void WINAPI s_getratio(voice *v, float *r) { if (r) *r = v->ratio; }
static HRESULT WINAPI s_setrate(voice *v, u32 rate)
{
    if (rate < 1000 || rate > 200000) return E_INVALIDARG;
    ulock(&v->e->lk);
    HRESULT hr = v->nq ? XAUDIO2_E_INVALID_CALL : S_OK;
    if (hr == S_OK) v->rate = rate;
    uunlock(&v->e->lk);
    return hr;
}
static HRESULT WINAPI m_chmask(voice *v, u32 *mask) { if (!mask) return E_POINTER; *mask = v->ch == 1 ? 4 : v->ch == 6 ? 0x3F : v->ch == 8 ? 0x63F : (1u << v->ch) - 1; return S_OK; }

#define COMMON v_details, v_setoutputs, v_setchain, v_enable, v_disable, v_fxstate, v_setfx, v_getfx, v_setfilter, v_getfilter, v_setoutfilter, v_getoutfilter, \
               v_setvol, v_getvol, v_setchvol, v_getchvol, v_setmatrix, v_getmatrix, v_destroy
static const void *const src_vtbl[] = { COMMON, s_start, s_stop, s_submit, s_flush, s_discont, s_exitloop, s_state, s_setratio, s_getratio, s_setrate };
static const void *const src27_vtbl[] = { COMMON, s_start, s_stop, s_submit, s_flush, s_discont, s_exitloop, s_state27, s_setratio, s_getratio, s_setrate };
static const void *const mix_vtbl[] = { COMMON, m_chmask };

/* ==== IXAudio2 ================================================================================= */
static voice *new_voice(engine *e, int type, u32 flags, u32 ch, u32 rate)
{
    voice *v = proc_alloc(sizeof *v);
    if (!v) return NULL;
    memset(v, 0, sizeof *v);
    v->vtbl = type != V_SOURCE ? mix_vtbl : e->v27 ? src27_vtbl : src_vtbl;
    v->e = e; v->type = type; v->flags = flags; v->ch = v->outch = ch; v->rate = rate;
    v->vol = 1; v->f = (XFILTER){ 0, 1, 1 };
    for (u32 i = 0; i < MAXCH; i++) v->chvol[i] = 1;
    v->ratio = 1; v->maxratio = 2; v->frac = 1; v->quiet = 4;
    if (type != V_SOURCE) {
        v->mix = proc_alloc((size_t)MAXQ * ch * 4);
        if (!v->mix) { proc_free(v); return NULL; }
        memset(v->mix, 0, (size_t)MAXQ * ch * 4);
    }
    return v;
}
static void link_voice(engine *e, voice *v) { ulock(&e->lk); v->next = e->voices; e->voices = v; uunlock(&e->lk); }

DEFINE_GUID_(IID_IXAudio2_, 0x2b02e3cf, 0x2e0b, 0x4ec3, 0xbe, 0x45, 0x1b, 0x2a, 0x3f, 0xe7, 0x21, 0x0d);
DEFINE_GUID_(IID_IXAudio28_, 0x60d8dac8, 0x5aa1, 0x4e8e, 0xb5, 0x97, 0x2f, 0x5e, 0x28, 0x83, 0xd4, 0x84);
DEFINE_GUID_(IID_IXAudio27_, 0x8bcf1f58, 0x9fe7, 0x4583, 0x8a, 0xc6, 0xe2, 0xad, 0xc4, 0x65, 0xc8, 0xbb);

static HRESULT WINAPI e_qi(engine *e, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || (e->v27 ? guid_eq(iid, &IID_IXAudio27_) : guid_eq(iid, &IID_IXAudio2_) || guid_eq(iid, &IID_IXAudio28_))) { m_inc(&e->refs); *out = e; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI e_addref(engine *e) { return m_inc(&e->refs); }
static u32 WINAPI e_release(engine *e)
{
    u32 n = m_dec(&e->refs);
    if (n) return n;
    e->stopped = 1;
    if (on_engine_thread(e)) { e->quit = 1; m_log("[xaudio2] released inside a callback: its memory stays\n"); return 0; }
    engine_stop_stream(e);
    while (e->voices) { voice *v = e->voices; e->voices = v->next; free_voice(v); }
    for (u32 i = 0; i < e->nop; i++) if (e->ops[i].data) proc_free(e->ops[i].data);
    if (e->ops) proc_free(e->ops);
    if (e->evs) proc_free(e->evs);
    if (e->a) proc_free(e->a);
    proc_free(e);
    return 0;
}
static HRESULT WINAPI e_register(engine *e, cbobj *cb)
{
    if (!cb) return E_INVALIDARG;
    HRESULT hr = E_OUTOFMEMORY;
    ulock(&e->lk);
    for (int i = 0; i < 8; i++) if (!e->cbs[i]) { e->cbs[i] = cb; hr = S_OK; break; }
    uunlock(&e->lk);
    return hr;
}
static void WINAPI e_unregister(engine *e, cbobj *cb)
{
    const int own = on_engine_thread(e);
    if (!own) ulock(&e->pass);
    for (int i = 0; i < 8; i++) if (e->cbs[i] == cb) { e->cbs[i] = NULL; break; }
    if (!own) uunlock(&e->pass);
}
static HRESULT WINAPI e_source(engine *e, voice **out, const WAVEFORMATEX_ *w, u32 flags, float maxratio, cbobj *cb, const XSENDS *sends, const XCHAIN *chain)
{
    if (!out || !w) return E_INVALIDARG;
    *out = NULL;
    if (!e->master && !sends) { m_log("[xaudio2] CreateSourceVoice without a mastering voice\n"); return XAUDIO2_E_INVALID_CALL; }
    if (flags & ~0x3Eu || !(maxratio >= 1.0f / 1024 && maxratio <= 1024.0f)) return E_INVALIDARG;
    mfmt_t f;
    int fmt = 0;
    u32 spb = 0;
    if (m_parse_wfx(w, &f)) fmt = f.is_float ? F_FLOAT : f.bits == 8 ? F_U8 : f.bits == 16 ? F_S16 : f.bits == 24 ? F_S24 : F_S32;
    else if (w->wFormatTag == 2 && w->nChannels >= 1 && w->nChannels <= 2 && w->wBitsPerSample == 4 && w->nBlockAlign > 7u * w->nChannels && w->nSamplesPerSec >= 1000 && w->nSamplesPerSec <= 200000) {
        fmt = F_ADPCM;
        f.channels = w->nChannels; f.rate = w->nSamplesPerSec;
        spb = (w->nBlockAlign - 7u * w->nChannels) * 2 / w->nChannels + 2;
        if (w->cbSize >= 2) { u16 x; memcpy(&x, (const u8 *)w + 18, 2); if (x >= 2 && x <= spb) spb = x; }
    }
    if (!fmt) { m_log("[xaudio2] source format 0x%x, %u bits: not supported\n", w->wFormatTag, w->wBitsPerSample); return E_FORMAT_; }
    voice *v = new_voice(e, V_SOURCE, flags, f.channels, f.rate);
    if (!v) return E_OUTOFMEMORY;
    v->cb = cb; v->fmt = fmt; v->maxratio = maxratio; v->spb = spb; v->block = w->nBlockAlign;
    v->bytes = fmt == F_U8 ? 1 : fmt == F_S16 ? 2 : fmt == F_S24 ? 3 : 4;
    v->cache = proc_alloc((size_t)CACHE * f.channels * 4);
    if (fmt == F_ADPCM) v->adpcm = proc_alloc((size_t)(spb + 2) * 2 * f.channels);
    HRESULT hr = !v->cache || (fmt == F_ADPCM && !v->adpcm) ? E_OUTOFMEMORY : set_sends(v, sends);
    if (hr == S_OK && chain) hr = set_chain(v, chain);
    if (FAILED(hr)) { free_voice(v); return hr; }
    link_voice(e, v);
    *out = v;
    return S_OK;
}
static HRESULT WINAPI e_submix(engine *e, voice **out, u32 ch, u32 rate, u32 flags, u32 stage, const XSENDS *sends, const XCHAIN *chain)
{
    if (!out || ch < 1 || ch > MAXCH || rate < 1000 || rate > 200000 || flags & ~8u) return E_INVALIDARG;
    *out = NULL;
    voice *v = new_voice(e, V_SUBMIX, flags, ch, rate);
    if (!v) return E_OUTOFMEMORY;
    v->stage = stage;
    HRESULT hr = set_sends(v, sends);
    if (hr == S_OK && chain) hr = set_chain(v, chain);
    if (FAILED(hr)) { free_voice(v); return hr; }
    link_voice(e, v);
    *out = v;
    return S_OK;
}
static HRESULT create_master(engine *e, voice **out, u32 ch, u32 rate, u32 flags, const XCHAIN *chain)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (e->master) return XAUDIO2_E_INVALID_CALL;
    if (e->thread) { if (on_engine_thread(e)) return XAUDIO2_E_INVALID_CALL; engine_stop_stream(e); }      /* the last one was destroyed by a callback */
    snd_info in;
    memset(&in, 0, sizeof in);
    KCALL(XaSndInfo, KA(&in), 0, 0, 0, 0, 0);
    if (!in.present) { m_log("[xaudio2] no sound card\n"); return E_NOTFOUND_; }
    if (!ch) ch = 2;
    if (!rate) rate = in.rate ? in.rate : 48000;
    if (ch > 8 || rate < 1000 || rate > 192000 || flags) return E_INVALIDARG;
    if (!e->a) { e->a = proc_alloc((size_t)MAXQ * MAXCH * 4 * 2); if (!e->a) return E_OUTOFMEMORY; e->b = e->a + (size_t)MAXQ * MAXCH; }
    voice *v = new_voice(e, V_MASTER, flags, ch, rate);
    if (!v) return E_OUTOFMEMORY;
    HRESULT hr = chain ? set_chain(v, chain) : S_OK;
    if (hr == S_OK && v->outch != v->ch) hr = E_INVALIDARG;
    snd_fmt sf = { rate, (u16)ch, 32, 1, (u16)(ch * 4) };
    if (hr == S_OK && (KCALL(XaSndOpen, 0, KA(&sf), 10 * LEAD_QUANTA * 4, KA(&e->h), 0, 0) || !e->h)) { e->h = 0; hr = XAUDIO2_E_DEVICE_INVALIDATED; }
    if (FAILED(hr)) { free_voice(v); return hr; }
    e->ev = m_event(0);
    KCALL(XaSndCtl, e->h, SNDCTL_SETEVENT, KA(e->ev), 0, 0, 0);
    link_voice(e, v);
    e->master = v; e->quit = 0; e->stopped = 0; e->written = 0; e->last_under = 0;
    e->thread = m_thread(engine_thread, e, 15);
    if (!e->thread) { v->dead = 1; e->master = NULL; engine_stop_stream(e); reap(e); return E_OUTOFMEMORY; }
    *out = v;
    return S_OK;
}
static HRESULT WINAPI e_master(engine *e, voice **out, u32 ch, u32 rate, u32 flags, const wchar *id, const XCHAIN *chain, int category) { (void)id; (void)category; return create_master(e, out, ch, rate, flags, chain); }
static HRESULT WINAPI e_master27(engine *e, voice **out, u32 ch, u32 rate, u32 flags, u32 dev, const XCHAIN *chain) { return dev ? E_INVALIDARG : create_master(e, out, ch, rate, flags, chain); }
static HRESULT WINAPI e_start(engine *e) { if (e->master) e->stopped = 0; if (e->ev) m_set(e->ev); return S_OK; }
static void WINAPI e_stop(engine *e)
{
    const int own = on_engine_thread(e);
    if (!own) ulock(&e->pass);
    e->stopped = 1;
    if (!own) uunlock(&e->pass);
}
static HRESULT WINAPI e_commit(engine *e, u32 set) { commit(e, set); return S_OK; }
static void WINAPI e_perf(engine *e, XPERF *p)
{
    if (!p) return;
    memset(p, 0, sizeof *p);
    ulock(&e->lk);
    for (voice *v = e->voices; v; v = v->next) {
        if (v->type == V_SOURCE) { p->TotalSources++; if (v->running && v->nq) { p->ActiveSources++; p->Resamplers++; } }
        else if (v->type == V_SUBMIX) p->ActiveSubmix++;
        p->Matrices += v->nsend;
        p->Memory += (u32)sizeof *v;
    }
    if (e->master) p->Latency = e->master->rate / 100 * LEAD_QUANTA;
    p->Glitches = e->glitches;
    uunlock(&e->lk);
}
static void WINAPI e_debug(engine *e, const void *c, void *r) { (void)e; (void)c; (void)r; }
static const void *const eng_vtbl[] = { e_qi, e_addref, e_release, e_register, e_unregister, e_source, e_submix, e_master, e_start, e_stop, e_commit, e_perf, e_debug };

/* ---- 2.4 - 2.7: device enumeration and Initialize ---- */
static HRESULT WINAPI e_devcount(engine *e, u32 *n)
{
    (void)e;
    if (!n) return E_POINTER;
    snd_info in;
    memset(&in, 0, sizeof in);
    KCALL(XaSndInfo, KA(&in), 0, 0, 0, 0, 0);
    *n = in.present != 0;
    return S_OK;
}
static HRESULT WINAPI e_devinfo(engine *e, u32 i, XDEVICE *d)
{
    (void)e;
    snd_info in;
    memset(&in, 0, sizeof in);
    KCALL(XaSndInfo, KA(&in), 0, 0, 0, 0, 0);
    if (!d || i || !in.present) return E_INVALIDARG;
    memset(d, 0, sizeof *d);
    char nm[80];
    fmt_snprintf(nm, sizeof nm, "Speakers (%s)", in.desc);
    a2w_("{0.0.0.00000000}.{portals-speakers}", d->DeviceID, 256);
    a2w_(nm, d->DisplayName, 256);
    d->Role = 0xF;
    const u32 rate = in.rate ? in.rate : 48000;
    d->OutputFormat = (WAVEFORMATEXTENSIBLE_){ { WAVE_FORMAT_EXTENSIBLE_, 2, rate, rate * 8, 8, 32, 22 }, 32, 3, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT_ };
    return S_OK;
}
static HRESULT WINAPI e_init(engine *e, u32 flags, u32 cpu) { (void)e; (void)flags; (void)cpu; return S_OK; }
static const void *const eng27_vtbl[] = { e_qi, e_addref, e_release, e_devcount, e_devinfo, e_init, e_register, e_unregister, e_source, e_submix, e_master27, e_start, e_stop, e_commit, e_perf, e_debug };

static HRESULT create(int v27, engine **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    engine *e = proc_alloc(sizeof *e);
    if (!e) return E_OUTOFMEMORY;
    memset(e, 0, sizeof *e);
    e->vtbl = v27 ? eng27_vtbl : eng_vtbl;
    e->refs = 1; e->v27 = v27;
    *out = e;
    return S_OK;
}
static HRESULT WINAPI XAudio2Create(engine **out, u32 flags, u32 cpu) { (void)cpu; return flags & ~1u ? E_INVALIDARG : create(0, out); }
static HRESULT WINAPI XAudio2CreateWithVersionInfo(engine **out, u32 flags, u32 cpu, u32 ntddi) { (void)ntddi; return XAudio2Create(out, flags, cpu); }
static HRESULT WINAPI CreateAudioReverb(IUnknown **out) { return xa_create_effect(1, out); }
static HRESULT WINAPI CreateAudioVolumeMeter(IUnknown **out) { return xa_create_effect(0, out); }
static HRESULT WINAPI CreateFX(const GUID *id, IUnknown **out, const void *p, u32 n)
{
    (void)id; (void)p; (void)n;
    if (out) *out = NULL;
    m_log("[xaudio2] CreateFX: the XAPOFX effects (equalizer, limiter, reverb, echo) are not there yet\n");
    return REGDB_E_CLASSNOTREG;
}

/* ==== COM classes of the DirectX SDK versions ================================================== */
DEFINE_GUID_(CLSID_XAudio24_, 0x03219e78, 0x5bc3, 0x44d1, 0xb9, 0x2e, 0xf6, 0x3d, 0x89, 0xcc, 0x65, 0x26);
DEFINE_GUID_(CLSID_XAudio25_, 0x4c9b6dde, 0x6809, 0x46e6, 0xa2, 0x78, 0x9b, 0x6a, 0x97, 0x58, 0x86, 0x70);
DEFINE_GUID_(CLSID_XAudio26_, 0x3eda9b49, 0x2085, 0x498b, 0x9b, 0xb2, 0x39, 0xa6, 0x77, 0x84, 0x93, 0xde);
DEFINE_GUID_(CLSID_XAudio27_, 0x5a508685, 0xa254, 0x4fba, 0x9b, 0x82, 0x9a, 0x24, 0xb0, 0x03, 0x06, 0xaf);
DEFINE_GUID_(CLSID_XAudio27D_, 0xdb05ea35, 0x0329, 0x4d4b, 0xa5, 0x3a, 0x6d, 0xea, 0xd0, 0x3d, 0x38, 0x52);
DEFINE_GUID_(CLSID_Meter27_, 0xcac1105f, 0x619b, 0x4d04, 0x83, 0x1a, 0x44, 0xe1, 0xcb, 0xf1, 0x2d, 0x57);
DEFINE_GUID_(CLSID_Reverb27_, 0x6a93130e, 0x1d53, 0x41d1, 0xa9, 0xcf, 0xe7, 0x58, 0x80, 0x0b, 0xb1, 0x79);
typedef struct { const IClassFactoryVtbl *vtbl; int what; } factory;            /* 0 engine, 1 volume meter, 2 reverb */
static HRESULT WINAPI f_qi(IClassFactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static u32 WINAPI f_ref(IClassFactory *f) { (void)f; return 1; }
static HRESULT WINAPI f_create(IClassFactory *f, IUnknown *outer, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    IUnknown *u = NULL;
    const int w = ((factory *)f)->what;
    HRESULT hr = w ? xa_create_effect(w == 2, &u) : create(1, (engine **)&u);
    if (FAILED(hr)) return hr;
    hr = u->lpVtbl->QueryInterface(u, iid, out);
    u->lpVtbl->Release(u);
    return hr;
}
static HRESULT WINAPI f_lock(IClassFactory *f, int on) { (void)f; (void)on; return S_OK; }
static const IClassFactoryVtbl f_vtbl = { f_qi, f_ref, f_ref, f_create, f_lock };
static HRESULT xaudio2_class(const CLSID *c, const IID *iid, void **out)
{
    static factory f[3] = { { &f_vtbl, 0 }, { &f_vtbl, 1 }, { &f_vtbl, 2 } };
    int w = guid_eq(c, &CLSID_XAudio27_) || guid_eq(c, &CLSID_XAudio27D_) || guid_eq(c, &CLSID_XAudio26_) || guid_eq(c, &CLSID_XAudio25_) || guid_eq(c, &CLSID_XAudio24_) ? 0 :
            guid_eq(c, &CLSID_Meter27_) ? 1 : guid_eq(c, &CLSID_Reverb27_) ? 2 : -1;
    if (w < 0) return CLASS_E_CLASSNOTAVAILABLE;
    return f_qi((IClassFactory *)&f[w], iid, out);
}
BUILTIN_CLASS_PROVIDER(xaudio2_class);

#define E(n) { #n, (void *)n }
static const export_t xaudio2_9_exports[] = {
    E(CreateAudioReverb), E(CreateAudioVolumeMeter), E(CreateFX), E(X3DAudioCalculate), E(X3DAudioInitialize), E(XAudio2Create), E(XAudio2CreateWithVersionInfo), { NULL, NULL }
};
static const export_t xaudio2_8_exports[] = { E(CreateAudioReverb), E(CreateAudioVolumeMeter), E(CreateFX), E(X3DAudioCalculate), E(X3DAudioInitialize), E(XAudio2Create), { NULL, NULL } };
static const export_t x3daudio_exports[] = { E(X3DAudioCalculate), E(X3DAudioInitialize), { NULL, NULL } };
USER_DLL(xaudio2_9, "xaudio2_9.dll", xaudio2_9_exports);
USER_DLL(xaudio2_9r, "xaudio2_9redist.dll", xaudio2_9_exports);
USER_DLL(xaudio2_8, "xaudio2_8.dll", xaudio2_8_exports);
USER_DLL(x3daudio1_7, "x3daudio1_7.dll", x3daudio_exports);
USER_DLL(x3daudio1_6, "x3daudio1_6.dll", x3daudio_exports);
USER_DLL(x3daudio1_5, "x3daudio1_5.dll", x3daudio_exports);
