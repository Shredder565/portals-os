/*
 * mfint.h - shared inside win32/mf/user: the attribute store behind
 * IMFAttributes / IMFMediaType / IMFSample, the GUIDs, HRESULTs and the
 * constructors mfplat.c gives srcreader.c.
 */
#ifndef PORTALS_MFINT_H
#define PORTALS_MFINT_H
#include "../../mmdevapi/media.h"

#define MF_E_PLATFORM_NOT_INITIALIZED ((HRESULT)0xC00D36B0)
#define MF_E_BUFFERTOOSMALL ((HRESULT)0xC00D36B1)
#define MF_E_INVALIDREQUEST ((HRESULT)0xC00D36B2)
#define MF_E_INVALIDSTREAMNUMBER ((HRESULT)0xC00D36B3)
#define MF_E_INVALIDMEDIATYPE ((HRESULT)0xC00D36B4)
#define MF_E_NO_MORE_TYPES ((HRESULT)0xC00D36B9)
#define MF_E_INVALIDTYPE ((HRESULT)0xC00D36BD)
#define MF_E_UNSUPPORTED_BYTESTREAM_TYPE ((HRESULT)0xC00D36C4)
#define MF_E_ATTRIBUTENOTFOUND ((HRESULT)0xC00D36E6)
#define MF_E_INVALID_FILE_FORMAT ((HRESULT)0xC00D36DB)
#define MF_E_UNSUPPORTED_TIME_FORMAT ((HRESULT)0xC00D3E9C)
#define MF_E_TOPO_CODEC_NOT_FOUND ((HRESULT)0xC00D5212)
#define MF_E_NOT_FOUND ((HRESULT)0xC00D36D5)

#define VT_R8_ 5
#define VT_UNKNOWN_ 13
#define VT_I8_ 20
#define VT_BLOBU1_ 0x1011                       /* VT_VECTOR | VT_UI1 */

/* GUIDs: FourCC-based subtypes are {XXXXXXXX-0000-0010-8000-00AA00389B71} */
#define FOURCC_GUID(name, d1) DEFINE_GUID_(name, d1, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71)
FOURCC_GUID(MFMediaType_Audio_, 0x73647561);
FOURCC_GUID(MFMediaType_Video_, 0x73646976);
FOURCC_GUID(MFAudioFormat_PCM_, 0x00000001);
FOURCC_GUID(MFAudioFormat_Float_, 0x00000003);
FOURCC_GUID(MFAudioFormat_MP3_, 0x00000055);
FOURCC_GUID(MFVideoFormat_RGB32_, 0x00000016);
FOURCC_GUID(MFVideoFormat_ARGB32_, 0x00000015);
FOURCC_GUID(MFVideoFormat_MJPG_, 0x47504A4D);
DEFINE_GUID_(MF_MT_MAJOR_TYPE_, 0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
DEFINE_GUID_(MF_MT_SUBTYPE_, 0xf7e34c9a, 0x42e8, 0x4714, 0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5);
DEFINE_GUID_(MF_MT_AUDIO_NUM_CHANNELS_, 0x37e48bf5, 0x645e, 0x4c5b, 0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a);
DEFINE_GUID_(MF_MT_AUDIO_SAMPLES_PER_SECOND_, 0x5faeeae7, 0x0290, 0x4c31, 0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba);
DEFINE_GUID_(MF_MT_AUDIO_BITS_PER_SAMPLE_, 0xf2deb57f, 0x40fa, 0x4764, 0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69);
DEFINE_GUID_(MF_MT_AUDIO_BLOCK_ALIGNMENT_, 0x322de230, 0x9eeb, 0x43bd, 0xab, 0x7a, 0xff, 0x41, 0x22, 0x51, 0x54, 0x1d);
DEFINE_GUID_(MF_MT_AUDIO_AVG_BYTES_PER_SECOND_, 0x1aab75c8, 0xcfef, 0x451c, 0xab, 0x95, 0xac, 0x03, 0x4b, 0x8e, 0x17, 0x31);
DEFINE_GUID_(MF_MT_AUDIO_CHANNEL_MASK_, 0x55fb5765, 0x644a, 0x4caf, 0x84, 0x79, 0x93, 0x89, 0x83, 0xbb, 0x15, 0x88);
DEFINE_GUID_(MF_MT_ALL_SAMPLES_INDEPENDENT_, 0xc9173739, 0x5e56, 0x461c, 0xb7, 0x13, 0x46, 0xfb, 0x99, 0x5c, 0xb9, 0x5f);
DEFINE_GUID_(MF_MT_FIXED_SIZE_SAMPLES_, 0xb8ebefaf, 0xb718, 0x4e04, 0xb0, 0xa9, 0x11, 0x67, 0x75, 0xe3, 0x32, 0x1b);
DEFINE_GUID_(MF_MT_SAMPLE_SIZE_, 0xdad3ab78, 0x1990, 0x408b, 0xbc, 0xe2, 0xeb, 0xa6, 0x73, 0xda, 0xcc, 0x10);
DEFINE_GUID_(MF_MT_FRAME_SIZE_, 0x1652c33d, 0xd6b2, 0x4012, 0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d);
DEFINE_GUID_(MF_MT_FRAME_RATE_, 0xc459a2e8, 0x3d2c, 0x4e44, 0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0);
DEFINE_GUID_(MF_MT_PIXEL_ASPECT_RATIO_, 0xc6376a1e, 0x8d0a, 0x4027, 0xbe, 0x45, 0x6d, 0x9a, 0x0a, 0xd3, 0x9b, 0xb6);
DEFINE_GUID_(MF_MT_DEFAULT_STRIDE_, 0x644b4e48, 0x1e02, 0x4516, 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6);
DEFINE_GUID_(MF_MT_INTERLACE_MODE_, 0xe2724bb8, 0xe676, 0x4806, 0xb4, 0xb2, 0xa8, 0xd6, 0xef, 0xb4, 0x4c, 0xcd);
DEFINE_GUID_(MF_MT_AVG_BITRATE_, 0x20332624, 0xfb0d, 0x4d9e, 0xbd, 0x0d, 0xcb, 0xf6, 0x78, 0x6c, 0x10, 0x2e);
DEFINE_GUID_(MF_PD_DURATION_, 0x6c990d33, 0xbb8e, 0x477a, 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a);
DEFINE_GUID_(MF_PD_MIME_TYPE_, 0x6c990d32, 0xbb8e, 0x477a, 0x85, 0x98, 0x0d, 0x5d, 0x96, 0xfc, 0xd8, 0x8a);
DEFINE_GUID_(IID_IMFAttributes_, 0x2cd2d921, 0xc447, 0x44a7, 0xa1, 0x3c, 0x4a, 0xda, 0xbf, 0xc2, 0x47, 0xe3);
DEFINE_GUID_(IID_IMFMediaType_, 0x44ae0fa8, 0xea31, 0x4109, 0x8d, 0x2e, 0x4c, 0xae, 0x49, 0x97, 0xc5, 0x55);
DEFINE_GUID_(IID_IMFSample_, 0xc40a00f2, 0xb93a, 0x4d80, 0xae, 0x8c, 0x5a, 0x1c, 0x63, 0x4f, 0x58, 0xe4);
DEFINE_GUID_(IID_IMFMediaBuffer_, 0x045fa593, 0x8799, 0x42b8, 0xbc, 0x8d, 0x89, 0x68, 0xc6, 0x45, 0x35, 0x07);
DEFINE_GUID_(IID_IMFSourceReader_, 0x70ae66f2, 0xc809, 0x4e4f, 0x89, 0x15, 0xbd, 0xcb, 0x40, 0x6b, 0x79, 0x93);
static const GUID GUID_NULL_ = { 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0 } };

/* ---- the attribute store and the objects built on it ---- */
typedef struct mfitem {
    GUID key;
    u16 vt;
    union { u32 u32v; u64 u64v; double dv; GUID gv; struct { u8 *p; u32 n; } blob; wchar *s; IUnknown *unk; } v;
} mfitem;
typedef struct mfobj {
    const void *vtbl;
    volatile u32 refs;
    ulock_t lk;
    mfitem *items;
    u32 n, cap;
    void (*destroy)(struct mfobj *o);
} mfobj;

/* mfplat.c */
HRESULT mf_new_type(mfobj **out);                         /* an empty IMFMediaType */
HRESULT mf_new_sample(mfobj **out);                       /* an empty IMFSample */
HRESULT mf_new_buffer(u32 max, void **out);               /* IMFMediaBuffer of max bytes */
u8     *mf_buffer_data(void *buffer);                     /* its memory */
void    mf_buffer_setlen(void *buffer, u32 n);
void    mf_sample_add(mfobj *sample, void *buffer, s64 time, s64 duration);
int     mf_started(void);
HRESULT mf_set_u32(mfobj *o, const GUID *k, u32 v);
HRESULT mf_set_u64(mfobj *o, const GUID *k, u64 v);
HRESULT mf_set_guid(mfobj *o, const GUID *k, const GUID *v);
int     mf_get_u32(mfobj *o, const GUID *k, u32 *v);        /* 1 found */
int     mf_get_u64(mfobj *o, const GUID *k, u64 *v);
int     mf_get_guid(mfobj *o, const GUID *k, GUID *v);
/* the same on any IMFAttributes (also a program's own) */
int     mf_attr_u32(void *attrs, const GUID *k, u32 *v);
int     mf_attr_u64(void *attrs, const GUID *k, u64 *v);
int     mf_attr_guid(void *attrs, const GUID *k, GUID *v);
#endif
