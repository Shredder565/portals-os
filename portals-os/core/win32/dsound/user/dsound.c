/*
 * dsound.c - DirectSound (dsound.dll) for Windows programs, inside
 * portals.dll, on the kernel mixer streams (system calls 0x1C00..,
 * ../../winmm/wave_abi.h) - the same mixer WASAPI and winmm use.
 *
 *   DirectSoundCreate(8), DirectSoundEnumerateA/W, GetDeviceID,
 *   CoCreateInstance(CLSID_DirectSound(8)) + Initialize.
 *   IDirectSound(8): CreateSoundBuffer (primary and secondary), GetCaps,
 *     DuplicateSoundBuffer, SetCooperativeLevel, speaker config.
 *   IDirectSoundBuffer(8): Lock/Unlock (two pointers around the wrap),
 *     Play (DSBPLAY_LOOPING), Stop, GetCurrentPosition, SetCurrentPosition,
 *     GetStatus, SetVolume/GetVolume (hundredths of a dB), SetPan/GetPan,
 *     SetFrequency/GetFrequency, GetFormat/SetFormat (primary), GetCaps;
 *     IDirectSoundNotify (position events, DSBPN_OFFSETSTOP);
 *     IDirectSound3DBuffer / IDirectSound3DListener accept and return their
 *     parameters but do not change the sound yet (no 3D processing).
 *
 * How a secondary buffer plays: the program's buffer stays in its memory.
 * Play opens a kernel stream in the buffer's format (volume, pan and
 * frequency become the stream's left/right gain and rate); a feeder thread
 * per IDirectSound object copies the buffer into the stream about 80 ms
 * ahead of what the mixer has taken. The mixer sets an event each time it
 * took data, which wakes the feeder. Play cursor = the mixer's read position
 * in the buffer (the sound is heard about 150 ms later, the mixer's
 * latency); write cursor = how far the feeder has copied: data between the
 * two is committed, as on Windows. Stop (or the end of a buffer played once)
 * closes the stream, so a program can have hundreds of buffers and only the
 * playing ones use the mixer.
 * Not here: DirectSoundCapture, effects (SetFX), hardware buffers, 3D maths.
 */
#include "../../mmdevapi/media.h"
#include "../../winmm/wave_abi.h"

USER_SYSCALL(DsSndOpen, 0x1C00);
USER_SYSCALL(DsSndWrite, 0x1C01);
USER_SYSCALL(DsSndPos, 0x1C03);
USER_SYSCALL(DsSndCtl, 0x1C05);
USER_SYSCALL(DsSndInfo, 0x1C06);

typedef s32 LONG_;
#define DS_OK 0
#define DSERR_ALLOCATED ((HRESULT)0x8878000A)
#define DSERR_CONTROLUNAVAIL ((HRESULT)0x8878001E)
#define DSERR_INVALIDCALL ((HRESULT)0x88780032)
#define DSERR_PRIOLEVELNEEDED ((HRESULT)0x88780046)
#define DSERR_BADFORMAT ((HRESULT)0x88780064)
#define DSERR_NODRIVER ((HRESULT)0x88780078)
#define DSERR_ALREADYINITIALIZED ((HRESULT)0x88780082)
#define DSERR_UNINITIALIZED ((HRESULT)0x887800AA)
#define DSBCAPS_PRIMARYBUFFER 0x1
#define DSBCAPS_STATIC 0x2
#define DSBCAPS_LOCHARDWARE 0x4
#define DSBCAPS_LOCSOFTWARE 0x8
#define DSBCAPS_CTRL3D 0x10
#define DSBCAPS_CTRLFREQUENCY 0x20
#define DSBCAPS_CTRLPAN 0x40
#define DSBCAPS_CTRLVOLUME 0x80
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x100
#define DSBCAPS_CTRLFX 0x200
#define DSBPLAY_LOOPING 1
#define DSBSTATUS_PLAYING 1
#define DSBSTATUS_LOOPING 4
#define DSBLOCK_FROMWRITECURSOR 1
#define DSBLOCK_ENTIREBUFFER 2
#define DSSCL_PRIORITY 2
#define DSBPN_OFFSETSTOP 0xFFFFFFFFu
#define DSBFREQUENCY_ORIGINAL 0
#define DSBVOLUME_MIN (-10000)
#define DSBPAN_LEFT (-10000)
#define DSBPAN_RIGHT 10000
#define LEAD_MS 80
#define MAXNOTIFY 64

DEFINE_GUID_(CLSID_DirectSound_, 0x47D4D946, 0x62E8, 0x11CF, 0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00);
DEFINE_GUID_(CLSID_DirectSound8_, 0x3901CC3F, 0x84B5, 0x4FA4, 0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B);
DEFINE_GUID_(IID_IDirectSound_, 0x279AFA83, 0x4981, 0x11CE, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
DEFINE_GUID_(IID_IDirectSound8_, 0xC50A7E93, 0xF395, 0x4834, 0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66);
DEFINE_GUID_(IID_IDirectSoundBuffer_, 0x279AFA85, 0x4981, 0x11CE, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
DEFINE_GUID_(IID_IDirectSoundBuffer8_, 0x6825A449, 0x7524, 0x4D82, 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E);
DEFINE_GUID_(IID_IDirectSoundNotify_, 0xB0210783, 0x89CD, 0x11D0, 0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16);
DEFINE_GUID_(IID_IDirectSound3DBuffer_, 0x279AFA86, 0x4981, 0x11CE, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
DEFINE_GUID_(IID_IDirectSound3DListener_, 0x279AFA84, 0x4981, 0x11CE, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
DEFINE_GUID_(DSDEVID_DefaultPlayback_, 0xDEF00000, 0x9C6D, 0x47ED, 0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03);
DEFINE_GUID_(DSDEVID_DefaultVoicePlayback_, 0xDEF00002, 0x9C6D, 0x47ED, 0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03);
DEFINE_GUID_(DSDEVID_DefaultCapture_, 0xDEF00001, 0x9C6D, 0x47ED, 0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03);
DEFINE_GUID_(DSDEVID_DefaultVoiceCapture_, 0xDEF00003, 0x9C6D, 0x47ED, 0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03);
/* our one playback device (the same card WASAPI calls "Speakers (...)") */
DEFINE_GUID_(DSDEV_Portals_, 0x8F2A5C31, 0x6D4E, 0x4B7A, 0x9C, 0x10, 0x5A, 0x0B, 0x7E, 0x3D, 0x2F, 0x41);

typedef struct { u32 dwSize, dwFlags, dwBufferBytes, dwReserved; WAVEFORMATEX_ *lpwfxFormat; GUID guid3DAlgorithm; } DSBUFFERDESC_;
typedef struct { u32 dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate, dwPlayCpuOverhead; } DSBCAPS_;
typedef struct { u32 dwOffset; HANDLE hEventNotify; } DSBPOSITIONNOTIFY_;
typedef struct { float x, y, z; } D3DVECTOR_;
typedef struct { u32 dwSize; D3DVECTOR_ vPosition, vVelocity; u32 dwInsideConeAngle, dwOutsideConeAngle; D3DVECTOR_ vConeOrientation; LONG_ lConeOutsideVolume; float flMinDistance, flMaxDistance; u32 dwMode; } DS3DBUFFER_;
typedef struct { u32 dwSize; D3DVECTOR_ vPosition, vVelocity, vOrientFront, vOrientTop; float flDistanceFactor, flRolloffFactor, flDopplerFactor; } DS3DLISTENER_;

static int card_present(void)
{
    snd_info i;
    memset(&i, 0, sizeof i);
    KCALL(DsSndInfo, KA(&i), 0, 0, 0, 0, 0);
    return i.present != 0;
}

/* ==== objects ===================================================================================== */
typedef struct dsdata { volatile u32 refs; u32 size; u8 *p; } dsdata;    /* shared by DuplicateSoundBuffer */
struct dsound;
typedef struct dsbuf {
    const void *vtbl;                   /* IDirectSoundBuffer8 */
    const void *notify_vtbl;            /* IDirectSoundNotify */
    const void *b3d_vtbl;               /* IDirectSound3DBuffer */
    const void *l3d_vtbl;               /* IDirectSound3DListener (primary buffer) */
    volatile u32 refs;
    struct dsound *ds;
    struct dsbuf *next;
    u32 flags;
    int primary;
    dsdata *data;
    mfmt_t f;
    WAVEFORMATEX_ wfx;
    LONG_ volume, pan;
    u32 freq;
    int playing, looping;
    u64 h;                              /* kernel stream while playing */
    u32 start_off;                      /* buffer offset where this run began */
    u64 fed;                            /* bytes copied into the stream since then */
    u32 pos;                            /* position while stopped */
    u32 last_play;                      /* play cursor at the last notification check */
    DSBPOSITIONNOTIFY_ notify[MAXNOTIFY];
    u32 nnotify;
    DS3DBUFFER_ b3d;
    DS3DLISTENER_ l3d;
    u64 prim_t0;                        /* primary: a running cursor for GetCurrentPosition */
} dsbuf;

typedef struct dsound {
    const void *vtbl;                   /* IDirectSound8 */
    volatile u32 refs;
    int inited, is8;
    u32 level;
    ulock_t lk;
    dsbuf *bufs;                        /* secondary buffers (playing or not) */
    HANDLE event, thread;
    volatile int quit;
    WAVEFORMATEX_ prim_fmt;
    LONG_ prim_volume, prim_pan;
    u32 speaker;
} dsound;

static u32 ds_release_(dsound *d);

/* ---- volume / pan -> the stream's left/right gain ---- */
static void buf_apply_volume(dsbuf *b)
{
    if (!b->h) return;
    double g = b->volume <= DSBVOLUME_MIN ? 0 : m_pow10(b->volume / 2000.0);
    if (b->ds->prim_volume < 0) g *= b->ds->prim_volume <= DSBVOLUME_MIN ? 0 : m_pow10(b->ds->prim_volume / 2000.0);
    double l = g, r = g;
    if (b->pan < 0) r *= b->pan <= DSBPAN_LEFT ? 0 : m_pow10(b->pan / 2000.0);
    if (b->pan > 0) l *= b->pan >= DSBPAN_RIGHT ? 0 : m_pow10(-b->pan / 2000.0);
    u32 vl = (u32)(l * 65535.0 + 0.5), vr = (u32)(r * 65535.0 + 0.5);
    if (vl > 0xFFFF) vl = 0xFFFF;
    if (vr > 0xFFFF) vr = 0xFFFF;
    KCALL(DsSndCtl, b->h, SNDCTL_SETVOL, vl | vr << 16, 0, 0, 0);
}

static u64 stream_consumed(dsbuf *b)
{
    snd_pos p;
    memset(&p, 0, sizeof p);
    KCALL(DsSndPos, b->h, KA(&p), 0, 0, 0, 0);
    return p.consumed;
}

static u32 lead_bytes(dsbuf *b)
{
    u64 l = (u64)b->f.rate * b->f.block * LEAD_MS / 1000;
    if (l > b->data->size / 2) l = b->data->size / 2;
    l -= l % b->f.block;
    return l ? (u32)l : b->f.block;
}

/* where the mixer reads (play) and where we have copied to (write), as buffer offsets (lock held) */
static void buf_cursors(dsbuf *b, u32 *play, u32 *write, u64 *consumed_out)
{
    u32 size = b->data->size;
    if (!b->playing || !b->h) { if (play) *play = b->pos; if (write) *write = b->pos; if (consumed_out) *consumed_out = 0; return; }
    u64 c = stream_consumed(b);
    if (c > b->fed) c = b->fed;
    if (consumed_out) *consumed_out = c;
    if (b->looping) {
        if (play) *play = (u32)((b->start_off + c) % size);
        if (write) *write = (u32)((b->start_off + b->fed) % size);
    } else {
        u64 p = b->start_off + c, w = b->start_off + b->fed;
        if (play) *play = p >= size ? 0 : (u32)p;
        if (write) *write = w >= size ? 0 : (u32)w;
    }
}

static void buf_close_stream(dsbuf *b)
{
    if (!b->h) return;
    KCALL(DsSndCtl, b->h, SNDCTL_SETEVENT, 0, 0, 0, 0);
    m_close((HANDLE)b->h);
    b->h = 0;
}

static void fire_notify(dsbuf *b, u32 from, u32 to, int wrapped)    /* offsets passed in (from, to] */
{
    for (u32 i = 0; i < b->nnotify; i++) {
        u32 o = b->notify[i].dwOffset;
        if (o == DSBPN_OFFSETSTOP) continue;
        int hit = wrapped ? (o > from || o <= to) : (o > from && o <= to);
        if (hit) m_set(b->notify[i].hEventNotify);
    }
}
static void fire_stop(dsbuf *b)
{
    for (u32 i = 0; i < b->nnotify; i++) if (b->notify[i].dwOffset == DSBPN_OFFSETSTOP) m_set(b->notify[i].hEventNotify);
}

/* Copy the buffer into the stream up to LEAD_MS ahead of the mixer; end a
 * buffer that was played once (lock held). */
static void buf_feed(dsbuf *b)
{
    if (!b->playing || !b->h) return;
    u32 size = b->data->size;
    u64 c;
    u32 play;
    buf_cursors(b, &play, NULL, &c);
    /* notifications: the play cursor moved from last_play to play */
    if (b->nnotify && play != b->last_play) {
        u64 moved = (play + (u64)size - b->last_play) % size;
        if (moved) fire_notify(b, b->last_play, play, play < b->last_play);
    }
    b->last_play = play;
    if (!b->looping && b->start_off + c >= size) {          /* played to the end */
        if (b->nnotify) fire_notify(b, b->last_play, size - 1, 0);
        b->playing = 0;
        b->pos = 0;
        buf_close_stream(b);
        fire_stop(b);
        return;
    }
    u64 target = c + lead_bytes(b);
    if (!b->looping && b->start_off + target > size) target = size - b->start_off;
    while (b->fed < target) {
        u32 off = (u32)((b->start_off + b->fed) % size);
        u64 n = target - b->fed;
        if (n > size - off) n = size - off;
        u64 w = KCALL(DsSndWrite, b->h, KA((b->data->p + off)), n, 0, 0, 0);
        if (w == (u64)-1 || w == 0) break;
        b->fed += w;
        if (w < n) break;
    }
}

static u32 WINAPI feeder(void *arg)
{
    dsound *d = arg;
    while (!d->quit) {
        m_wait(d->event, 10);
        ulock(&d->lk);
        for (dsbuf *b = d->bufs; b; b = b->next) buf_feed(b);
        uunlock(&d->lk);
    }
    return 0;
}

static HRESULT buf_start(dsbuf *b)
{
    dsound *d = b->ds;
    if (!d->thread) {
        d->event = m_event(0);
        d->thread = m_thread(feeder, d, 15);                 /* THREAD_PRIORITY_TIME_CRITICAL, like dsound's mixer thread */
        if (!d->thread) return E_OUTOFMEMORY;
    }
    snd_fmt sf = { b->f.rate, b->f.channels, b->f.bits, b->f.is_float, b->f.block };
    if (b->freq && b->freq != b->f.rate) sf.rate = b->freq;
    u64 h = 0;
    if (KCALL(DsSndOpen, 0, KA(&sf), LEAD_MS * 3, KA(&h), 0, 0) || !h) return DSERR_ALLOCATED;
    b->h = h;
    KCALL(DsSndCtl, h, SNDCTL_SETEVENT, KA(d->event), 0, 0, 0);
    buf_apply_volume(b);
    b->start_off = b->pos;
    b->last_play = b->pos;
    b->fed = 0;
    b->playing = 1;
    buf_feed(b);
    return DS_OK;
}

/* ==== IDirectSoundBuffer8 ======================================================================= */
#define BUF_FROM(p, field) ((dsbuf *)((u8 *)(p) - __builtin_offsetof(dsbuf, field)))
static HRESULT buf_qi_(dsbuf *b, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    void *p = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDirectSoundBuffer_)) p = &b->vtbl;
    else if (guid_eq(iid, &IID_IDirectSoundBuffer8_) && !b->primary && b->ds->is8) p = &b->vtbl;
    else if (guid_eq(iid, &IID_IDirectSoundNotify_) && (b->flags & DSBCAPS_CTRLPOSITIONNOTIFY)) p = &b->notify_vtbl;
    else if (guid_eq(iid, &IID_IDirectSound3DBuffer_) && !b->primary && (b->flags & DSBCAPS_CTRL3D)) p = &b->b3d_vtbl;
    else if (guid_eq(iid, &IID_IDirectSound3DListener_) && b->primary) p = &b->l3d_vtbl;
    if (!p) { *out = NULL; return E_NOINTERFACE; }
    m_inc(&b->refs);
    *out = p;
    return S_OK;
}
static u32 buf_release_(dsbuf *b)
{
    u32 r = m_dec(&b->refs);
    if (r) return r;
    dsound *d = b->ds;
    ulock(&d->lk);
    for (dsbuf **pp = &d->bufs; *pp; pp = &(*pp)->next) if (*pp == b) { *pp = b->next; break; }
    buf_close_stream(b);
    uunlock(&d->lk);
    if (b->data && !m_dec(&b->data->refs)) { proc_free(b->data->p); proc_free(b->data); }
    proc_free(b);
    ds_release_(d);
    return 0;
}
static HRESULT WINAPI buf_qi(dsbuf *b, const IID *iid, void **out) { return buf_qi_(b, iid, out); }
static u32 WINAPI buf_addref(dsbuf *b) { return m_inc(&b->refs); }
static u32 WINAPI buf_release(dsbuf *b) { return buf_release_(b); }
static HRESULT WINAPI buf_getcaps(dsbuf *b, DSBCAPS_ *c)
{
    if (!c || c->dwSize < sizeof *c) return E_INVALIDARG;
    c->dwFlags = (b->flags & ~DSBCAPS_LOCHARDWARE) | DSBCAPS_LOCSOFTWARE;
    c->dwBufferBytes = b->primary ? 32768 : b->data->size;
    c->dwUnlockTransferRate = 0;
    c->dwPlayCpuOverhead = 0;
    return DS_OK;
}
static HRESULT WINAPI buf_getpos(dsbuf *b, u32 *play, u32 *write)
{
    if (b->primary) {
        u64 bytes = (tick_ms() - b->prim_t0) * b->ds->prim_fmt.nAvgBytesPerSec / 1000;
        bytes -= bytes % (b->ds->prim_fmt.nBlockAlign ? b->ds->prim_fmt.nBlockAlign : 4);
        u32 p = (u32)(bytes % 32768);
        if (play) *play = p;
        if (write) *write = (p + 4096) % 32768;
        return DS_OK;
    }
    ulock(&b->ds->lk);
    buf_cursors(b, play, write, NULL);
    uunlock(&b->ds->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_getformat(dsbuf *b, WAVEFORMATEX_ *w, u32 size, u32 *written)
{
    const WAVEFORMATEX_ *src = b->primary ? &b->ds->prim_fmt : &b->wfx;
    u32 need = sizeof(WAVEFORMATEX_);
    if (!w && !written) return E_INVALIDARG;
    if (!w) { *written = need; return DS_OK; }
    if (size < need - 2) return E_INVALIDARG;
    memcpy(w, src, size < need ? size : need);
    if (size >= need) w->cbSize = 0;
    if (written) *written = size < need ? size : need;
    return DS_OK;
}
static HRESULT WINAPI buf_getvolume(dsbuf *b, LONG_ *v)
{
    if (!v) return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLVOLUME)) return DSERR_CONTROLUNAVAIL;
    *v = b->primary ? b->ds->prim_volume : b->volume;
    return DS_OK;
}
static HRESULT WINAPI buf_getpan(dsbuf *b, LONG_ *v)
{
    if (!v) return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLPAN)) return DSERR_CONTROLUNAVAIL;
    *v = b->primary ? b->ds->prim_pan : b->pan;
    return DS_OK;
}
static HRESULT WINAPI buf_getfreq(dsbuf *b, u32 *f)
{
    if (!f) return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY) || b->primary) return DSERR_CONTROLUNAVAIL;
    *f = b->freq ? b->freq : b->f.rate;
    return DS_OK;
}
static HRESULT WINAPI buf_getstatus(dsbuf *b, u32 *st)
{
    if (!st) return E_INVALIDARG;
    if (b->primary) { *st = DSBSTATUS_PLAYING | DSBSTATUS_LOOPING; return DS_OK; }
    ulock(&b->ds->lk);
    buf_feed(b);                                            /* a buffer played once may have just ended */
    *st = b->playing ? DSBSTATUS_PLAYING | (b->looping ? DSBSTATUS_LOOPING : 0) : 0;
    uunlock(&b->ds->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_initialize(dsbuf *b, void *ds, const DSBUFFERDESC_ *desc) { (void)b; (void)ds; (void)desc; return DSERR_ALREADYINITIALIZED; }
static HRESULT WINAPI buf_lock(dsbuf *b, u32 off, u32 bytes, void **p1, u32 *n1, void **p2, u32 *n2, u32 flags)
{
    if (!p1 || !n1) return E_INVALIDARG;
    *p1 = NULL; *n1 = 0;
    if (p2) *p2 = NULL;
    if (n2) *n2 = 0;
    if (b->primary) return DSERR_PRIOLEVELNEEDED;           /* DSSCL_WRITEPRIMARY is not offered */
    u32 size = b->data->size;
    if (flags & DSBLOCK_FROMWRITECURSOR) { ulock(&b->ds->lk); buf_cursors(b, NULL, &off, NULL); uunlock(&b->ds->lk); }
    if (flags & DSBLOCK_ENTIREBUFFER) bytes = size;
    if (off >= size || bytes > size || !bytes) return E_INVALIDARG;
    *p1 = b->data->p + off;
    if (off + bytes <= size) { *n1 = bytes; return DS_OK; }
    *n1 = size - off;
    if (p2 && n2) { *p2 = b->data->p; *n2 = bytes - *n1; }
    return DS_OK;
}
static HRESULT WINAPI buf_play(dsbuf *b, u32 r1, u32 prio, u32 flags)
{
    (void)r1; (void)prio;
    if (b->primary) { if (!b->prim_t0) b->prim_t0 = tick_ms(); return DS_OK; }
    dsound *d = b->ds;
    HRESULT r = DS_OK;
    ulock(&d->lk);
    b->looping = (flags & DSBPLAY_LOOPING) != 0;
    if (!b->playing) r = buf_start(b);
    uunlock(&d->lk);
    return r;
}
static HRESULT WINAPI buf_setpos(dsbuf *b, u32 pos)
{
    if (b->primary) return DSERR_INVALIDCALL;
    if (pos >= b->data->size) return E_INVALIDARG;
    pos -= pos % b->f.block;
    dsound *d = b->ds;
    ulock(&d->lk);
    if (b->playing) {                                       /* restart the stream at the new place */
        buf_close_stream(b);
        b->playing = 0;
        b->pos = pos;
        buf_start(b);
    } else b->pos = pos;
    uunlock(&d->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_setformat(dsbuf *b, const WAVEFORMATEX_ *w)
{
    if (!b->primary) return DSERR_INVALIDCALL;
    if (b->ds->level < DSSCL_PRIORITY) return DSERR_PRIOLEVELNEEDED;
    mfmt_t f;
    if (!m_parse_wfx(w, &f)) return DSERR_BADFORMAT;
    memcpy(&b->ds->prim_fmt, w, sizeof(WAVEFORMATEX_));
    b->ds->prim_fmt.wFormatTag = f.is_float ? WAVE_FORMAT_IEEE_FLOAT_ : WAVE_FORMAT_PCM_;
    b->ds->prim_fmt.cbSize = 0;
    return DS_OK;
}
static void reapply_all(dsound *d) { for (dsbuf *x = d->bufs; x; x = x->next) buf_apply_volume(x); }
static HRESULT WINAPI buf_setvolume(dsbuf *b, LONG_ v)
{
    if (!(b->flags & DSBCAPS_CTRLVOLUME)) return DSERR_CONTROLUNAVAIL;
    if (v > 0 || v < DSBVOLUME_MIN) return E_INVALIDARG;
    ulock(&b->ds->lk);
    if (b->primary) { b->ds->prim_volume = v; reapply_all(b->ds); }
    else { b->volume = v; buf_apply_volume(b); }
    uunlock(&b->ds->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_setpan(dsbuf *b, LONG_ v)
{
    if (!(b->flags & DSBCAPS_CTRLPAN)) return DSERR_CONTROLUNAVAIL;
    if (v < DSBPAN_LEFT || v > DSBPAN_RIGHT) return E_INVALIDARG;
    ulock(&b->ds->lk);
    if (b->primary) b->ds->prim_pan = v;
    else { b->pan = v; buf_apply_volume(b); }
    uunlock(&b->ds->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_setfreq(dsbuf *b, u32 f)
{
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY) || b->primary) return DSERR_CONTROLUNAVAIL;
    if (f != DSBFREQUENCY_ORIGINAL && (f < 100 || f > 200000)) return E_INVALIDARG;
    if (f && f < 1000) f = 1000;                            /* the mixer's range */
    if (f > 192000) f = 192000;
    ulock(&b->ds->lk);
    b->freq = f;
    if (b->h) KCALL(DsSndCtl, b->h, SNDCTL_SETRATE, f ? f : b->f.rate, 0, 0, 0);
    uunlock(&b->ds->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_stop(dsbuf *b)
{
    if (b->primary) return DS_OK;
    dsound *d = b->ds;
    ulock(&d->lk);
    if (b->playing) {
        buf_cursors(b, &b->pos, NULL, NULL);
        b->pos -= b->pos % b->f.block;
        b->playing = 0;
        buf_close_stream(b);
        fire_stop(b);
    }
    uunlock(&d->lk);
    return DS_OK;
}
static HRESULT WINAPI buf_unlock(dsbuf *b, void *p1, u32 n1, void *p2, u32 n2)
{
    if (b->primary) return DSERR_INVALIDCALL;
    u8 *s = b->data->p, *e = s + b->data->size;
    if (p1 && ((u8 *)p1 < s || (u8 *)p1 + n1 > e)) return E_INVALIDARG;
    if (p2 && ((u8 *)p2 < s || (u8 *)p2 + n2 > e)) return E_INVALIDARG;
    return DS_OK;                                           /* the data is read from the buffer's memory as it plays */
}
static HRESULT WINAPI buf_restore(dsbuf *b) { (void)b; return DS_OK; }
static HRESULT WINAPI buf_setfx(dsbuf *b, u32 n, void *desc, u32 *res)
{
    (void)desc;
    if (!(b->flags & DSBCAPS_CTRLFX)) return DSERR_CONTROLUNAVAIL;
    if (!n) return DS_OK;
    if (res) for (u32 i = 0; i < n; i++) res[i] = 2;        /* DSFXR_UNALLOCATED */
    return E_NOTIMPL;
}
static HRESULT WINAPI buf_acquire(dsbuf *b, u32 flags, u32 n, u32 *res) { (void)b; (void)flags; if (n && res) for (u32 i = 0; i < n; i++) res[i] = 0; return DS_OK; }
static HRESULT WINAPI buf_objinpath(dsbuf *b, const GUID *g, u32 i, const GUID *iid, void **out) { (void)b; (void)g; (void)i; (void)iid; if (out) *out = NULL; return (HRESULT)0x88780096 + 0x18; }   /* DSERR_OBJECTNOTFOUND */
static const void *const buf_vtbl[] = {
    buf_qi, buf_addref, buf_release, buf_getcaps, buf_getpos, buf_getformat, buf_getvolume, buf_getpan, buf_getfreq,
    buf_getstatus, buf_initialize, buf_lock, buf_play, buf_setpos, buf_setformat, buf_setvolume, buf_setpan, buf_setfreq,
    buf_stop, buf_unlock, buf_restore, buf_setfx, buf_acquire, buf_objinpath,
};

/* ---- IDirectSoundNotify ---- */
static HRESULT WINAPI nt_qi(void *p, const IID *iid, void **out) { return buf_qi_(BUF_FROM(p, notify_vtbl), iid, out); }
static u32 WINAPI nt_addref(void *p) { return m_inc(&BUF_FROM(p, notify_vtbl)->refs); }
static u32 WINAPI nt_release(void *p) { return buf_release_(BUF_FROM(p, notify_vtbl)); }
static HRESULT WINAPI nt_set(void *p, u32 n, const DSBPOSITIONNOTIFY_ *pn)
{
    dsbuf *b = BUF_FROM(p, notify_vtbl);
    if (n && !pn) return E_INVALIDARG;
    if (n > MAXNOTIFY) return E_OUTOFMEMORY;
    if (b->playing) return DSERR_INVALIDCALL;
    for (u32 i = 0; i < n; i++) if (pn[i].dwOffset != DSBPN_OFFSETSTOP && pn[i].dwOffset >= b->data->size) return E_INVALIDARG;
    ulock(&b->ds->lk);
    memcpy(b->notify, pn, sizeof *pn * n);
    b->nnotify = n;
    uunlock(&b->ds->lk);
    return DS_OK;
}
static const void *const nt_vtbl[] = { nt_qi, nt_addref, nt_release, nt_set };

/* ---- IDirectSound3DBuffer: parameters are kept, the sound is not changed (yet) ---- */
#define B3D(p) BUF_FROM(p, b3d_vtbl)
static HRESULT WINAPI b3_qi(void *p, const IID *iid, void **out) { return buf_qi_(B3D(p), iid, out); }
static u32 WINAPI b3_addref(void *p) { return m_inc(&B3D(p)->refs); }
static u32 WINAPI b3_release(void *p) { return buf_release_(B3D(p)); }
static HRESULT WINAPI b3_getall(void *p, DS3DBUFFER_ *o) { if (!o || o->dwSize < sizeof *o) return E_INVALIDARG; *o = B3D(p)->b3d; return DS_OK; }
static HRESULT WINAPI b3_getangles(void *p, u32 *in, u32 *out) { if (in) *in = B3D(p)->b3d.dwInsideConeAngle; if (out) *out = B3D(p)->b3d.dwOutsideConeAngle; return DS_OK; }
static HRESULT WINAPI b3_getvec(D3DVECTOR_ *src, D3DVECTOR_ *o) { if (!o) return E_INVALIDARG; *o = *src; return DS_OK; }
static HRESULT WINAPI b3_getorient(void *p, D3DVECTOR_ *o) { return b3_getvec(&B3D(p)->b3d.vConeOrientation, o); }
static HRESULT WINAPI b3_getconevol(void *p, LONG_ *v) { if (!v) return E_INVALIDARG; *v = B3D(p)->b3d.lConeOutsideVolume; return DS_OK; }
static HRESULT WINAPI b3_getmax(void *p, float *v) { if (!v) return E_INVALIDARG; *v = B3D(p)->b3d.flMaxDistance; return DS_OK; }
static HRESULT WINAPI b3_getmin(void *p, float *v) { if (!v) return E_INVALIDARG; *v = B3D(p)->b3d.flMinDistance; return DS_OK; }
static HRESULT WINAPI b3_getmode(void *p, u32 *v) { if (!v) return E_INVALIDARG; *v = B3D(p)->b3d.dwMode; return DS_OK; }
static HRESULT WINAPI b3_getpos(void *p, D3DVECTOR_ *o) { return b3_getvec(&B3D(p)->b3d.vPosition, o); }
static HRESULT WINAPI b3_getvel(void *p, D3DVECTOR_ *o) { return b3_getvec(&B3D(p)->b3d.vVelocity, o); }
static HRESULT WINAPI b3_setall(void *p, const DS3DBUFFER_ *v, u32 a) { (void)a; if (!v || v->dwSize < sizeof *v) return E_INVALIDARG; B3D(p)->b3d = *v; return DS_OK; }
static HRESULT WINAPI b3_setangles(void *p, u32 in, u32 out, u32 a) { (void)a; B3D(p)->b3d.dwInsideConeAngle = in; B3D(p)->b3d.dwOutsideConeAngle = out; return DS_OK; }
static HRESULT WINAPI b3_setorient(void *p, float x, float y, float z, u32 a) { (void)a; B3D(p)->b3d.vConeOrientation = (D3DVECTOR_){ x, y, z }; return DS_OK; }
static HRESULT WINAPI b3_setconevol(void *p, LONG_ v, u32 a) { (void)a; B3D(p)->b3d.lConeOutsideVolume = v; return DS_OK; }
static HRESULT WINAPI b3_setmax(void *p, float v, u32 a) { (void)a; B3D(p)->b3d.flMaxDistance = v; return DS_OK; }
static HRESULT WINAPI b3_setmin(void *p, float v, u32 a) { (void)a; B3D(p)->b3d.flMinDistance = v; return DS_OK; }
static HRESULT WINAPI b3_setmode(void *p, u32 v, u32 a) { (void)a; B3D(p)->b3d.dwMode = v; return DS_OK; }
static HRESULT WINAPI b3_setpos(void *p, float x, float y, float z, u32 a) { (void)a; B3D(p)->b3d.vPosition = (D3DVECTOR_){ x, y, z }; return DS_OK; }
static HRESULT WINAPI b3_setvel(void *p, float x, float y, float z, u32 a) { (void)a; B3D(p)->b3d.vVelocity = (D3DVECTOR_){ x, y, z }; return DS_OK; }
static const void *const b3d_vtbl[] = {
    b3_qi, b3_addref, b3_release, b3_getall, b3_getangles, b3_getorient, b3_getconevol, b3_getmax, b3_getmin, b3_getmode,
    b3_getpos, b3_getvel, b3_setall, b3_setangles, b3_setorient, b3_setconevol, b3_setmax, b3_setmin, b3_setmode, b3_setpos, b3_setvel,
};

/* ---- IDirectSound3DListener (from the primary buffer) ---- */
#define L3D(p) BUF_FROM(p, l3d_vtbl)
static HRESULT WINAPI l3_qi(void *p, const IID *iid, void **out) { return buf_qi_(L3D(p), iid, out); }
static u32 WINAPI l3_addref(void *p) { return m_inc(&L3D(p)->refs); }
static u32 WINAPI l3_release(void *p) { return buf_release_(L3D(p)); }
static HRESULT WINAPI l3_getall(void *p, DS3DLISTENER_ *o) { if (!o || o->dwSize < sizeof *o) return E_INVALIDARG; *o = L3D(p)->l3d; return DS_OK; }
static HRESULT WINAPI l3_getf(float *src, float *o) { if (!o) return E_INVALIDARG; *o = *src; return DS_OK; }
static HRESULT WINAPI l3_getdist(void *p, float *o) { return l3_getf(&L3D(p)->l3d.flDistanceFactor, o); }
static HRESULT WINAPI l3_getdoppler(void *p, float *o) { return l3_getf(&L3D(p)->l3d.flDopplerFactor, o); }
static HRESULT WINAPI l3_getorient(void *p, D3DVECTOR_ *f, D3DVECTOR_ *t) { if (!f || !t) return E_INVALIDARG; *f = L3D(p)->l3d.vOrientFront; *t = L3D(p)->l3d.vOrientTop; return DS_OK; }
static HRESULT WINAPI l3_getpos(void *p, D3DVECTOR_ *o) { return b3_getvec(&L3D(p)->l3d.vPosition, o); }
static HRESULT WINAPI l3_getroll(void *p, float *o) { return l3_getf(&L3D(p)->l3d.flRolloffFactor, o); }
static HRESULT WINAPI l3_getvel(void *p, D3DVECTOR_ *o) { return b3_getvec(&L3D(p)->l3d.vVelocity, o); }
static HRESULT WINAPI l3_setall(void *p, const DS3DLISTENER_ *v, u32 a) { (void)a; if (!v || v->dwSize < sizeof *v) return E_INVALIDARG; L3D(p)->l3d = *v; return DS_OK; }
static HRESULT WINAPI l3_setdist(void *p, float v, u32 a) { (void)a; L3D(p)->l3d.flDistanceFactor = v; return DS_OK; }
static HRESULT WINAPI l3_setdoppler(void *p, float v, u32 a) { (void)a; L3D(p)->l3d.flDopplerFactor = v; return DS_OK; }
static HRESULT WINAPI l3_setorient(void *p, float x, float y, float z, float tx, float ty, float tz, u32 a)
{
    (void)a;
    L3D(p)->l3d.vOrientFront = (D3DVECTOR_){ x, y, z };
    L3D(p)->l3d.vOrientTop = (D3DVECTOR_){ tx, ty, tz };
    return DS_OK;
}
static HRESULT WINAPI l3_setpos(void *p, float x, float y, float z, u32 a) { (void)a; L3D(p)->l3d.vPosition = (D3DVECTOR_){ x, y, z }; return DS_OK; }
static HRESULT WINAPI l3_setroll(void *p, float v, u32 a) { (void)a; L3D(p)->l3d.flRolloffFactor = v; return DS_OK; }
static HRESULT WINAPI l3_setvel(void *p, float x, float y, float z, u32 a) { (void)a; L3D(p)->l3d.vVelocity = (D3DVECTOR_){ x, y, z }; return DS_OK; }
static HRESULT WINAPI l3_commit(void *p) { (void)p; return DS_OK; }
static const void *const l3d_vtbl[] = {
    l3_qi, l3_addref, l3_release, l3_getall, l3_getdist, l3_getdoppler, l3_getorient, l3_getpos, l3_getroll, l3_getvel,
    l3_setall, l3_setdist, l3_setdoppler, l3_setorient, l3_setpos, l3_setroll, l3_setvel, l3_commit,
};

static dsbuf *buf_new(dsound *d, u32 flags)
{
    dsbuf *b = proc_alloc(sizeof *b);
    if (!b) return NULL;
    memset(b, 0, sizeof *b);
    b->vtbl = buf_vtbl; b->notify_vtbl = nt_vtbl; b->b3d_vtbl = b3d_vtbl; b->l3d_vtbl = l3d_vtbl;
    b->refs = 1;
    b->ds = d;
    b->flags = flags;
    b->b3d.dwSize = sizeof b->b3d; b->b3d.dwInsideConeAngle = b->b3d.dwOutsideConeAngle = 360;
    b->b3d.vConeOrientation.z = 1; b->b3d.flMinDistance = 1; b->b3d.flMaxDistance = 1e9f;
    b->l3d.dwSize = sizeof b->l3d; b->l3d.vOrientFront.z = 1; b->l3d.vOrientTop.y = 1;
    b->l3d.flDistanceFactor = b->l3d.flRolloffFactor = b->l3d.flDopplerFactor = 1;
    m_inc(&d->refs);
    return b;
}

/* ==== IDirectSound8 ============================================================================== */
static HRESULT WINAPI ds_qi(dsound *d, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDirectSound_) || (d->is8 && guid_eq(iid, &IID_IDirectSound8_))) {
        m_inc(&d->refs); *out = d; return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI ds_addref(dsound *d) { return m_inc(&d->refs); }
static u32 ds_release_(dsound *d)
{
    u32 r = m_dec(&d->refs);
    if (r) return r;
    if (d->thread) { d->quit = 1; m_set(d->event); m_wait(d->thread, 2000); m_close(d->thread); m_close(d->event); }
    proc_free(d);
    return 0;
}
static u32 WINAPI ds_release(dsound *d) { return ds_release_(d); }
static HRESULT WINAPI ds_createbuffer(dsound *d, const DSBUFFERDESC_ *desc, void **out, IUnknown *outer)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!desc || (desc->dwSize != sizeof(DSBUFFERDESC_) && desc->dwSize != 24)) return E_INVALIDARG;
    if (outer) return CLASS_E_NOAGGREGATION;
    if (!d->inited) return DSERR_UNINITIALIZED;
    u32 flags = desc->dwFlags;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        if (desc->dwBufferBytes || desc->lpwfxFormat || (flags & (DSBCAPS_CTRLFREQUENCY | DSBCAPS_CTRLFX | DSBCAPS_CTRLPOSITIONNOTIFY)))
            return E_INVALIDARG;
        dsbuf *b = buf_new(d, flags);
        if (!b) return E_OUTOFMEMORY;
        b->primary = 1;
        *out = b;
        return DS_OK;
    }
    mfmt_t f;
    if (!desc->lpwfxFormat || !m_parse_wfx(desc->lpwfxFormat, &f)) return DSERR_BADFORMAT;
    if (desc->dwBufferBytes < 4 || desc->dwBufferBytes > 0x0FFFFFFF) return E_INVALIDARG;
    if ((flags & DSBCAPS_CTRL3D) && f.channels != 1) return E_INVALIDARG;
    dsbuf *b = buf_new(d, flags);
    if (!b) return E_OUTOFMEMORY;
    b->f = f;
    memcpy(&b->wfx, desc->lpwfxFormat, sizeof(WAVEFORMATEX_));
    b->wfx.cbSize = 0;
    u32 size = desc->dwBufferBytes - desc->dwBufferBytes % f.block;
    b->data = proc_alloc(sizeof *b->data);
    if (b->data) { b->data->refs = 1; b->data->size = size; b->data->p = proc_alloc(size); }
    if (!b->data || !b->data->p) { if (b->data) proc_free(b->data); b->data = NULL; buf_release_(b); return E_OUTOFMEMORY; }
    memset(b->data->p, f.bits == 8 && !f.is_float ? 0x80 : 0, size);
    ulock(&d->lk);
    b->next = d->bufs; d->bufs = b;
    uunlock(&d->lk);
    *out = b;
    return DS_OK;
}
typedef struct {
    u32 dwSize, dwFlags, dwMinSecondarySampleRate, dwMaxSecondarySampleRate, dwPrimaryBuffers, dwMaxHwMixingAllBuffers,
        dwMaxHwMixingStaticBuffers, dwMaxHwMixingStreamingBuffers, dwFreeHwMixingAllBuffers, dwFreeHwMixingStaticBuffers,
        dwFreeHwMixingStreamingBuffers, dwMaxHw3DAllBuffers, dwMaxHw3DStaticBuffers, dwMaxHw3DStreamingBuffers,
        dwFreeHw3DAllBuffers, dwFreeHw3DStaticBuffers, dwFreeHw3DStreamingBuffers, dwTotalHwMemBytes, dwFreeHwMemBytes,
        dwMaxContigFreeHwMemBytes, dwUnlockTransferRateHwBuffers, dwPlayCpuOverheadSwBuffers, dwReserved1, dwReserved2;
} DSCAPS_;
static HRESULT WINAPI ds_getcaps(dsound *d, DSCAPS_ *c)
{
    if (!c || c->dwSize < sizeof *c) return E_INVALIDARG;
    if (!d->inited) return DSERR_UNINITIALIZED;
    memset((u8 *)c + 4, 0, sizeof *c - 4);
    /* DSCAPS_PRIMARYMONO|STEREO|8BIT|16BIT, CONTINUOUSRATE, SECONDARYMONO|STEREO|8BIT|16BIT */
    c->dwFlags = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x100 | 0x200 | 0x400 | 0x800;
    c->dwMinSecondarySampleRate = 1000;
    c->dwMaxSecondarySampleRate = 192000;
    c->dwPrimaryBuffers = 1;
    return DS_OK;
}
static HRESULT WINAPI ds_duplicate(dsound *d, dsbuf *src, void **out)
{
    if (!src || !out) return E_INVALIDARG;
    *out = NULL;
    if (src->primary) return DSERR_INVALIDCALL;
    dsbuf *b = buf_new(d, src->flags & ~DSBCAPS_CTRLFX);
    if (!b) return E_OUTOFMEMORY;
    b->f = src->f; b->wfx = src->wfx; b->volume = src->volume; b->pan = src->pan; b->freq = src->freq;
    b->data = src->data;
    m_inc(&b->data->refs);
    ulock(&d->lk);
    b->next = d->bufs; d->bufs = b;
    uunlock(&d->lk);
    *out = b;
    return DS_OK;
}
static HRESULT WINAPI ds_setcoop(dsound *d, void *hwnd, u32 level)
{
    (void)hwnd;
    if (!d->inited) return DSERR_UNINITIALIZED;
    if (level < 1 || level > 4) return E_INVALIDARG;
    d->level = level;
    return DS_OK;
}
static HRESULT WINAPI ds_compact(dsound *d) { return d->inited ? DS_OK : DSERR_UNINITIALIZED; }
static HRESULT WINAPI ds_getspeaker(dsound *d, u32 *c) { if (!c) return E_INVALIDARG; *c = d->speaker; return DS_OK; }
static HRESULT WINAPI ds_setspeaker(dsound *d, u32 c) { d->speaker = c; return DS_OK; }
static HRESULT WINAPI ds_initialize(dsound *d, const GUID *dev)
{
    if (d->inited) return DSERR_ALREADYINITIALIZED;
    if (dev && !guid_eq(dev, &DSDEVID_DefaultPlayback_) && !guid_eq(dev, &DSDEVID_DefaultVoicePlayback_) && !guid_eq(dev, &DSDEV_Portals_))
        return DSERR_NODRIVER;
    if (!card_present()) return DSERR_NODRIVER;
    d->inited = 1;
    return DS_OK;
}
static HRESULT WINAPI ds_verify(dsound *d, u32 *c) { (void)d; if (!c) return E_INVALIDARG; *c = 0; return DS_OK; }   /* DS_UNCERTIFIED */
static const void *const ds_vtbl[] = {
    ds_qi, ds_addref, ds_release, ds_createbuffer, ds_getcaps, ds_duplicate, ds_setcoop, ds_compact, ds_getspeaker,
    ds_setspeaker, ds_initialize, ds_verify,
};

static dsound *ds_new(int is8)
{
    dsound *d = proc_alloc(sizeof *d);
    if (!d) return NULL;
    memset(d, 0, sizeof *d);
    d->vtbl = ds_vtbl; d->refs = 1; d->is8 = is8; d->level = 1;
    d->speaker = 0x00000004;                                /* DSSPEAKER_STEREO */
    WAVEFORMATEX_ *w = &d->prim_fmt;                        /* the primary buffer's default: 22 kHz 8-bit stereo, as Windows */
    w->wFormatTag = WAVE_FORMAT_PCM_; w->nChannels = 2; w->nSamplesPerSec = 22050; w->wBitsPerSample = 8;
    w->nBlockAlign = 2; w->nAvgBytesPerSec = 44100;
    return d;
}

/* ==== dsound.dll ================================================================================== */
static HRESULT create(const GUID *dev, void **out, IUnknown *outer, int is8)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    dsound *d = ds_new(is8);
    if (!d) return E_OUTOFMEMORY;
    HRESULT r = ds_initialize(d, dev);
    if (FAILED(r)) { ds_release_(d); return r; }
    *out = d;
    return DS_OK;
}
static HRESULT WINAPI DirectSoundCreate(const GUID *dev, void **out, IUnknown *outer) { return create(dev, out, outer, 0); }
static HRESULT WINAPI DirectSoundCreate8(const GUID *dev, void **out, IUnknown *outer) { return create(dev, out, outer, 1); }
typedef BOOL (WINAPI *ds_enum_w)(GUID *, const wchar *, const wchar *, void *);
typedef BOOL (WINAPI *ds_enum_a)(GUID *, const char *, const char *, void *);
static void device_name(char *b, int n)
{
    snd_info i;
    memset(&i, 0, sizeof i);
    KCALL(DsSndInfo, KA(&i), 0, 0, 0, 0, 0);
    fmt_snprintf(b, (size_t)n, "Speakers (%s)", i.desc[0] ? i.desc : "High Definition Audio");
}
static HRESULT WINAPI DirectSoundEnumerateW(ds_enum_w cb, void *ctx)
{
    if (!cb) return E_INVALIDARG;
    if (!card_present()) return DS_OK;
    char n[96]; wchar w[96];
    GUID g = DSDEV_Portals_;
    if (!cb(NULL, (const wchar *)L"Primary Sound Driver", (const wchar *)L"", ctx)) return DS_OK;
    device_name(n, sizeof n); a2w_(n, w, 96);
    cb(&g, w, (const wchar *)L"{0.0.0.00000000}.{8f2a5c31-6d4e-4b7a-9c10-5a0b7e3d2f41}", ctx);
    return DS_OK;
}
static HRESULT WINAPI DirectSoundEnumerateA(ds_enum_a cb, void *ctx)
{
    if (!cb) return E_INVALIDARG;
    if (!card_present()) return DS_OK;
    char n[96];
    GUID g = DSDEV_Portals_;
    if (!cb(NULL, "Primary Sound Driver", "", ctx)) return DS_OK;
    device_name(n, sizeof n);
    cb(&g, n, "{0.0.0.00000000}.{8f2a5c31-6d4e-4b7a-9c10-5a0b7e3d2f41}", ctx);
    return DS_OK;
}
static HRESULT WINAPI GetDeviceID(const GUID *src, GUID *dst)
{
    if (!src || !dst) return E_INVALIDARG;
    if (guid_eq(src, &DSDEVID_DefaultPlayback_) || guid_eq(src, &DSDEVID_DefaultVoicePlayback_) || guid_eq(src, &DSDEV_Portals_)) {
        if (!card_present()) return DSERR_NODRIVER;
        *dst = DSDEV_Portals_;
        return DS_OK;
    }
    if (guid_eq(src, &DSDEVID_DefaultCapture_) || guid_eq(src, &DSDEVID_DefaultVoiceCapture_)) return DSERR_NODRIVER;
    *dst = *src;
    return DS_OK;
}
static HRESULT WINAPI DirectSoundCaptureCreate(const GUID *dev, void **out, IUnknown *outer)
{
    (void)dev; (void)outer;
    if (out) *out = NULL;
    m_log("[dsound] DirectSoundCapture is not available yet (use waveIn or WASAPI)\n");
    return DSERR_NODRIVER;
}
static HRESULT WINAPI DirectSoundCaptureEnumerateW(void *cb, void *ctx) { (void)cb; (void)ctx; return DS_OK; }
static HRESULT WINAPI DirectSoundCaptureEnumerateA(void *cb, void *ctx) { (void)cb; (void)ctx; return DS_OK; }

/* CoCreateInstance(CLSID_DirectSound(8)): an object that needs IDirectSound::Initialize */
static HRESULT WINAPI cf_qi(IClassFactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI cf_addref(IClassFactory *f) { (void)f; return 2; }
typedef struct { const void *vtbl; int is8; } dsfactory;
static HRESULT WINAPI cf_create(dsfactory *f, IUnknown *outer, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    dsound *d = ds_new(f->is8);
    if (!d) return E_OUTOFMEMORY;
    HRESULT r = ds_qi(d, iid, out);
    ds_release_(d);
    return r;
}
static HRESULT WINAPI cf_lock(IClassFactory *f, BOOL l) { (void)f; (void)l; return S_OK; }
static const void *const cf_vtbl[] = { cf_qi, cf_addref, cf_addref, cf_create, cf_lock };
static dsfactory fac7 = { cf_vtbl, 0 }, fac8 = { cf_vtbl, 1 };
static HRESULT dsound_class(const CLSID *clsid, const IID *iid, void **out)
{
    dsfactory *f = guid_eq(clsid, &CLSID_DirectSound_) ? &fac7 : guid_eq(clsid, &CLSID_DirectSound8_) ? &fac8 : NULL;
    if (!f) return CLASS_E_CLASSNOTAVAILABLE;
    return cf_qi((IClassFactory *)f, iid, out);
}
BUILTIN_CLASS_PROVIDER(dsound_class);
static HRESULT WINAPI DllGetClassObject(const CLSID *c, const IID *i, void **o) { if (!c || !i || !o) return E_POINTER; return dsound_class(c, i, o); }
static HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }

#define E(n) { #n, (void *)n }
static const export_t dsound_exports[] = {
    E(DirectSoundCaptureCreate), { "DirectSoundCaptureCreate8", (void *)DirectSoundCaptureCreate }, E(DirectSoundCaptureEnumerateA),
    E(DirectSoundCaptureEnumerateW), E(DirectSoundCreate), E(DirectSoundCreate8), E(DirectSoundEnumerateA), E(DirectSoundEnumerateW),
    E(DllCanUnloadNow), E(DllGetClassObject), E(GetDeviceID), { NULL, NULL }
};
USER_DLL(dsound, "dsound.dll", dsound_exports);

/* Programs built with Microsoft's dsound.lib import these by ordinal (the
 * loader asks through oleaut32's builtin_ordinal_name). */
const char *media_ordinal_name(const char *dll, u16 ord);
const char *xinput_ordinal_name(const char *dll, u16 ord) __attribute__((weak));       /* win32/xinput */
const char *media_ordinal_name(const char *dll, u16 ord)
{
    static const char *const t[] = { NULL, "DirectSoundCreate", "DirectSoundEnumerateA", "DirectSoundEnumerateW", "DllCanUnloadNow",
        "DllGetClassObject", "DirectSoundCaptureCreate", "DirectSoundCaptureEnumerateA", "DirectSoundCaptureEnumerateW", "GetDeviceID",
        "DirectSoundFullDuplexCreate", "DirectSoundCreate8", "DirectSoundCaptureCreate8" };
    if (stricmp_(dll, "dsound.dll")) return xinput_ordinal_name ? xinput_ordinal_name(dll, ord) : NULL;
    if (ord >= sizeof t / sizeof t[0]) return NULL;
    return t[ord];
}
