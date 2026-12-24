/*
 * xa2.h - shared inside win32/xaudio2/user: structures of xaudio2.h (packed
 * to 1 byte, as in the SDK) and of xapo.h.
 */
#ifndef PORTALS_XA2_H
#define PORTALS_XA2_H
#include "../../mmdevapi/media.h"

#define XAUDIO2_E_INVALID_CALL ((HRESULT)0x88960001)
#define XAUDIO2_E_DEVICE_INVALIDATED ((HRESULT)0x88960004)
#define E_FORMAT_ ((HRESULT)0x88890008)              /* AUDCLNT_E_UNSUPPORTED_FORMAT */
#define E_NOTFOUND_ ((HRESULT)0x80070490)             /* no audio device */
#define VOICE_NOPITCH 2
#define VOICE_NOSRC 4
#define VOICE_USEFILTER 8
#define END_OF_STREAM 0x40
#define SEND_USEFILTER 0x80
#define NOSAMPLESPLAYED 0x100
#define LOOP_INFINITE 255
#define MAXBUFFERS 64
#define MAXCH 16
#define MAXSENDS 16

typedef struct voice voice;
#pragma pack(push, 1)
typedef struct { u32 Flags, AudioBytes; const u8 *pAudioData; u32 PlayBegin, PlayLength, LoopBegin, LoopLength, LoopCount; void *pContext; } XBUFFER;
typedef struct { void *pCurrentBufferContext; u32 BuffersQueued; u64 SamplesPlayed; } XSTATE;
typedef struct { u32 Flags; voice *pOutputVoice; } XSEND;
typedef struct { u32 SendCount; const XSEND *pSends; } XSENDS;
typedef struct { IUnknown *pEffect; BOOL InitialState; u32 OutputChannels; } XEFFECT;
typedef struct { u32 EffectCount; const XEFFECT *pEffectDescriptors; } XCHAIN;
typedef struct { s32 Type; float Frequency, OneOverQ; } XFILTER;
typedef struct { u64 AudioCycles, TotalCycles; u32 MinCycles, MaxCycles, Memory, Latency, Glitches, ActiveSources, TotalSources, ActiveSubmix, Resamplers, Matrices, XmaVoices, XmaStreams; } XPERF;
typedef struct { wchar DeviceID[256], DisplayName[256]; u32 Role; WAVEFORMATEXTENSIBLE_ OutputFormat; } XDEVICE;
typedef struct { const WAVEFORMATEX_ *pFormat; u32 MaxFrameCount; } XAPO_LOCK;
typedef struct { void *pBuffer; u32 BufferFlags, ValidFrameCount; } XAPO_BUF;           /* flags: 0 silent, 1 valid */
#pragma pack(pop)

typedef struct ixapo { const struct ixapo_vtbl *v; } ixapo;
struct ixapo_vtbl {
    HRESULT (WINAPI *qi)(void *, const IID *, void **); u32 (WINAPI *addref)(void *); u32 (WINAPI *release)(void *);
    HRESULT (WINAPI *props)(void *, void **); HRESULT (WINAPI *infmt)(void *, const WAVEFORMATEX_ *, const WAVEFORMATEX_ *, WAVEFORMATEX_ **);
    HRESULT (WINAPI *outfmt)(void *, const WAVEFORMATEX_ *, const WAVEFORMATEX_ *, WAVEFORMATEX_ **);
    HRESULT (WINAPI *init)(void *, const void *, u32); void (WINAPI *reset)(void *);
    HRESULT (WINAPI *lock)(void *, u32, const XAPO_LOCK *, u32, const XAPO_LOCK *); void (WINAPI *unlock)(void *);
    void (WINAPI *process)(void *, u32, const XAPO_BUF *, u32, XAPO_BUF *, BOOL); u32 (WINAPI *calcin)(void *, u32); u32 (WINAPI *calcout)(void *, u32);
};
typedef struct ixapop { const struct ixapop_vtbl *v; } ixapop;
struct ixapop_vtbl {
    HRESULT (WINAPI *qi)(void *, const IID *, void **); u32 (WINAPI *addref)(void *); u32 (WINAPI *release)(void *);
    void (WINAPI *set)(void *, const void *, u32); void (WINAPI *get)(void *, void *, u32);
};
DEFINE_GUID_(IID_IXAPO_, 0xa410b984, 0x9839, 0x4819, 0xa0, 0xbe, 0x28, 0x56, 0xae, 0x6b, 0x3a, 0xdb);
DEFINE_GUID_(IID_IXAPO27_, 0xa90bc001, 0xe897, 0xe897, 0x55, 0xe4, 0x9e, 0x47, 0x00, 0x00, 0x00, 0x00);
DEFINE_GUID_(IID_IXAPOParameters_, 0x26d95c66, 0x80f2, 0x499a, 0xad, 0x54, 0x5a, 0xe7, 0xf0, 0x1c, 0x6d, 0x98);
DEFINE_GUID_(IID_IXAPO27Parameters_, 0xa90bc001, 0xe897, 0xe897, 0x55, 0xe4, 0x9e, 0x47, 0x00, 0x00, 0x00, 0x01);

/* fx.c */
HRESULT xa_create_effect(int reverb, IUnknown **out);
/* x3d.c */
float xa_sin(float x);
float xa_cos(float x);
void WINAPI X3DAudioCalculate(const void *h, const void *listener, const void *emitter, u32 flags, void *dsp);
HRESULT WINAPI X3DAudioInitialize(u32 mask, float c, void *h);
#endif
