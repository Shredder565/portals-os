/* mfmp4.c - Media Foundation's source reader on MP4 files (tests/media/run.sh
 * boot 4): TEST.MP4 (H.264 High profile with B-frames + AAC-LC, made by
 * mkmedia.py: a timecode in the bottom 16 lines of every picture) decoded to
 * NV12, RGB32, PCM and float, presentation times, seeking, the compressed
 * samples as Annex B; INTER.MP4 (interlaced) and TENBIT.MP4 (10 bits) must
 * be refused with MF_E_TOPO_CODEC_NOT_FOUND. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>

#ifndef MF_E_TOPO_CODEC_NOT_FOUND
#define MF_E_TOPO_CODEC_NOT_FOUND ((HRESULT)0xC00D5212)
#endif
static int fails;
static void plog(const char *fmt, ...) { char b[256]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap); OutputDebugStringA(b); }
#define CHECK(c, ...) do { if (!(c)) { fails++; plog("mfmp4: FAILED " __VA_ARGS__); plog("\n"); } } while (0)
#define VID MF_SOURCE_READER_FIRST_VIDEO_STREAM
#define AUD MF_SOURCE_READER_FIRST_AUDIO_STREAM

static HRESULT set(IMFSourceReader *r, DWORD st, const GUID *major, const GUID *sub)
{
    IMFMediaType *t;
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, major);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, sub);
    HRESULT hr = IMFSourceReader_SetCurrentMediaType(r, st, NULL, t);
    IMFMediaType_Release(t);
    return hr;
}
static IMFMediaBuffer *read(IMFSourceReader *r, DWORD st, LONGLONG *ts, BYTE **p, DWORD *n)
{
    DWORD fl = 0; IMFSample *s = NULL; IMFMediaBuffer *b = NULL;
    HRESULT hr = IMFSourceReader_ReadSample(r, st, 0, NULL, &fl, ts, &s);
    if (FAILED(hr)) { fails++; plog("mfmp4: ReadSample 0x%08lx\n", hr); return NULL; }
    if (!s) return NULL;
    IMFSample_ConvertToContiguousBuffer(s, &b);
    IMFSample_Release(s);
    IMFMediaBuffer_Lock(b, p, NULL, n);
    return b;
}
static void done(IMFMediaBuffer *b) { IMFMediaBuffer_Unlock(b); IMFMediaBuffer_Release(b); }
static int code(const BYTE *row, int step) { int v = 0; for (int i = 0; i < 16; i++) if (row[(16 * i + 8) * step] > 128) v |= 1 << i; return v; }

static void refused(const WCHAR *path, const char *what)
{
    IMFSourceReader *r = NULL;
    HRESULT hr = MFCreateSourceReaderFromURL(path, NULL, &r);
    CHECK(hr == S_OK, "%s: open 0x%08lx", what, hr);
    if (hr != S_OK) return;
    hr = set(r, VID, &MFMediaType_Video, &MFVideoFormat_RGB32);
    CHECK(hr == MF_E_TOPO_CODEC_NOT_FOUND, "%s: SetCurrentMediaType 0x%08lx", what, hr);
    IMFSourceReader_Release(r);
}

int main(void)
{
    IMFSourceReader *r = NULL;
    IMFMediaType *t = NULL;
    LONGLONG ts; BYTE *p; DWORD n; IMFMediaBuffer *b;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    HRESULT hr = MFCreateSourceReaderFromURL(L"C:\\PORTALS\\APPS\\TEST.MP4", NULL, &r);
    if (FAILED(hr)) { plog("RESULT mfmp4 FAIL open 0x%08lx\n", hr); return 1; }
    /* native types */
    GUID g; UINT32 v = 0, hdr = 0, ud = 0; UINT64 fs = 0;
    hr = IMFSourceReader_GetNativeMediaType(r, VID, 0, &t);
    CHECK(hr == S_OK && IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &g) == S_OK && IsEqualGUID(&g, &MFVideoFormat_H264), "native video type");
    IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &fs);
    IMFMediaType_GetUINT32(t, &MF_MT_MPEG2_PROFILE, &v);
    IMFMediaType_GetBlobSize(t, &MF_MT_MPEG_SEQUENCE_HEADER, &hdr);
    CHECK(fs == (320ull << 32 | 240) && v == 100 && hdr > 20, "video: size %llx profile %u header %u", fs, v, hdr);
    IMFMediaType_Release(t);
    hr = IMFSourceReader_GetNativeMediaType(r, AUD, 0, &t);
    CHECK(hr == S_OK && IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &g) == S_OK && IsEqualGUID(&g, &MFAudioFormat_AAC), "native audio type");
    IMFMediaType_GetBlobSize(t, &MF_MT_USER_DATA, &ud);
    CHECK(ud >= 14, "AAC user data %u bytes", ud);
    IMFMediaType_Release(t);
    /* the compressed samples: Annex B, a key frame with its parameter sets first */
    if ((b = read(r, VID, &ts, &p, &n))) { CHECK(n > 40 && !p[0] && !p[1] && !p[2] && p[3] == 1 && (p[4] & 31) == 7, "compressed sample does not start with an SPS"); done(b); }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8; pv.hVal.QuadPart = 0;
    CHECK(IMFSourceReader_SetCurrentPosition(r, &GUID_NULL, &pv) == S_OK, "seek to 0");
    /* NV12: all pictures in order, with their times */
    hr = set(r, VID, &MFMediaType_Video, &MFVideoFormat_NV12);
    CHECK(hr == S_OK, "NV12: 0x%08lx", hr);
    IMFSourceReader_GetCurrentMediaType(r, VID, &t);
    v = 0; IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &v);
    CHECK(v == 320, "NV12 stride %u", v);
    IMFMediaType_Release(t);
    int pics = 0;
    DWORD t0 = GetTickCount();
    while ((b = read(r, VID, &ts, &p, &n))) {
        int c = code(p + 232 * 320, 1);
        CHECK(n == 320 * 360 && c == pics && ts / 10000 == pics * 1000 / 15, "NV12 picture %d: %lu bytes, timecode %d, time %lld", pics, n, c, ts);
        done(b); pics++;
        if (fails > 5) break;
    }
    CHECK(pics == 75, "%d pictures", pics);
    plog("mfmp4: %d pictures decoded in %lu ms\n", pics, GetTickCount() - t0);
    /* seeking: from the key frame at or before 3.0 s (keyint 30: frame 30), RGB32 */
    set(r, VID, &MFMediaType_Video, &MFVideoFormat_RGB32);
    pv.hVal.QuadPart = 30000000;
    CHECK(IMFSourceReader_SetCurrentPosition(r, &GUID_NULL, &pv) == S_OK, "seek to 3 s");
    if ((b = read(r, VID, &ts, &p, &n))) {
        int c = code(p + 232 * 1280, 4);
        CHECK(n == 320 * 240 * 4 && c >= 30 && c <= 45 && ts / 10000 == c * 1000 / 15, "after the seek: timecode %d, time %lld", c, ts);
        plog("mfmp4: seek to 3 s: picture %d\n", c);
        done(b);
    } else CHECK(0, "no picture after the seek");
    /* AAC -> float and PCM: the 440 Hz tone, amplitude 6000, at the time asked for */
    for (int fl = 0; fl < 2; fl++) {
        hr = set(r, AUD, &MFMediaType_Audio, fl ? &MFAudioFormat_Float : &MFAudioFormat_PCM);
        CHECK(hr == S_OK, "audio type %d: 0x%08lx", fl, hr);
        pv.hVal.QuadPart = 15000000;
        IMFSourceReader_SetCurrentPosition(r, &GUID_NULL, &pv);
        if (!(b = read(r, AUD, &ts, &p, &n))) { CHECK(0, "no sound"); continue; }
        int frames = (int)(n / (fl ? 8 : 4));
        double s = 0, c = 0, k;
        for (int i = 0; i < 4410 && i < frames; i++) {
            double x = fl ? ((float *)p)[2 * i] * 32768 : ((short *)p)[2 * i];
            k = 2 * 3.14159265358979 * 440 * (1.5 + i / 44100.0);
            s += x * sin(k); c += x * cos(k);
        }
        s /= 2205; c /= 2205;
        CHECK(frames >= 4410 && fabs(ts / 1e7 - 1.5) < 0.001 && fabs(s - 6000) < 300 && fabs(c) < 300, "sound (%d): %d frames at %lld, sine %d cosine %d", fl, frames, ts, (int)s, (int)c);
        plog("mfmp4: sound at 1.5 s: amplitude %d, phase error %d mrad\n", (int)sqrt(s * s + c * c), (int)(1000 * atan2(c, s)));
        done(b);
    }
    IMFSourceReader_Release(r);
    refused(L"C:\\PORTALS\\APPS\\INTER.MP4", "interlaced");
    refused(L"C:\\PORTALS\\APPS\\TENBIT.MP4", "10-bit");
    MFShutdown();
    plog("RESULT mfmp4 %s\n", fails ? "FAIL" : "OK");
    return fails != 0;
}
