/*
 * mmdevapi.c - MMDevAPI and WASAPI (shared mode) for Windows programs, inside
 * portals.dll: the built-in COM class CLSID_MMDeviceEnumerator and what hangs
 * off it, on the kernel mixer streams that winmm uses (system calls
 * 0x1C00.., ../../winmm/wave_abi.h).
 *
 *   IMMDeviceEnumerator  one render endpoint ("Speakers (<card>)") and, if the
 *                        card can record, one capture endpoint; no card (the
 *                        null output) = no endpoints (E_NOTFOUND), as Windows.
 *   IMMDevice            Activate (IAudioClient/2/3, IAudioEndpointVolume),
 *                        OpenPropertyStore (PKEY_Device_FriendlyName, ...),
 *                        GetId, GetState; IMMEndpoint
 *   IAudioClient(2,3)    shared mode only: exclusive mode answers
 *                        AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED. Mix format
 *                        WAVEFORMATEXTENSIBLE float32 stereo at the device rate
 *                        (48 kHz). Any PCM/float format the mixer can convert
 *                        with AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, otherwise the
 *                        device rate and channel count (any sample type).
 *                        Event-driven (SetEventHandle: the kernel mixer sets the
 *                        event whenever it took data from the stream, once per
 *                        device period) or polling (GetCurrentPadding).
 *   IAudioRenderClient   GetBuffer hands out a buffer in the process;
 *                        ReleaseBuffer copies the frames into the kernel stream.
 *                        Padding = frames the mixer has not taken yet.
 *   IAudioCaptureClient  packets of up to one period from the kernel's input stream
 *   IAudioClock          the "heard" position (DMA position), bytes; frequency =
 *                        the stream's bytes per second
 *   ISimpleAudioVolume, IAudioStreamVolume: the stream's left/right volume
 *   IAudioEndpointVolume the master volume and mute of the mixer (system-wide)
 *   IAudioSessionControl a minimal session (state, names: accepted, not shown)
 *
 * Buffers: the kernel adds about 150 ms (the mixer keeps the DMA ring that far
 * ahead). The client buffer is at least 4 device periods (~85 ms) so that a
 * late mixer wake-up under emulation does not run the stream dry.
 * Also here: avrt.dll (AvSetMmThreadCharacteristics: a priority boost).
 */
#include "../media.h"
#include "../../winmm/wave_abi.h"

USER_SYSCALL(MmSndOpen, 0x1C00);
USER_SYSCALL(MmSndWrite, 0x1C01);
USER_SYSCALL(MmSndRead, 0x1C02);
USER_SYSCALL(MmSndPos, 0x1C03);
USER_SYSCALL(MmSndCtl, 0x1C05);
USER_SYSCALL(MmSndInfo, 0x1C06);
USER_SYSCALL(MmSndMaster, 0x1C08);

#define E_NOTFOUND_ ((HRESULT)0x80070490)
#define AUDCLNT_E_NOT_INITIALIZED ((HRESULT)0x88890001)
#define AUDCLNT_E_ALREADY_INITIALIZED ((HRESULT)0x88890002)
#define AUDCLNT_E_WRONG_ENDPOINT_TYPE ((HRESULT)0x88890003)
#define AUDCLNT_E_NOT_STOPPED ((HRESULT)0x88890005)
#define AUDCLNT_E_BUFFER_TOO_LARGE ((HRESULT)0x88890006)
#define AUDCLNT_E_OUT_OF_ORDER ((HRESULT)0x88890007)
#define AUDCLNT_E_UNSUPPORTED_FORMAT ((HRESULT)0x88890008)
#define AUDCLNT_E_INVALID_SIZE ((HRESULT)0x88890009)
#define AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED ((HRESULT)0x8889000E)
#define AUDCLNT_E_ENDPOINT_CREATE_FAILED ((HRESULT)0x8889000F)
#define AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED ((HRESULT)0x88890011)
#define AUDCLNT_E_EVENTHANDLE_NOT_SET ((HRESULT)0x88890014)
#define AUDCLNT_E_INVALID_DEVICE_PERIOD ((HRESULT)0x88890020)
#define AUDCLNT_S_BUFFER_EMPTY ((HRESULT)0x08890001)
#define AUDCLNT_SHAREMODE_SHARED 0
#define AUDCLNT_SHAREMODE_EXCLUSIVE 1
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#define AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY 1
#define AUDCLNT_BUFFERFLAGS_SILENT 2
#define DEVICE_STATE_ACTIVE 1
#define eRender 0
#define eCapture 1
#define eAll 2

DEFINE_GUID_(CLSID_MMDeviceEnumerator_, 0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID_(IID_IMMDeviceEnumerator_, 0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID_(IID_IMMDevice_, 0xD666063F, 0x1587, 0x4E43, 0x81, 0xF1, 0xB9, 0x48, 0xE8, 0x07, 0x36, 0x3F);
DEFINE_GUID_(IID_IMMDeviceCollection_, 0x0BD7A1BE, 0x7A1A, 0x44DB, 0x83, 0x97, 0xCC, 0x53, 0x92, 0x38, 0x7B, 0x5E);
DEFINE_GUID_(IID_IMMEndpoint_, 0x1BE09788, 0x6894, 0x4089, 0x85, 0x86, 0x9A, 0x2A, 0x6C, 0x26, 0x5A, 0xC5);
DEFINE_GUID_(IID_IPropertyStore_, 0x886D8EEB, 0x8CF2, 0x4446, 0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99);
DEFINE_GUID_(IID_IAudioClient_, 0x1CB9AD4C, 0xDBFA, 0x4C32, 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2);
DEFINE_GUID_(IID_IAudioClient2_, 0x726778CD, 0xF60A, 0x4EDA, 0x82, 0xDE, 0xE4, 0x76, 0x10, 0xCD, 0x78, 0xAA);
DEFINE_GUID_(IID_IAudioClient3_, 0x7ED4EE07, 0x8E67, 0x4CD4, 0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42);
DEFINE_GUID_(IID_IAudioRenderClient_, 0xF294ACFC, 0x3146, 0x4483, 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2);
DEFINE_GUID_(IID_IAudioCaptureClient_, 0xC8ADBD64, 0xE71E, 0x48A0, 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17);
DEFINE_GUID_(IID_IAudioClock_, 0xCD63314F, 0x3FBA, 0x4A1B, 0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7);
DEFINE_GUID_(IID_ISimpleAudioVolume_, 0x87CE5498, 0x68D6, 0x44E5, 0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8);
DEFINE_GUID_(IID_IAudioStreamVolume_, 0x93014887, 0x242D, 0x4068, 0x8A, 0x15, 0xCF, 0x5E, 0x93, 0xB9, 0x0F, 0xE3);
DEFINE_GUID_(IID_IAudioSessionControl_, 0xF4B1A599, 0x7266, 0x4319, 0xA8, 0xCA, 0xE7, 0x0A, 0xCB, 0x11, 0xE8, 0xCD);
DEFINE_GUID_(IID_IAudioEndpointVolume_, 0x5CDF2C82, 0x841E, 0x4546, 0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A);
DEFINE_GUID_(IID_IAudioEndpointVolumeEx_, 0x66E11784, 0xF695, 0x4F28, 0xA5, 0x05, 0xA7, 0x08, 0x00, 0x81, 0xA7, 0x8F);
DEFINE_GUID_(PKEY_Device_Guid_, 0xA45C254E, 0xDF1C, 0x4EFD, 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0);  /* pid 14 FriendlyName, 2 DeviceDesc */
DEFINE_GUID_(PKEY_DeviceInterface_Guid_, 0x026E516E, 0xB814, 0x414B, 0x83, 0xCD, 0x85, 0x6D, 0x6F, 0xEF, 0x48, 0x22);   /* pid 2 FriendlyName */
DEFINE_GUID_(PKEY_AudioEngine_DeviceFormat_Guid_, 0xF19F064D, 0x082C, 0x4E27, 0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C);  /* pid 0 */
DEFINE_GUID_(PKEY_AudioEndpoint_Guid_, 0x1DA5D803, 0xD492, 0x4EDD, 0x8C, 0x23, 0xE0, 0xC0, 0xFF, 0xEE, 0x7F, 0x0E);   /* pid 0 FormFactor, 3 PhysicalSpeakers */

/* ==== the endpoints ======================================================================== */
static snd_info info;
static int info_ok;
static void get_info(void) { if (!info_ok) { memset(&info, 0, sizeof info); MmSndInfo((u64)&info, 0, 0, 0, 0, 0); info_ok = 1; } }
static u32 mix_rate(void) { get_info(); return info.rate ? info.rate : 48000; }
#define DEV_PERIOD_FRAMES 1024u                     /* the mixer's period (drivers/audio/hda.c) */
static REFERENCE_TIME dev_period_hns(void) { return (REFERENCE_TIME)DEV_PERIOD_FRAMES * 10000000 / mix_rate(); }

typedef struct mmdev { const void *vtbl; const void *ep_vtbl; int flow; } mmdev;
static mmdev devs[2];
static const char *const dev_ids[2] = {
    "{0.0.0.00000000}.{8f2a5c31-6d4e-4b7a-9c10-5a0b7e3d2f41}",
    "{0.0.1.00000000}.{8f2a5c31-6d4e-4b7a-9c10-5a0b7e3d2f42}",
};
static int dev_present(int flow) { get_info(); return info.present && (flow == eRender || info.capture); }

static void mix_wfx(WAVEFORMATEXTENSIBLE_ *x)
{
    memset(x, 0, sizeof *x);
    x->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE_;
    x->Format.nChannels = 2;
    x->Format.nSamplesPerSec = mix_rate();
    x->Format.wBitsPerSample = 32;
    x->Format.nBlockAlign = 8;
    x->Format.nAvgBytesPerSec = x->Format.nSamplesPerSec * 8;
    x->Format.cbSize = 22;
    x->wValidBitsPerSample = 32;
    x->dwChannelMask = 3;                                   /* SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT */
    x->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT_;
}

/* ---- IPropertyStore of a device ---- */
typedef struct { const void *vtbl; volatile u32 refs; int flow; } pstore;
static HRESULT WINAPI ps_qi(pstore *p, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IPropertyStore_)) { *out = p; m_inc(&p->refs); return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI ps_addref(pstore *p) { return m_inc(&p->refs); }
static u32 WINAPI ps_release(pstore *p) { u32 r = m_dec(&p->refs); if (!r) proc_free(p); return r; }
#define NPROPS 6
static void prop_key(int i, PROPERTYKEY_ *k)
{
    static const struct { const GUID *g; u32 pid; } t[NPROPS] = {
        { &PKEY_Device_Guid_, 14 }, { &PKEY_Device_Guid_, 2 }, { &PKEY_DeviceInterface_Guid_, 2 },
        { &PKEY_AudioEngine_DeviceFormat_Guid_, 0 }, { &PKEY_AudioEndpoint_Guid_, 0 }, { &PKEY_AudioEndpoint_Guid_, 3 },
    };
    k->fmtid = *t[i].g; k->pid = t[i].pid;
}
static HRESULT WINAPI ps_count(pstore *p, u32 *n) { (void)p; if (!n) return E_POINTER; *n = NPROPS; return S_OK; }
static HRESULT WINAPI ps_getat(pstore *p, u32 i, PROPERTYKEY_ *k) { (void)p; if (!k) return E_POINTER; if (i >= NPROPS) return E_INVALIDARG; prop_key((int)i, k); return S_OK; }
static HRESULT WINAPI ps_getvalue(pstore *p, const PROPERTYKEY_ *k, PROPVARIANT_M *v)
{
    if (!k || !v) return E_POINTER;
    memset(v, 0, sizeof *v);
    get_info();
    char b[96];
    const char *card = info.desc[0] ? info.desc : "High Definition Audio";
    if (guid_eq(&k->fmtid, &PKEY_Device_Guid_) && k->pid == 14) {             /* FriendlyName */
        fmt_snprintf(b, sizeof b, "%s (%s)", p->flow == eRender ? "Speakers" : "Microphone", card);
        v->vt = VT_LPWSTR_; v->v.pwsz = m_wdup(b);
    } else if (guid_eq(&k->fmtid, &PKEY_Device_Guid_) && k->pid == 2) {       /* DeviceDesc */
        v->vt = VT_LPWSTR_; v->v.pwsz = m_wdup(p->flow == eRender ? "Speakers" : "Microphone");
    } else if (guid_eq(&k->fmtid, &PKEY_DeviceInterface_Guid_) && k->pid == 2) {
        v->vt = VT_LPWSTR_; v->v.pwsz = m_wdup(card);
    } else if (guid_eq(&k->fmtid, &PKEY_AudioEngine_DeviceFormat_Guid_) && k->pid == 0) {
        WAVEFORMATEXTENSIBLE_ *x = CoTaskMemAlloc(sizeof *x);
        if (!x) return E_OUTOFMEMORY;
        mix_wfx(x);
        x->Format.wBitsPerSample = 16; x->Format.nBlockAlign = 4; x->Format.nAvgBytesPerSec = x->Format.nSamplesPerSec * 4;
        x->wValidBitsPerSample = 16; x->SubFormat = KSDATAFORMAT_SUBTYPE_PCM_;
        v->vt = VT_BLOB_; v->v.blob.cb = sizeof *x; v->v.blob.data = (u8 *)x;
    } else if (guid_eq(&k->fmtid, &PKEY_AudioEndpoint_Guid_) && k->pid == 0) {
        v->vt = VT_UI4_; v->v.ul = p->flow == eRender ? 1 : 4;                  /* Speakers / Microphone */
    } else if (guid_eq(&k->fmtid, &PKEY_AudioEndpoint_Guid_) && k->pid == 3) {
        v->vt = VT_UI4_; v->v.ul = 3;
    }
    return S_OK;                                                            /* unknown keys: VT_EMPTY */
}
static HRESULT WINAPI ps_setvalue(pstore *p, const PROPERTYKEY_ *k, const PROPVARIANT_M *v) { (void)p; (void)k; (void)v; return E_ACCESSDENIED; }
static HRESULT WINAPI ps_commit(pstore *p) { (void)p; return E_ACCESSDENIED; }
static const void *const pstore_vtbl[] = { ps_qi, ps_addref, ps_release, ps_count, ps_getat, ps_getvalue, ps_setvalue, ps_commit };

/* ---- IAudioEndpointVolume (the mixer's master volume) ---- */
typedef struct { const void *vtbl; volatile u32 refs; void *cb[8]; } epvol;
static HRESULT WINAPI ev_qi(epvol *e, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IAudioEndpointVolume_) || guid_eq(iid, &IID_IAudioEndpointVolumeEx_)) {
        *out = e; m_inc(&e->refs); return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI ev_addref(epvol *e) { return m_inc(&e->refs); }
static u32 WINAPI ev_release(epvol *e) { u32 r = m_dec(&e->refs); if (!r) proc_free(e); return r; }
static HRESULT WINAPI ev_register(epvol *e, void *cb)
{
    if (!cb) return E_POINTER;
    for (int i = 0; i < 8; i++) if (!e->cb[i]) { e->cb[i] = cb; ((IUnknown *)cb)->lpVtbl->AddRef(cb); return S_OK; }
    return E_OUTOFMEMORY;
}
static HRESULT WINAPI ev_unregister(epvol *e, void *cb)
{
    for (int i = 0; i < 8; i++) if (cb && e->cb[i] == cb) { e->cb[i] = NULL; ((IUnknown *)cb)->lpVtbl->Release(cb); return S_OK; }
    return E_INVALIDARG;
}
static HRESULT WINAPI ev_chcount(epvol *e, u32 *n) { (void)e; if (!n) return E_POINTER; *n = 2; return S_OK; }
static void master_get(u32 *vol, u32 *mute) { u32 o[2] = { 0xFFFF, 0 }; MmSndMaster(0, 0, 0, (u64)o, 0, 0); *vol = o[0]; *mute = o[1]; }
static HRESULT master_set_scalar(float s)
{
    if (!(s >= 0.0f && s <= 1.0f)) return E_INVALIDARG;
    MmSndMaster(1, (u64)(u32)(s * 65535.0f + 0.5f), 0, 0, 0, 0);
    return S_OK;
}
static float master_scalar(void) { u32 v, m; master_get(&v, &m); return (float)v / 65535.0f; }
static HRESULT WINAPI ev_setlevel(epvol *e, float db, const GUID *ctx)
{
    (void)e; (void)ctx;
    if (db > 0.0f || db < -96.0f) return E_INVALIDARG;
    return master_set_scalar(db <= -96.0f ? 0.0f : m_db_to_lin(db));
}
static HRESULT WINAPI ev_setscalar(epvol *e, float s, const GUID *ctx) { (void)e; (void)ctx; return master_set_scalar(s); }
static HRESULT WINAPI ev_getlevel(epvol *e, float *db) { (void)e; if (!db) return E_POINTER; *db = m_lin_to_db(master_scalar()); return S_OK; }
static HRESULT WINAPI ev_getscalar(epvol *e, float *s) { (void)e; if (!s) return E_POINTER; *s = master_scalar(); return S_OK; }
static HRESULT WINAPI ev_setchlevel(epvol *e, u32 ch, float db, const GUID *ctx) { if (ch >= 2) return E_INVALIDARG; return ev_setlevel(e, db, ctx); }
static HRESULT WINAPI ev_setchscalar(epvol *e, u32 ch, float s, const GUID *ctx) { if (ch >= 2) return E_INVALIDARG; return ev_setscalar(e, s, ctx); }
static HRESULT WINAPI ev_getchlevel(epvol *e, u32 ch, float *db) { if (ch >= 2) return E_INVALIDARG; return ev_getlevel(e, db); }
static HRESULT WINAPI ev_getchscalar(epvol *e, u32 ch, float *s) { if (ch >= 2) return E_INVALIDARG; return ev_getscalar(e, s); }
static HRESULT WINAPI ev_setmute(epvol *e, BOOL m, const GUID *ctx) { (void)e; (void)ctx; MmSndMaster(2, 0, m ? 1 : 0, 0, 0, 0); return S_OK; }
static HRESULT WINAPI ev_getmute(epvol *e, BOOL *m) { (void)e; if (!m) return E_POINTER; u32 v, mu; master_get(&v, &mu); *m = mu != 0; return S_OK; }
static HRESULT WINAPI ev_stepinfo(epvol *e, u32 *step, u32 *count) { (void)e; if (!step || !count) return E_POINTER; *count = 101; *step = (u32)(master_scalar() * 100.0f + 0.5f); return S_OK; }
static HRESULT WINAPI ev_stepup(epvol *e, const GUID *c) { (void)e; (void)c; float s = master_scalar() + 0.01f; return master_set_scalar(s > 1 ? 1 : s); }
static HRESULT WINAPI ev_stepdown(epvol *e, const GUID *c) { (void)e; (void)c; float s = master_scalar() - 0.01f; return master_set_scalar(s < 0 ? 0 : s); }
static HRESULT WINAPI ev_hwsupport(epvol *e, u32 *m) { (void)e; if (!m) return E_POINTER; *m = 0; return S_OK; }
static HRESULT WINAPI ev_range(epvol *e, float *mn, float *mx, float *inc)
{
    (void)e;
    if (!mn || !mx || !inc) return E_POINTER;
    *mn = -96.0f; *mx = 0.0f; *inc = 0.5f;
    return S_OK;
}
static HRESULT WINAPI ev_rangech(epvol *e, u32 ch, float *mn, float *mx, float *inc) { if (ch >= 2) return E_INVALIDARG; return ev_range(e, mn, mx, inc); }
static const void *const epvol_vtbl[] = {
    ev_qi, ev_addref, ev_release, ev_register, ev_unregister, ev_chcount, ev_setlevel, ev_setscalar, ev_getlevel, ev_getscalar,
    ev_setchlevel, ev_setchscalar, ev_getchlevel, ev_getchscalar, ev_setmute, ev_getmute, ev_stepinfo, ev_stepup, ev_stepdown,
    ev_hwsupport, ev_range, ev_rangech,
};

/* ==== IAudioClient ======================================================================== */
typedef struct aclient {
    const void *vtbl;                   /* IAudioClient3 */
    const void *rc_vtbl;                /* IAudioRenderClient */
    const void *cc_vtbl;                /* IAudioCaptureClient */
    const void *clk_vtbl;               /* IAudioClock */
    const void *sv_vtbl;                /* ISimpleAudioVolume */
    const void *stv_vtbl;               /* IAudioStreamVolume */
    const void *ses_vtbl;               /* IAudioSessionControl */
    volatile u32 refs;
    int flow, inited, started, event_mode;
    u32 flags;
    mfmt_t f;
    WAVEFORMATEXTENSIBLE_ wfx;
    u64 h;                              /* kernel stream handle */
    HANDLE event;
    u32 buffer_frames, period_frames;
    u8 *buf;                            /* render: GetBuffer's memory; capture: the current packet */
    u32 pending;                        /* render: frames given by GetBuffer; capture: frames of the packet */
    int pending_out;
    u64 frames_done;                    /* capture: frames handed out before this packet */
    u32 overflows;
    float vol, ch[8];
    int mute;
    ulock_t lk;
} aclient;
#define AC_FROM(p, field) ((aclient *)((u8 *)(p) - __builtin_offsetof(aclient, field)))

static void ac_apply_volume(aclient *a)
{
    if (!a->h) return;
    float l = a->mute ? 0 : a->vol * a->ch[0], r = a->mute ? 0 : a->vol * (a->f.channels > 1 ? a->ch[1] : a->ch[0]);
    u32 vl = (u32)(l * 65535.0f + 0.5f), vr = (u32)(r * 65535.0f + 0.5f);
    if (vl > 0xFFFF) vl = 0xFFFF;
    if (vr > 0xFFFF) vr = 0xFFFF;
    MmSndCtl(a->h, SNDCTL_SETVOL, vl | vr << 16, 0, 0, 0);
}

static HRESULT ac_qi_any(aclient *a, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    void *p = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IAudioClient_) || guid_eq(iid, &IID_IAudioClient2_) || guid_eq(iid, &IID_IAudioClient3_))
        p = &a->vtbl;
    if (!p) { *out = NULL; return E_NOINTERFACE; }
    m_inc(&a->refs);
    *out = p;
    return S_OK;
}
static u32 ac_release_any(aclient *a)
{
    u32 r = m_dec(&a->refs);
    if (r) return r;
    if (a->h) { MmSndCtl(a->h, SNDCTL_SETEVENT, 0, 0, 0, 0); m_close((HANDLE)a->h); }
    if (a->buf) proc_free(a->buf);
    proc_free(a);
    return 0;
}
static HRESULT WINAPI ac_qi(aclient *a, const IID *iid, void **out) { return ac_qi_any(a, iid, out); }
static u32 WINAPI ac_addref(aclient *a) { return m_inc(&a->refs); }
static u32 WINAPI ac_release(aclient *a) { return ac_release_any(a); }

/* Is f something the shared-mode engine takes as it is (S_OK), after conversion (S_FALSE), or not at all? */
static HRESULT check_format(const WAVEFORMATEX_ *w, mfmt_t *f, int autoconvert)
{
    if (!m_parse_wfx(w, f)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (f->rate == mix_rate() && f->channels == 2) return S_OK;
    return autoconvert ? S_OK : S_FALSE;
}

static HRESULT ac_init(aclient *a, u32 mode, u32 flags, REFERENCE_TIME dur, const WAVEFORMATEX_ *w, int period_frames_req)
{
    if (!w) return E_POINTER;
    if (mode == AUDCLNT_SHAREMODE_EXCLUSIVE) return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
    if (mode != AUDCLNT_SHAREMODE_SHARED) return E_INVALIDARG;
    if (a->inited) return AUDCLNT_E_ALREADY_INITIALIZED;
    if (flags & AUDCLNT_STREAMFLAGS_LOOPBACK) {
        m_log("[wasapi] loopback capture is not supported yet\n");
        return a->flow == eRender ? AUDCLNT_E_ENDPOINT_CREATE_FAILED : AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    }
    mfmt_t f;
    HRESULT r = check_format(w, &f, (flags & AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM) != 0);
    if (r != S_OK) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    /* buffer: what was asked, at least 4 device periods, and what the kernel stream can hold (1 MB) */
    u64 frames = dur > 0 ? (u64)((dur * (s64)f.rate + 9999999) / 10000000) : 0;
    u64 minf = (u64)DEV_PERIOD_FRAMES * 4 * f.rate / mix_rate();
    if (period_frames_req > 0 && (u64)period_frames_req * 4 > minf) minf = (u64)period_frames_req * 4;
    if (frames < minf) frames = minf;
    if (frames * f.block > (1u << 20)) frames = (1u << 20) / f.block;
    a->f = f;
    a->buffer_frames = (u32)frames;
    a->period_frames = (u32)((u64)DEV_PERIOD_FRAMES * f.rate / mix_rate());
    if (a->period_frames > a->buffer_frames) a->period_frames = a->buffer_frames;
    snd_fmt sf = { f.rate, f.channels, f.bits, f.is_float, f.block };
    u32 ms = (u32)(frames * 1000 / f.rate) + 2;
    u64 h = 0;
    u64 e = MmSndOpen(a->flow == eCapture ? 1 : 0, (u64)&sf, ms, (u64)&h, 0, 0);
    if (e || !h) { m_log("[wasapi] stream open failed (%u)\n", (u32)e); return AUDCLNT_E_ENDPOINT_CREATE_FAILED; }
    a->h = h;
    if (a->flow == eRender) MmSndCtl(h, SNDCTL_PAUSE, 0, 0, 0, 0);       /* nothing plays before Start */
    a->buf = proc_alloc((size_t)(a->flow == eRender ? a->buffer_frames : a->period_frames) * f.block + 64);
    if (!a->buf) { m_close((HANDLE)h); a->h = 0; return E_OUTOFMEMORY; }
    u32 wl = w->wFormatTag == WAVE_FORMAT_EXTENSIBLE_ ? sizeof(WAVEFORMATEXTENSIBLE_) : sizeof(WAVEFORMATEX_);
    memcpy(&a->wfx, w, wl);
    a->flags = flags;
    a->event_mode = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
    a->inited = 1;
    ac_apply_volume(a);
    m_log("[wasapi] %s stream %u Hz %u ch %u-bit%s, buffer %u frames, %s\n", a->flow == eRender ? "render" : "capture", f.rate,
          f.channels, f.bits, f.is_float ? " float" : "", a->buffer_frames, a->event_mode ? "event-driven" : "polling");
    return S_OK;
}
static HRESULT WINAPI ac_initialize(aclient *a, u32 mode, u32 flags, REFERENCE_TIME dur, REFERENCE_TIME period, const WAVEFORMATEX_ *w, const GUID *session)
{
    (void)session;
    if (mode == AUDCLNT_SHAREMODE_SHARED && period < 0) return AUDCLNT_E_INVALID_DEVICE_PERIOD;
    ulock(&a->lk);
    HRESULT r = ac_init(a, mode, flags, dur, w, 0);
    uunlock(&a->lk);
    return r;
}
static HRESULT WINAPI ac_getbuffersize(aclient *a, u32 *n)
{
    if (!n) return E_POINTER;
    if (!a->inited) return AUDCLNT_E_NOT_INITIALIZED;
    *n = a->buffer_frames;
    return S_OK;
}
static HRESULT WINAPI ac_latency(aclient *a, REFERENCE_TIME *t)
{
    if (!t) return E_POINTER;
    if (!a->inited) return AUDCLNT_E_NOT_INITIALIZED;
    *t = dev_period_hns() * 7;                                  /* the mixer runs ~7 periods ahead of the DMA position */
    return S_OK;
}
static u64 queued_bytes(aclient *a, u32 *underruns)
{
    snd_pos p;
    memset(&p, 0, sizeof p);
    MmSndPos(a->h, (u64)&p, 0, 0, 0, 0);
    if (underruns) *underruns = p.underruns;
    return p.queued;
}
static HRESULT WINAPI ac_padding(aclient *a, u32 *n)
{
    if (!n) return E_POINTER;
    if (!a->inited) return AUDCLNT_E_NOT_INITIALIZED;
    u64 q = queued_bytes(a, NULL) / a->f.block;
    if (a->flow == eCapture) { *n = q > a->buffer_frames ? a->buffer_frames : (u32)q; return S_OK; }   /* all captured frames waiting */
    *n = q > a->buffer_frames ? a->buffer_frames : (u32)q;
    return S_OK;
}
static HRESULT WINAPI ac_isformat(aclient *a, u32 mode, const WAVEFORMATEX_ *w, WAVEFORMATEX_ **closest)
{
    (void)a;
    if (!w) return E_POINTER;
    if (closest) *closest = NULL;
    if (mode == AUDCLNT_SHAREMODE_EXCLUSIVE) return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
    if (mode != AUDCLNT_SHAREMODE_SHARED) return E_INVALIDARG;
    if (!closest) return E_POINTER;
    mfmt_t f;
    HRESULT r = check_format(w, &f, 0);
    if (r == S_FALSE) {
        WAVEFORMATEXTENSIBLE_ *x = CoTaskMemAlloc(sizeof *x);
        if (!x) return E_OUTOFMEMORY;
        mix_wfx(x);
        *closest = &x->Format;
    }
    return r;
}
static HRESULT WINAPI ac_mixformat(aclient *a, WAVEFORMATEX_ **out)
{
    (void)a;
    if (!out) return E_POINTER;
    WAVEFORMATEXTENSIBLE_ *x = CoTaskMemAlloc(sizeof *x);
    if (!x) return E_OUTOFMEMORY;
    mix_wfx(x);
    *out = &x->Format;
    return S_OK;
}
static HRESULT WINAPI ac_period(aclient *a, REFERENCE_TIME *def, REFERENCE_TIME *min)
{
    (void)a;
    if (!def && !min) return E_POINTER;
    if (def) *def = dev_period_hns();
    if (min) *min = dev_period_hns();
    return S_OK;
}
static HRESULT WINAPI ac_start(aclient *a)
{
    ulock(&a->lk);
    HRESULT r = S_OK;
    if (!a->inited) r = AUDCLNT_E_NOT_INITIALIZED;
    else if (a->started) r = AUDCLNT_E_NOT_STOPPED;
    else if (a->event_mode && !a->event) r = AUDCLNT_E_EVENTHANDLE_NOT_SET;
    else {
        MmSndCtl(a->h, a->flow == eRender ? SNDCTL_RESUME : SNDCTL_START, 0, 0, 0, 0);
        a->started = 1;
        if (a->event && a->flow == eRender) m_set(a->event);
    }
    uunlock(&a->lk);
    return r;
}
static HRESULT WINAPI ac_stop(aclient *a)
{
    ulock(&a->lk);
    HRESULT r = S_OK;
    if (!a->inited) r = AUDCLNT_E_NOT_INITIALIZED;
    else if (!a->started) r = S_FALSE;
    else { MmSndCtl(a->h, a->flow == eRender ? SNDCTL_PAUSE : SNDCTL_STOP, 0, 0, 0, 0); a->started = 0; }
    uunlock(&a->lk);
    return r;
}
static HRESULT WINAPI ac_reset(aclient *a)
{
    ulock(&a->lk);
    HRESULT r = S_OK;
    if (!a->inited) r = AUDCLNT_E_NOT_INITIALIZED;
    else if (a->started) r = AUDCLNT_E_NOT_STOPPED;
    else if (a->pending_out) r = (HRESULT)0x8889000B;           /* AUDCLNT_E_BUFFER_OPERATION_PENDING */
    else { MmSndCtl(a->h, SNDCTL_RESET, 0, 0, 0, 0); a->frames_done = 0; }
    uunlock(&a->lk);
    return r;
}
static HRESULT WINAPI ac_seteventhandle(aclient *a, HANDLE e)
{
    if (!e) return E_INVALIDARG;
    if (!a->inited) return AUDCLNT_E_NOT_INITIALIZED;
    if (!a->event_mode) return AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
    if (MmSndCtl(a->h, SNDCTL_SETEVENT, (u64)e, 0, 0, 0)) return E_INVALIDARG;
    a->event = e;
    return S_OK;
}
static HRESULT WINAPI ac_getservice(aclient *a, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!a->inited) return AUDCLNT_E_NOT_INITIALIZED;
    void *p = NULL;
    if (guid_eq(iid, &IID_IAudioRenderClient_)) { if (a->flow != eRender) return AUDCLNT_E_WRONG_ENDPOINT_TYPE; p = &a->rc_vtbl; }
    else if (guid_eq(iid, &IID_IAudioCaptureClient_)) { if (a->flow != eCapture) return AUDCLNT_E_WRONG_ENDPOINT_TYPE; p = &a->cc_vtbl; }
    else if (guid_eq(iid, &IID_IAudioClock_)) p = &a->clk_vtbl;
    else if (guid_eq(iid, &IID_ISimpleAudioVolume_)) p = &a->sv_vtbl;
    else if (guid_eq(iid, &IID_IAudioStreamVolume_)) p = &a->stv_vtbl;
    else if (guid_eq(iid, &IID_IAudioSessionControl_)) p = &a->ses_vtbl;
    else return E_NOINTERFACE;
    m_inc(&a->refs);
    *out = p;
    return S_OK;
}
/* IAudioClient2 */
static HRESULT WINAPI ac_offload(aclient *a, u32 cat, BOOL *b) { (void)a; (void)cat; if (!b) return E_POINTER; *b = FALSE; return S_OK; }
static HRESULT WINAPI ac_setprops(aclient *a, const void *p) { if (!p) return E_POINTER; if (a->inited) return AUDCLNT_E_ALREADY_INITIALIZED; return S_OK; }
static HRESULT WINAPI ac_limits(aclient *a, const WAVEFORMATEX_ *w, BOOL ev, REFERENCE_TIME *mn, REFERENCE_TIME *mx)
{
    (void)a; (void)ev; (void)w;
    if (!mn || !mx) return E_POINTER;
    *mn = dev_period_hns() * 4; *mx = 20000000;
    return S_OK;
}
/* IAudioClient3 */
static HRESULT WINAPI ac_engineperiod(aclient *a, const WAVEFORMATEX_ *w, u32 *def, u32 *fund, u32 *mn, u32 *mx)
{
    (void)a;
    mfmt_t f;
    if (!w || !def || !fund || !mn || !mx) return E_POINTER;
    if (!m_parse_wfx(w, &f)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    u32 p = (u32)((u64)DEV_PERIOD_FRAMES * f.rate / mix_rate());
    *def = *fund = *mn = *mx = p;
    return S_OK;
}
static HRESULT WINAPI ac_curperiod(aclient *a, WAVEFORMATEX_ **w, u32 *frames)
{
    if (!w || !frames) return E_POINTER;
    HRESULT r = ac_mixformat(a, w);
    if (SUCCEEDED(r)) *frames = DEV_PERIOD_FRAMES;
    return r;
}
static HRESULT WINAPI ac_initshared(aclient *a, u32 flags, u32 period_frames, const WAVEFORMATEX_ *w, const GUID *session)
{
    (void)session;
    ulock(&a->lk);
    HRESULT r = ac_init(a, AUDCLNT_SHAREMODE_SHARED, flags, 0, w, (int)period_frames);
    uunlock(&a->lk);
    return r;
}
static const void *const ac_vtbl[] = {
    ac_qi, ac_addref, ac_release, ac_initialize, ac_getbuffersize, ac_latency, ac_padding, ac_isformat, ac_mixformat,
    ac_period, ac_start, ac_stop, ac_reset, ac_seteventhandle, ac_getservice,
    ac_offload, ac_setprops, ac_limits,
    ac_engineperiod, ac_curperiod, ac_initshared,
};

/* ---- the services: their IUnknown is the client's ---- */
#define SERVICE_IUNKNOWN(pfx, field, iidvar) \
    static HRESULT WINAPI pfx##_qi(void *p, const IID *iid, void **out) \
    { \
        aclient *a = AC_FROM(p, field); \
        if (!out) return E_POINTER; \
        if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &iidvar)) { m_inc(&a->refs); *out = p; return S_OK; } \
        *out = NULL; return E_NOINTERFACE; \
    } \
    static u32 WINAPI pfx##_addref(void *p) { return m_inc(&AC_FROM(p, field)->refs); } \
    static u32 WINAPI pfx##_release(void *p) { return ac_release_any(AC_FROM(p, field)); }

/* IAudioRenderClient */
SERVICE_IUNKNOWN(rc, rc_vtbl, IID_IAudioRenderClient_)
static HRESULT WINAPI rc_getbuffer(void *p, u32 n, u8 **data)
{
    aclient *a = AC_FROM(p, rc_vtbl);
    if (!data) return E_POINTER;
    *data = NULL;
    if (a->pending_out) return AUDCLNT_E_OUT_OF_ORDER;
    if (n > a->buffer_frames) return AUDCLNT_E_BUFFER_TOO_LARGE;
    if (n) {
        u64 q = queued_bytes(a, NULL) / a->f.block;
        if (q + n > a->buffer_frames) return AUDCLNT_E_BUFFER_TOO_LARGE;
    }
    a->pending = n;
    a->pending_out = n != 0;
    *data = a->buf;
    return S_OK;
}
static HRESULT WINAPI rc_releasebuffer(void *p, u32 n, u32 flags)
{
    aclient *a = AC_FROM(p, rc_vtbl);
    if (!a->pending_out) return n ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
    if (n > a->pending) return AUDCLNT_E_INVALID_SIZE;
    a->pending_out = 0;
    if (!n) return S_OK;
    u64 bytes = (u64)n * a->f.block;
    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) memset(a->buf, a->f.bits == 8 && !a->f.is_float ? 0x80 : 0, bytes);
    u64 w = MmSndWrite(a->h, (u64)a->buf, bytes, 0, 0, 0);
    if (w != bytes) m_log("[wasapi] render: %llu of %llu bytes taken\n", w, bytes);
    return S_OK;
}
static const void *const rc_vtbl[] = { rc_qi, rc_addref, rc_release, rc_getbuffer, rc_releasebuffer };

/* IAudioCaptureClient */
SERVICE_IUNKNOWN(cc, cc_vtbl, IID_IAudioCaptureClient_)
static HRESULT WINAPI cc_getbuffer(void *p, u8 **data, u32 *frames, u32 *flags, u64 *devpos, u64 *qpc)
{
    aclient *a = AC_FROM(p, cc_vtbl);
    if (!data || !frames || !flags) return E_POINTER;
    *data = NULL; *frames = 0; *flags = 0;
    if (a->pending_out) return AUDCLNT_E_OUT_OF_ORDER;
    u32 ov = 0;
    u64 q = queued_bytes(a, &ov) / a->f.block;
    if (!q) { if (devpos) *devpos = a->frames_done; if (qpc) *qpc = m_qpc_hns(); return AUDCLNT_S_BUFFER_EMPTY; }
    u32 n = q > a->period_frames ? a->period_frames : (u32)q;
    u64 got = MmSndRead(a->h, (u64)a->buf, (u64)n * a->f.block, 0, 0, 0);
    if (got == (u64)-1 || got == 0) return AUDCLNT_S_BUFFER_EMPTY;
    n = (u32)(got / a->f.block);
    if (ov != a->overflows) { *flags |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY; a->overflows = ov; }
    a->pending = n;
    a->pending_out = 1;
    *data = a->buf;
    *frames = n;
    if (devpos) *devpos = a->frames_done;
    if (qpc) *qpc = m_qpc_hns();
    return S_OK;
}
static HRESULT WINAPI cc_releasebuffer(void *p, u32 n)
{
    aclient *a = AC_FROM(p, cc_vtbl);
    if (!a->pending_out) return AUDCLNT_E_OUT_OF_ORDER;
    if (n && n != a->pending) return AUDCLNT_E_INVALID_SIZE;
    a->pending_out = 0;
    a->frames_done += a->pending;                                /* a packet not taken (n = 0) is gone anyway: we read it */
    return S_OK;
}
static HRESULT WINAPI cc_nextpacket(void *p, u32 *n)
{
    aclient *a = AC_FROM(p, cc_vtbl);
    if (!n) return E_POINTER;
    u64 q = queued_bytes(a, NULL) / a->f.block;
    *n = q > a->period_frames ? a->period_frames : (u32)q;
    return S_OK;
}
static const void *const cc_vtbl[] = { cc_qi, cc_addref, cc_release, cc_getbuffer, cc_releasebuffer, cc_nextpacket };

/* IAudioClock */
SERVICE_IUNKNOWN(clk, clk_vtbl, IID_IAudioClock_)
static HRESULT WINAPI clk_freq(void *p, u64 *f) { aclient *a = AC_FROM(p, clk_vtbl); if (!f) return E_POINTER; *f = (u64)a->f.rate * a->f.block; return S_OK; }
static HRESULT WINAPI clk_pos(void *p, u64 *pos, u64 *qpc)
{
    aclient *a = AC_FROM(p, clk_vtbl);
    if (!pos) return E_POINTER;
    snd_pos sp;
    memset(&sp, 0, sizeof sp);
    MmSndPos(a->h, (u64)&sp, 0, 0, 0, 0);
    *pos = sp.played;                                           /* render: heard (DMA position); capture: captured */
    if (qpc) *qpc = m_qpc_hns();
    return S_OK;
}
static HRESULT WINAPI clk_chars(void *p, u32 *c) { (void)p; if (!c) return E_POINTER; *c = 0; return S_OK; }
static const void *const clk_vtbl[] = { clk_qi, clk_addref, clk_release, clk_freq, clk_pos, clk_chars };

/* ISimpleAudioVolume */
SERVICE_IUNKNOWN(sv, sv_vtbl, IID_ISimpleAudioVolume_)
static HRESULT WINAPI sv_setvol(void *p, float v, const GUID *c)
{
    (void)c;
    aclient *a = AC_FROM(p, sv_vtbl);
    if (!(v >= 0.0f && v <= 1.0f)) return E_INVALIDARG;
    a->vol = v; ac_apply_volume(a);
    return S_OK;
}
static HRESULT WINAPI sv_getvol(void *p, float *v) { if (!v) return E_POINTER; *v = AC_FROM(p, sv_vtbl)->vol; return S_OK; }
static HRESULT WINAPI sv_setmute(void *p, BOOL m, const GUID *c) { (void)c; aclient *a = AC_FROM(p, sv_vtbl); a->mute = m != 0; ac_apply_volume(a); return S_OK; }
static HRESULT WINAPI sv_getmute(void *p, BOOL *m) { if (!m) return E_POINTER; *m = AC_FROM(p, sv_vtbl)->mute; return S_OK; }
static const void *const sv_vtbl[] = { sv_qi, sv_addref, sv_release, sv_setvol, sv_getvol, sv_setmute, sv_getmute };

/* IAudioStreamVolume */
SERVICE_IUNKNOWN(stv, stv_vtbl, IID_IAudioStreamVolume_)
static HRESULT WINAPI stv_count(void *p, u32 *n) { if (!n) return E_POINTER; *n = AC_FROM(p, stv_vtbl)->f.channels; return S_OK; }
static HRESULT WINAPI stv_setch(void *p, u32 i, float v)
{
    aclient *a = AC_FROM(p, stv_vtbl);
    if (i >= a->f.channels || !(v >= 0.0f && v <= 1.0f)) return E_INVALIDARG;
    a->ch[i] = v; ac_apply_volume(a);
    return S_OK;
}
static HRESULT WINAPI stv_getch(void *p, u32 i, float *v)
{
    aclient *a = AC_FROM(p, stv_vtbl);
    if (!v) return E_POINTER;
    if (i >= a->f.channels) return E_INVALIDARG;
    *v = a->ch[i];
    return S_OK;
}
static HRESULT WINAPI stv_setall(void *p, u32 n, const float *v)
{
    aclient *a = AC_FROM(p, stv_vtbl);
    if (!v) return E_POINTER;
    if (n != a->f.channels) return E_INVALIDARG;
    for (u32 i = 0; i < n; i++) if (!(v[i] >= 0.0f && v[i] <= 1.0f)) return E_INVALIDARG;
    for (u32 i = 0; i < n; i++) a->ch[i] = v[i];
    ac_apply_volume(a);
    return S_OK;
}
static HRESULT WINAPI stv_getall(void *p, u32 n, float *v)
{
    aclient *a = AC_FROM(p, stv_vtbl);
    if (!v) return E_POINTER;
    if (n != a->f.channels) return E_INVALIDARG;
    for (u32 i = 0; i < n; i++) v[i] = a->ch[i];
    return S_OK;
}
static const void *const stv_vtbl[] = { stv_qi, stv_addref, stv_release, stv_count, stv_setch, stv_getch, stv_setall, stv_getall };

/* IAudioSessionControl (minimal) */
SERVICE_IUNKNOWN(ses, ses_vtbl, IID_IAudioSessionControl_)
static HRESULT WINAPI ses_state(void *p, u32 *s) { aclient *a = AC_FROM(p, ses_vtbl); if (!s) return E_POINTER; *s = a->started ? 1 : 0; return S_OK; }
static HRESULT WINAPI ses_getstr(void *p, wchar **s) { (void)p; if (!s) return E_POINTER; *s = m_wdup(""); return *s ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI ses_setstr(void *p, const wchar *s, const GUID *c) { (void)p; (void)s; (void)c; return S_OK; }
static HRESULT WINAPI ses_getgroup(void *p, GUID *g) { (void)p; if (!g) return E_POINTER; memset(g, 0, sizeof *g); return S_OK; }
static HRESULT WINAPI ses_setgroup(void *p, const GUID *g, const GUID *c) { (void)p; (void)g; (void)c; return S_OK; }
static HRESULT WINAPI ses_notify(void *p, void *n) { (void)p; return n ? S_OK : E_POINTER; }
static const void *const ses_vtbl[] = {
    ses_qi, ses_addref, ses_release, ses_state, ses_getstr, ses_setstr, ses_getstr, ses_setstr, ses_getgroup, ses_setgroup,
    ses_notify, ses_notify,
};

static aclient *ac_new(int flow)
{
    aclient *a = proc_alloc(sizeof *a);
    if (!a) return NULL;
    memset(a, 0, sizeof *a);
    a->vtbl = ac_vtbl; a->rc_vtbl = rc_vtbl; a->cc_vtbl = cc_vtbl; a->clk_vtbl = clk_vtbl;
    a->sv_vtbl = sv_vtbl; a->stv_vtbl = stv_vtbl; a->ses_vtbl = ses_vtbl;
    a->refs = 1;
    a->flow = flow;
    a->vol = 1.0f;
    for (int i = 0; i < 8; i++) a->ch[i] = 1.0f;
    return a;
}

/* ==== IMMDevice / IMMEndpoint ================================================================ */
#define DEV_FROM_EP(p) ((mmdev *)((u8 *)(p) - __builtin_offsetof(mmdev, ep_vtbl)))
static HRESULT WINAPI dev_qi(mmdev *d, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMMDevice_)) { *out = d; return S_OK; }
    if (guid_eq(iid, &IID_IMMEndpoint_)) { *out = &d->ep_vtbl; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI dev_addref(mmdev *d) { (void)d; return 2; }      /* the two endpoints live as long as the process */
static HRESULT WINAPI dev_activate(mmdev *d, const IID *iid, u32 ctx, void *params, void **out)
{
    (void)ctx; (void)params;
    if (!iid || !out) return E_POINTER;
    *out = NULL;
    if (guid_eq(iid, &IID_IAudioClient_) || guid_eq(iid, &IID_IAudioClient2_) || guid_eq(iid, &IID_IAudioClient3_)) {
        aclient *a = ac_new(d->flow);
        if (!a) return E_OUTOFMEMORY;
        *out = a;
        return S_OK;
    }
    if (guid_eq(iid, &IID_IAudioEndpointVolume_) || guid_eq(iid, &IID_IAudioEndpointVolumeEx_)) {
        epvol *e = proc_alloc(sizeof *e);
        if (!e) return E_OUTOFMEMORY;
        memset(e, 0, sizeof *e);
        e->vtbl = epvol_vtbl; e->refs = 1;
        *out = e;
        return S_OK;
    }
    char g[40]; wchar gw[40]; StringFromGUID2(iid, gw, 40); w2a_(gw, g, 40);
    m_log("[mmdevapi] IMMDevice::Activate %s: not available\n", g);
    return E_NOINTERFACE;
}
static HRESULT WINAPI dev_props(mmdev *d, u32 access, void **out)
{
    (void)access;
    if (!out) return E_POINTER;
    pstore *p = proc_alloc(sizeof *p);
    if (!p) return E_OUTOFMEMORY;
    p->vtbl = pstore_vtbl; p->refs = 1; p->flow = d->flow;
    *out = p;
    return S_OK;
}
static HRESULT WINAPI dev_getid(mmdev *d, wchar **id) { if (!id) return E_POINTER; *id = m_wdup(dev_ids[d->flow]); return *id ? S_OK : E_OUTOFMEMORY; }
static HRESULT WINAPI dev_state(mmdev *d, u32 *s) { (void)d; if (!s) return E_POINTER; *s = DEVICE_STATE_ACTIVE; return S_OK; }
static const void *const dev_vtbl[] = { dev_qi, dev_addref, dev_addref, dev_activate, dev_props, dev_getid, dev_state };
static HRESULT WINAPI ep_qi(void *p, const IID *iid, void **out) { return dev_qi(DEV_FROM_EP(p), iid, out); }
static u32 WINAPI ep_addref(void *p) { (void)p; return 2; }
static HRESULT WINAPI ep_flow(void *p, int *f) { if (!f) return E_POINTER; *f = DEV_FROM_EP(p)->flow; return S_OK; }
static const void *const ep_vtbl[] = { ep_qi, ep_addref, ep_addref, ep_flow };

static mmdev *get_dev(int flow)
{
    if (!dev_present(flow)) return NULL;
    mmdev *d = &devs[flow];
    d->vtbl = dev_vtbl; d->ep_vtbl = ep_vtbl; d->flow = flow;
    return d;
}

/* ==== IMMDeviceCollection ===================================================================== */
typedef struct { const void *vtbl; volatile u32 refs; int n; mmdev *d[2]; } devcoll;
static HRESULT WINAPI col_qi(devcoll *c, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMMDeviceCollection_)) { *out = c; m_inc(&c->refs); return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI col_addref(devcoll *c) { return m_inc(&c->refs); }
static u32 WINAPI col_release(devcoll *c) { u32 r = m_dec(&c->refs); if (!r) proc_free(c); return r; }
static HRESULT WINAPI col_count(devcoll *c, u32 *n) { if (!n) return E_POINTER; *n = (u32)c->n; return S_OK; }
static HRESULT WINAPI col_item(devcoll *c, u32 i, mmdev **d)
{
    if (!d) return E_POINTER;
    if (i >= (u32)c->n) { *d = NULL; return E_INVALIDARG; }
    *d = c->d[i];
    return S_OK;
}
static const void *const col_vtbl[] = { col_qi, col_addref, col_release, col_count, col_item };

/* ==== IMMDeviceEnumerator ======================================================================= */
typedef struct { const void *vtbl; volatile u32 refs; void *notify[8]; } devenum;
static HRESULT WINAPI en_qi(devenum *e, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IMMDeviceEnumerator_)) { *out = e; m_inc(&e->refs); return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI en_addref(devenum *e) { return m_inc(&e->refs); }
static u32 WINAPI en_release(devenum *e)
{
    u32 r = m_dec(&e->refs);
    if (!r) { for (int i = 0; i < 8; i++) COM_RELEASE(e->notify[i]); proc_free(e); }
    return r;
}
static HRESULT WINAPI en_enum(devenum *e, int flow, u32 mask, devcoll **out)
{
    (void)e;
    if (!out) return E_POINTER;
    *out = NULL;
    if (flow < 0 || flow > eAll || (mask & ~0xFu)) return E_INVALIDARG;
    devcoll *c = proc_alloc(sizeof *c);
    if (!c) return E_OUTOFMEMORY;
    memset(c, 0, sizeof *c);
    c->vtbl = col_vtbl; c->refs = 1;
    if (mask & DEVICE_STATE_ACTIVE)
        for (int f = eRender; f <= eCapture; f++)
            if ((flow == eAll || flow == f) && get_dev(f)) c->d[c->n++] = get_dev(f);
    *out = c;
    return S_OK;
}
static HRESULT WINAPI en_default(devenum *e, int flow, int role, mmdev **out)
{
    (void)e;
    if (!out) return E_POINTER;
    *out = NULL;
    if ((flow != eRender && flow != eCapture) || role < 0 || role > 2) return E_INVALIDARG;
    mmdev *d = get_dev(flow);
    if (!d) return E_NOTFOUND_;
    *out = d;
    return S_OK;
}
static HRESULT WINAPI en_getdevice(devenum *e, const wchar *id, mmdev **out)
{
    (void)e;
    if (!id || !out) return E_POINTER;
    *out = NULL;
    char a[80]; w2a_(id, a, sizeof a);
    for (int f = 0; f < 2; f++) if (!stricmp_(a, dev_ids[f]) && get_dev(f)) { *out = get_dev(f); return S_OK; }
    return E_NOTFOUND_;
}
static HRESULT WINAPI en_register(devenum *e, void *cb)
{
    if (!cb) return E_POINTER;
    for (int i = 0; i < 8; i++) if (!e->notify[i]) { e->notify[i] = cb; ((IUnknown *)cb)->lpVtbl->AddRef(cb); return S_OK; }
    return E_OUTOFMEMORY;
}
static HRESULT WINAPI en_unregister(devenum *e, void *cb)
{
    if (!cb) return E_POINTER;
    for (int i = 0; i < 8; i++) if (e->notify[i] == cb) { e->notify[i] = NULL; ((IUnknown *)cb)->lpVtbl->Release(cb); return S_OK; }
    return E_NOTFOUND_;
}
static const void *const en_vtbl[] = { en_qi, en_addref, en_release, en_enum, en_default, en_getdevice, en_register, en_unregister };

/* ==== class factory, mmdevapi.dll, avrt.dll ==================================================== */
static HRESULT WINAPI cf_qi(IClassFactory *f, const IID *iid, void **out)
{
    if (!out) return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) { *out = f; return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static u32 WINAPI cf_addref(IClassFactory *f) { (void)f; return 2; }
static HRESULT WINAPI cf_create(IClassFactory *f, IUnknown *outer, const IID *iid, void **out)
{
    (void)f;
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    devenum *e = proc_alloc(sizeof *e);
    if (!e) return E_OUTOFMEMORY;
    memset(e, 0, sizeof *e);
    e->vtbl = en_vtbl; e->refs = 1;
    HRESULT r = en_qi(e, iid, out);
    en_release(e);
    return r;
}
static HRESULT WINAPI cf_lock(IClassFactory *f, BOOL l) { (void)f; (void)l; return S_OK; }
static const void *const cf_vtbl[] = { cf_qi, cf_addref, cf_addref, cf_create, cf_lock };
static struct { const void *vtbl; } factory = { cf_vtbl };

static HRESULT mmdevapi_class(const CLSID *clsid, const IID *iid, void **out)
{
    if (!guid_eq(clsid, &CLSID_MMDeviceEnumerator_)) return CLASS_E_CLASSNOTAVAILABLE;
    return cf_qi((IClassFactory *)&factory, iid, out);
}
BUILTIN_CLASS_PROVIDER(mmdevapi_class);

static HRESULT WINAPI DllGetClassObject(const CLSID *c, const IID *i, void **o) { if (!c || !i || !o) return E_POINTER; return mmdevapi_class(c, i, o); }
static HRESULT WINAPI DllCanUnloadNow(void) { return S_FALSE; }
static HRESULT WINAPI ActivateAudioInterfaceAsync(const wchar *path, const IID *iid, void *params, void *handler, void **op)
{
    (void)path; (void)iid; (void)params; (void)handler;
    if (op) *op = NULL;
    m_log("[mmdevapi] ActivateAudioInterfaceAsync: not supported yet\n");
    return E_NOTIMPL;
}
#define E(n) { #n, (void *)n }
static const export_t mmdevapi_exports[] = { E(ActivateAudioInterfaceAsync), E(DllCanUnloadNow), E(DllGetClassObject), { NULL, NULL } };
USER_DLL(mmdevapi, "mmdevapi.dll", mmdevapi_exports);

/* avrt.dll: MMCSS. A task gets the time-critical priority (Windows' "Pro Audio"/"Games" classes boost too). */
static HANDLE WINAPI AvSetMmThreadCharacteristicsW(const wchar *task, u32 *index)
{
    (void)task;
    DLLFN(sp, "kernel32.dll", "SetThreadPriority", k_SetPrio);
    if (sp) sp((HANDLE)(s64)-2, 15);                            /* GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL */
    if (index) *index = 1;
    return (HANDLE)(u64)0x4D4D4353;                             /* any non-NULL value: there is nothing to free */
}
static HANDLE WINAPI AvSetMmThreadCharacteristicsA(const char *task, u32 *index) { (void)task; return AvSetMmThreadCharacteristicsW(NULL, index); }
static HANDLE WINAPI AvSetMmMaxThreadCharacteristicsW(const wchar *a, const wchar *b, u32 *index) { (void)a; (void)b; return AvSetMmThreadCharacteristicsW(NULL, index); }
static HANDLE WINAPI AvSetMmMaxThreadCharacteristicsA(const char *a, const char *b, u32 *index) { (void)a; (void)b; return AvSetMmThreadCharacteristicsW(NULL, index); }
static BOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE h)
{
    DLLFN(sp, "kernel32.dll", "SetThreadPriority", k_SetPrio);
    if (sp) sp((HANDLE)(s64)-2, 0);
    return h != NULL;
}
static BOOL WINAPI AvSetMmThreadPriority(HANDLE h, int prio)
{
    DLLFN(sp, "kernel32.dll", "SetThreadPriority", k_SetPrio);
    if (sp) sp((HANDLE)(s64)-2, prio >= 1 ? 15 : prio == 0 ? 2 : 0);   /* AVRT_PRIORITY_HIGH.. -> TIME_CRITICAL, NORMAL -> HIGHEST */
    return h != NULL;
}
static const export_t avrt_exports[] = {
    E(AvRevertMmThreadCharacteristics), E(AvSetMmMaxThreadCharacteristicsA), E(AvSetMmMaxThreadCharacteristicsW),
    E(AvSetMmThreadCharacteristicsA), E(AvSetMmThreadCharacteristicsW), E(AvSetMmThreadPriority), { NULL, NULL }
};
USER_DLL(avrt, "avrt.dll", avrt_exports);
