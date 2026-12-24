/* xa2.c - XAudio2 2.9 and 2.7, X3DAudio and XInput (tests/audio/run.sh boot 4,
 * intel-hda into a WAV file). Plays segments of about 800 ms with silence in
 * between, which analyze.py --expect xaudio2 measures:
 *   1  440 Hz    mono 16-bit 22.05 kHz, looping, volume 0.5
 *   2  880 Hz    the same voice at frequency ratio 2
 *   3  1000 Hz   output matrix: right channel only
 *   4  1500 Hz   float, through a submix voice of 24 kHz at volume 0.5
 *   5  300 + 3000 Hz  a low-pass filter at 500 Hz
 *   6  700 + 1200 Hz  two voices started together by CommitChanges
 *   7  600 Hz    Microsoft ADPCM
 *   8  2000 Hz   XAudio2 2.7 through CoCreateInstance
 * The program itself checks the callbacks and loop counts, SamplesPlayed, the
 * volume meter, error codes, X3DAudioCalculate and XInput without a pad. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <xaudio2.h>
#include <xaudio2fx.h>
#include <xinput.h>
#include <stdio.h>
#include <math.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("xa2: FAILED "); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define PI 3.14159265358979

/* ---- callbacks ---- */
static volatile LONG n_start, n_end, n_loop, n_stream, n_pass, last_ctx;
static void WINAPI on_pass(IXAudio2VoiceCallback *t, UINT32 b) { (void)t; (void)b; InterlockedIncrement(&n_pass); }
static void WINAPI on_passend(IXAudio2VoiceCallback *t) { (void)t; }
static void WINAPI on_stream(IXAudio2VoiceCallback *t) { (void)t; InterlockedIncrement(&n_stream); }
static void WINAPI on_start(IXAudio2VoiceCallback *t, void *c) { (void)t; (void)c; InterlockedIncrement(&n_start); }
static void WINAPI on_end(IXAudio2VoiceCallback *t, void *c) { (void)t; InterlockedExchange(&last_ctx, (LONG)(LONG_PTR)c); InterlockedIncrement(&n_end); }
static void WINAPI on_loop(IXAudio2VoiceCallback *t, void *c) { (void)t; (void)c; InterlockedIncrement(&n_loop); }
static void WINAPI on_error(IXAudio2VoiceCallback *t, void *c, HRESULT e) { (void)t; (void)c; (void)e; }
static IXAudio2VoiceCallbackVtbl cbv = { on_pass, on_passend, on_stream, on_start, on_end, on_loop, on_error };
static IXAudio2VoiceCallback cb = { &cbv };

static short tone16[22050], tone1k[48000];
static float tonef[24000], two[48000];
static BYTE adpcm[256 * 200];

static WAVEFORMATEX wfx(int tag, int ch, int rate, int bits) { WAVEFORMATEX w = { tag, ch, rate, rate * ch * bits / 8, ch * bits / 8, bits, 0 }; return w; }
static XAUDIO2_BUFFER loop_buf(const void *p, UINT32 bytes) { XAUDIO2_BUFFER b = { 0 }; b.AudioBytes = bytes; b.pAudioData = p; b.LoopCount = XAUDIO2_LOOP_INFINITE; return b; }

/* a simple Microsoft ADPCM encoder: predictor 0, mono, 256-byte blocks of 500 samples */
static int encode(const short *in, int blocks)
{
    static const int ad[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
    for (int b = 0; b < blocks; b++, in += 500) {
        BYTE *o = adpcm + 256 * b;
        int dl = 400, s1 = in[1], s2 = in[0];
        o[0] = 0; o[1] = dl & 255; o[2] = dl >> 8; o[3] = s1 & 255; o[4] = (s1 >> 8) & 255; o[5] = s2 & 255; o[6] = (s2 >> 8) & 255;
        for (int i = 2; i < 500; i++) {
            int e = in[i] - s1, q = (e + (e >= 0 ? dl / 2 : -dl / 2)) / dl;
            q = q > 7 ? 7 : q < -8 ? -8 : q;
            int x = s1 + q * dl;
            x = x > 32767 ? 32767 : x < -32768 ? -32768 : x;
            s1 = x;
            if (i & 1) o[7 + (i - 2) / 2] |= q & 15; else o[7 + (i - 2) / 2] = (BYTE)((q & 15) << 4);
            dl = ad[q & 15] * dl / 256; if (dl < 16) dl = 16;
        }
    }
    return blocks * 256;
}

/* ---- X3DAudio (no header in mingw-w64) ---- */
typedef struct { float x, y, z; } V3;
#pragma pack(push, 1)
typedef struct { V3 front, top, pos, vel; void *cone; } LIS;
typedef struct { void *cone; V3 front, top, pos, vel; float inner, innera; UINT32 ch; float radius, *az; void *c[5]; float dist, dop; } EMI;
typedef struct { float *m, *delay; UINT32 sc, dc; float lpf, lpfr, rev, doppler, angle, distance, ev, lv; } DSPS;
#pragma pack(pop)
typedef HRESULT (WINAPI *x3di)(DWORD, float, BYTE *);
typedef void (WINAPI *x3dc)(const BYTE *, const LIS *, const EMI *, UINT32, DSPS *);
static int near_(float a, float b) { return fabsf(a - b) < 0.01f; }
static void x3d(HMODULE dll)
{
    x3di init = (x3di)GetProcAddress(dll, "X3DAudioInitialize");
    x3dc calc = (x3dc)GetProcAddress(dll, "X3DAudioCalculate");
    CHECK(init && calc, "X3DAudio exports");
    if (!init || !calc) return;
    BYTE h[20];
    init(3, 343.0f, h);
    LIS l = { { 0, 0, 1 }, { 0, 1, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, NULL };
    EMI e = { NULL, { 0, 0, 1 }, { 0, 1, 0 }, { 0, 0, 1 }, { 0, 0, 0 }, 0, 0, 1, 0, NULL, { 0 }, 1, 1 };
    float m[8]; DSPS d = { m, NULL, 1, 2 };
    calc(h, &l, &e, 0x65, &d);
    CHECK(near_(m[0], 0.707f) && near_(m[1], 0.707f) && near_(d.distance, 1), "ahead: %f %f", m[0], m[1]);
    e.pos = (V3){ 4, 0, 0 };                                       /* right, 4 units away: a quarter of the volume */
    calc(h, &l, &e, 0x65, &d);
    CHECK(near_(m[0], 0) && near_(m[1], 0.25f) && near_(d.distance, 4) && d.lpf <= 0.76f, "right: %f %f lpf %f", m[0], m[1], d.lpf);
    e.pos = (V3){ -1, 0, 0 };
    calc(h, &l, &e, 1, &d);
    CHECK(near_(m[0], 1) && near_(m[1], 0), "left: %f %f", m[0], m[1]);
    e.pos = (V3){ 0, 0, 10 }; e.vel = (V3){ 0, 0, -34.3f };           /* comes at a tenth of the speed of sound */
    calc(h, &l, &e, 0x20, &d);
    CHECK(near_(d.doppler, 1.0f / 0.9f) && near_(d.ev, 34.3f), "Doppler factor %f, velocity %f", d.doppler, d.ev);
    BYTE q[20]; float m6[6]; DSPS s = { m6, NULL, 1, 6 };
    init(0x3F, 343.0f, q);                                            /* 5.1: behind on the right */
    e.pos = (V3){ 0.7071f, 0, -0.7071f };
    calc(q, &l, &e, 1, &s);
    CHECK(near_(m6[5], 1) && near_(m6[0], 0) && near_(m6[4], 0) && near_(m6[3], 0), "5.1 back right: %f %f %f %f %f %f", m6[0], m6[1], m6[2], m6[3], m6[4], m6[5]);
}

static void xinput(const char *name)
{
    HMODULE x = LoadLibraryA(name);
    CHECK(x != NULL, "LoadLibrary(%s)", name);
    if (!x) return;
    DWORD (WINAPI *gs)(DWORD, XINPUT_STATE *) = (void *)GetProcAddress(x, "XInputGetState");
    DWORD (WINAPI *gsx)(DWORD, XINPUT_STATE *) = (void *)GetProcAddress(x, (LPCSTR)100);
    DWORD (WINAPI *ss)(DWORD, XINPUT_VIBRATION *) = (void *)GetProcAddress(x, "XInputSetState");
    DWORD (WINAPI *gc)(DWORD, DWORD, XINPUT_CAPABILITIES *) = (void *)GetProcAddress(x, "XInputGetCapabilities");
    CHECK(gs && gsx && ss && gc, "%s exports %p %p %p %p", name, gs, gsx, ss, gc);
    if (!gs || !gsx || !ss || !gc) return;
    XINPUT_STATE st; XINPUT_VIBRATION vb = { 0, 0 }; XINPUT_CAPABILITIES cp;
    for (DWORD i = 0; i < 4; i++)
        CHECK(gs(i, &st) == ERROR_DEVICE_NOT_CONNECTED && gsx(i, &st) == ERROR_DEVICE_NOT_CONNECTED && ss(i, &vb) == ERROR_DEVICE_NOT_CONNECTED &&
              gc(i, XINPUT_FLAG_GAMEPAD, &cp) == ERROR_DEVICE_NOT_CONNECTED, "%s slot %lu", name, i);
    CHECK(gs(4, &st) == ERROR_BAD_ARGUMENTS, "%s slot 4", name);
}

int main(void)
{
    for (int i = 0; i < 22050; i++) tone16[i] = (short)lround(16000 * sin(2 * PI * 440 * i / 22050));
    for (int i = 0; i < 48000; i++) tone1k[i] = (short)lround(12000 * sin(2 * PI * 1000 * i / 48000));
    for (int i = 0; i < 24000; i++) tonef[i] = (float)(0.5 * sin(2 * PI * 1500 * i / 24000));
    for (int i = 0; i < 48000; i++) two[i] = (float)(0.25 * sin(2 * PI * 300 * i / 48000) + 0.25 * sin(2 * PI * 3000 * i / 48000));
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    xinput("xinput1_4.dll"); xinput("xinput1_3.dll"); xinput("xinput9_1_0.dll");
    HMODULE dll = LoadLibraryA("xaudio2_9.dll");
    HRESULT (WINAPI *create)(IXAudio2 **, UINT32, XAUDIO2_PROCESSOR) = dll ? (void *)GetProcAddress(dll, "XAudio2Create") : NULL;
    CHECK(create && GetProcAddress(LoadLibraryA("xaudio2_8.dll"), "XAudio2Create"), "XAudio2Create exports");
    if (!create) { printf("RESULT xa2 FAIL\n"); return 1; }
    x3d(dll);

    IXAudio2 *xa = NULL; IXAudio2MasteringVoice *mv = NULL; IXAudio2SourceVoice *v = NULL, *w = NULL; IXAudio2SubmixVoice *sm = NULL;
    HRESULT hr = create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR);
    CHECK(hr == S_OK && xa, "XAudio2Create 0x%08lx", hr);
    WAVEFORMATEX f = wfx(1, 1, 22050, 16);
    hr = IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, NULL, NULL, NULL);
    CHECK(hr == XAUDIO2_E_INVALID_CALL, "source voice before the mastering voice: 0x%08lx", hr);
    hr = IXAudio2_CreateMasteringVoice(xa, &mv, 0, 0, 0, NULL, NULL, AudioCategory_GameEffects);
    CHECK(hr == S_OK && mv, "CreateMasteringVoice 0x%08lx", hr);
    if (!mv) { printf("RESULT xa2 FAIL\n"); return 1; }
    XAUDIO2_VOICE_DETAILS vd;
    IXAudio2MasteringVoice_GetVoiceDetails(mv, &vd);
    CHECK(vd.InputChannels == 2 && vd.InputSampleRate == 48000, "master %u ch %u Hz", vd.InputChannels, vd.InputSampleRate);

    /* 1: 440 Hz, 2: ratio 2 */
    hr = IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, NULL, NULL, NULL);
    CHECK(hr == S_OK, "CreateSourceVoice 0x%08lx", hr);
    XAUDIO2_BUFFER b = loop_buf(tone16, sizeof tone16);
    CHECK(IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL) == S_OK, "SubmitSourceBuffer");
    IXAudio2SourceVoice_SetVolume(v, 0.5f, 0);
    IXAudio2SourceVoice_Start(v, 0, 0);
    Sleep(800);
    IXAudio2SourceVoice_Stop(v, 0, 0);
    XAUDIO2_VOICE_STATE st;
    IXAudio2SourceVoice_GetState(v, &st, 0);
    CHECK(st.BuffersQueued == 1 && st.SamplesPlayed > 22050 * 7 / 10 && st.SamplesPlayed < 22050 * 12 / 10, "state: %u queued, %llu played", st.BuffersQueued, st.SamplesPlayed);
    Sleep(300);
    IXAudio2SourceVoice_SetFrequencyRatio(v, 2.0f, 0);
    IXAudio2SourceVoice_Start(v, 0, 0);
    Sleep(800);
    IXAudio2SourceVoice_DestroyVoice(v);
    Sleep(300);
    /* 3: only on the right */
    f = wfx(1, 1, 48000, 16);
    IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, NULL, NULL, NULL);
    b = loop_buf(tone1k, sizeof tone1k);
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    float mx[2] = { 0, 1 };
    CHECK(IXAudio2SourceVoice_SetOutputMatrix(v, (IXAudio2Voice *)mv, 1, 2, mx, 0) == S_OK, "SetOutputMatrix");
    CHECK(IXAudio2SourceVoice_SetOutputMatrix(v, (IXAudio2Voice *)mv, 2, 2, mx, 0) != S_OK, "SetOutputMatrix with a wrong channel count");
    IXAudio2SourceVoice_Start(v, 0, 0);
    Sleep(800);
    IXAudio2SourceVoice_DestroyVoice(v);
    Sleep(300);
    /* 4: through a submix voice, with the volume meter on it */
    hr = IXAudio2_CreateSubmixVoice(xa, &sm, 1, 24000, 0, 0, NULL, NULL);
    CHECK(hr == S_OK, "CreateSubmixVoice 0x%08lx", hr);
    HRESULT (WINAPI *meter)(IUnknown **) = (void *)GetProcAddress(dll, "CreateAudioVolumeMeter");
    IUnknown *mt = NULL;
    CHECK(meter && meter(&mt) == S_OK && mt, "CreateAudioVolumeMeter");
    XAUDIO2_EFFECT_DESCRIPTOR ed = { mt, TRUE, 1 };
    XAUDIO2_EFFECT_CHAIN ec = { 1, &ed };
    hr = IXAudio2SubmixVoice_SetEffectChain(sm, &ec);
    CHECK(hr == S_OK, "SetEffectChain 0x%08lx", hr);
    IUnknown_Release(mt);
    IXAudio2SubmixVoice_SetVolume(sm, 0.5f, 0);
    f = wfx(3, 1, 24000, 32);
    XAUDIO2_SEND_DESCRIPTOR sd = { 0, (IXAudio2Voice *)sm };
    XAUDIO2_VOICE_SENDS vs = { 1, &sd };
    hr = IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, NULL, &vs, NULL);
    CHECK(hr == S_OK, "source voice to the submix 0x%08lx", hr);
    b = loop_buf(tonef, sizeof tonef);
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    IXAudio2SourceVoice_Start(v, 0, 0);
    Sleep(700);
    float pk = 0, rms = 0;
#pragma pack(push, 1)
    struct { float *peak, *rms; UINT32 ch; } lv = { &pk, &rms, 1 };           /* XAUDIO2FX_VOLUMEMETER_LEVELS */
#pragma pack(pop)
    IXAudio2SubmixVoice_GetEffectParameters(sm, 0, &lv, sizeof lv);
    CHECK(pk > 0.48f && pk < 0.52f && rms > 0.34f && rms < 0.37f, "volume meter: peak %f rms %f", pk, rms);
    Sleep(100);
    IXAudio2SourceVoice_DestroyVoice(v);
    IXAudio2SubmixVoice_DestroyVoice(sm);
    Sleep(300);
    /* 5: a filter */
    f = wfx(3, 1, 48000, 32);
    IXAudio2_CreateSourceVoice(xa, &v, &f, XAUDIO2_VOICE_USEFILTER, 2.0f, NULL, NULL, NULL);
    XAUDIO2_FILTER_PARAMETERS fp = { LowPassFilter, (float)(2 * sin(PI * 500 / 48000)), 1.0f };
    CHECK(IXAudio2SourceVoice_SetFilterParameters(v, &fp, 0) == S_OK, "SetFilterParameters");
    b = loop_buf(two, sizeof two);
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    IXAudio2SourceVoice_Start(v, 0, 0);
    Sleep(800);
    IXAudio2SourceVoice_DestroyVoice(v);
    /* callbacks, silently: 4800 samples, a loop region of 960 played 3 more times, two more buffers */
    f = wfx(1, 1, 48000, 16);
    IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, &cb, NULL, NULL);
    IXAudio2SourceVoice_SetVolume(v, 0, 0);
    memset(&b, 0, sizeof b);
    b.AudioBytes = 9600; b.pAudioData = (BYTE *)tone1k; b.LoopBegin = 1920; b.LoopLength = 960; b.LoopCount = 3; b.pContext = (void *)1;
    CHECK(IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL) == S_OK, "loop region");
    memset(&b, 0, sizeof b);
    b.AudioBytes = 960; b.pAudioData = (BYTE *)tone1k; b.pContext = (void *)2;
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    b.Flags = XAUDIO2_END_OF_STREAM; b.pContext = (void *)3;
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    b.LoopBegin = 100; b.Flags = 0;
    CHECK(IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL) == XAUDIO2_E_INVALID_CALL, "LoopBegin without LoopCount");
    IXAudio2SourceVoice_Start(v, 0, 0);
    UINT64 most = 0;
    for (int i = 0; i < 300 && !n_stream; i++) { IXAudio2SourceVoice_GetState(v, &st, 0); if (st.SamplesPlayed > most) most = st.SamplesPlayed; Sleep(2); }
    IXAudio2SourceVoice_GetState(v, &st, 0);
    CHECK(n_start == 3 && n_end == 3 && n_loop == 3 && n_stream == 1 && last_ctx == 3 && n_pass > 10, "callbacks: start %ld end %ld loop %ld stream %ld context %ld pass %ld", n_start, n_end, n_loop, n_stream, last_ctx, n_pass);
    CHECK(st.BuffersQueued == 0 && st.SamplesPlayed == 0 && most <= 4800 + 3 * 960 + 960 && most >= 4800, "SamplesPlayed %llu, at most %llu", st.SamplesPlayed, most);
    IXAudio2SourceVoice_Stop(v, 0, 0);
    b.LoopBegin = 0;
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    IXAudio2SourceVoice_FlushSourceBuffers(v);
    IXAudio2SourceVoice_GetState(v, &st, 0);
    Sleep(50);
    CHECK(st.BuffersQueued == 0 && n_end == 5, "FlushSourceBuffers: %u queued, %ld ends", st.BuffersQueued, n_end);
    IXAudio2SourceVoice_DestroyVoice(v);
    Sleep(200);
    /* 6: two voices started by one CommitChanges */
    static short a7[48000], a12[48000];
    for (int i = 0; i < 48000; i++) { a7[i] = (short)lround(8000 * sin(2 * PI * 700 * i / 48000)); a12[i] = (short)lround(8000 * sin(2 * PI * 1200 * i / 48000)); }
    IXAudio2_CreateSourceVoice(xa, &v, &f, 0, 2.0f, NULL, NULL, NULL);
    IXAudio2_CreateSourceVoice(xa, &w, &f, 0, 2.0f, NULL, NULL, NULL);
    b = loop_buf(a7, sizeof a7); IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
    b = loop_buf(a12, sizeof a12); IXAudio2SourceVoice_SubmitSourceBuffer(w, &b, NULL);
    IXAudio2SourceVoice_Start(v, 0, 7);
    IXAudio2SourceVoice_Start(w, 0, 7);
    Sleep(100);
    IXAudio2SourceVoice_GetState(v, &st, 0);
    CHECK(st.SamplesPlayed == 0, "started before CommitChanges");
    IXAudio2_CommitChanges(xa, 7);
    Sleep(800);
    IXAudio2SourceVoice_DestroyVoice(v);
    IXAudio2SourceVoice_DestroyVoice(w);
    Sleep(300);
    /* 7: ADPCM */
    static short t6[500 * 80];
    for (int i = 0; i < 500 * 80; i++) t6[i] = (short)lround(8000 * sin(2 * PI * 600 * i / 48000));
    UINT32 abytes = (UINT32)encode(t6, 80);
    struct { WAVEFORMATEX w; WORD spb, nc; short co[14]; } ad = { { 2, 1, 48000, 48000 * 256 / 500, 256, 4, 32 }, 500, 7, { 256, 0, 512, -256, 0, 0, 192, 64, 240, 0, 460, -208, 392, -232 } };
    hr = IXAudio2_CreateSourceVoice(xa, &v, &ad.w, 0, 2.0f, NULL, NULL, NULL);
    CHECK(hr == S_OK, "ADPCM voice 0x%08lx", hr);
    if (hr == S_OK) {
        memset(&b, 0, sizeof b); b.AudioBytes = abytes; b.pAudioData = adpcm;
        CHECK(IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL) == S_OK, "ADPCM buffer");
        IXAudio2SourceVoice_Start(v, 0, 0);
        Sleep(950);
        IXAudio2SourceVoice_GetState(v, &st, 0);
        CHECK(st.BuffersQueued == 0 && st.SamplesPlayed == 40000, "ADPCM: %llu samples played", st.SamplesPlayed);
        IXAudio2SourceVoice_DestroyVoice(v);
    }
    XAUDIO2_PERFORMANCE_DATA pd;
    IXAudio2_GetPerformanceData(xa, &pd);
    printf("xa2: latency %u samples, %u glitches\n", pd.CurrentLatencyInSamples, pd.GlitchesSinceEngineStarted);
    CHECK(pd.TotalSourceVoiceCount == 0, "%u source voices left", pd.TotalSourceVoiceCount);
    IXAudio2MasteringVoice_DestroyVoice(mv);
    IXAudio2_Release(xa);
    /* 8: XAudio2 2.7 */
    IXAudio27 *x7 = NULL; IXAudio2MasteringVoice *m7 = NULL;
    hr = CoCreateInstance(&CLSID_XAudio27, NULL, CLSCTX_INPROC_SERVER, &IID_IXAudio27, (void **)&x7);
    CHECK(hr == S_OK && x7, "CoCreateInstance(XAudio2 2.7) 0x%08lx", hr);
    if (x7) {
        UINT32 n = 0; static XAUDIO2_DEVICE_DETAILS dd;
        CHECK(IXAudio27_Initialize(x7, 0, XAUDIO2_DEFAULT_PROCESSOR) == S_OK, "Initialize");
        CHECK(IXAudio27_GetDeviceCount(x7, &n) == S_OK && n == 1 && IXAudio27_GetDeviceDetails(x7, 0, &dd) == S_OK && dd.OutputFormat.Format.nSamplesPerSec == 48000 && dd.DisplayName[0], "devices");
        hr = IXAudio27_CreateMasteringVoice(x7, &m7, 0, 0, 0, 0, NULL);
        CHECK(hr == S_OK, "2.7 mastering voice 0x%08lx", hr);
        static short t2[48000];
        for (int i = 0; i < 48000; i++) t2[i] = (short)lround(10000 * sin(2 * PI * 2000 * i / 48000));
        hr = IXAudio27_CreateSourceVoice(x7, &v, &f, 0, 2.0f, NULL, NULL, NULL);
        CHECK(hr == S_OK, "2.7 source voice 0x%08lx", hr);
        struct { UINT32 v[4]; } det = { { 9, 9, 9, 9 } };
        IXAudio2SourceVoice_GetVoiceDetails(v, (XAUDIO2_VOICE_DETAILS *)&det);
        CHECK(det.v[1] == 1 && det.v[2] == 48000 && det.v[3] == 9, "2.7 voice details %u %u %u", det.v[0], det.v[1], det.v[2]);
        b = loop_buf(t2, sizeof t2);
        IXAudio2SourceVoice_SubmitSourceBuffer(v, &b, NULL);
        IXAudio2SourceVoice_Start(v, 0, 0);
        Sleep(800);
        IXAudio2SourceVoice_DestroyVoice(v);
        IXAudio2MasteringVoice_DestroyVoice(m7);
        IXAudio27_Release(x7);
    }
    Sleep(300);
    printf("RESULT xa2 %s\n", fails ? "FAIL" : "OK");
    return fails != 0;
}
