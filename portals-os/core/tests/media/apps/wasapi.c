/* wasapi.c - WASAPI shared mode, event-driven: 440 Hz float32 at the mix
 * format, 2 s at full volume, then 2 s with the endpoint (master) volume at
 * 0.5 (IAudioEndpointVolume::SetMasterVolumeLevelScalar), then the volume
 * back to 1.0. Also checks MMDevAPI (enumeration, ids, FriendlyName,
 * notification callback registration), GetMixFormat, IsFormatSupported,
 * exclusive mode refused, AUTOCONVERTPCM, GetDevicePeriod, IAudioClock,
 * ISimpleAudioVolume, IAudioClient3. tests/media/analyze.py measures the WAV.
 * Prints "RESULT wasapi OK ..." or "RESULT wasapi FAIL ...". */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <math.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("wasapi: FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* a do-nothing IMMNotificationClient */
static HRESULT STDMETHODCALLTYPE nc_qi(IMMNotificationClient *t, REFIID r, void **o) { (void)r; *o = t; return S_OK; }
static ULONG STDMETHODCALLTYPE nc_ref(IMMNotificationClient *t) { (void)t; return 1; }
static HRESULT STDMETHODCALLTYPE nc_state(IMMNotificationClient *t, LPCWSTR id, DWORD s) { (void)t; (void)id; (void)s; return S_OK; }
static HRESULT STDMETHODCALLTYPE nc_dev(IMMNotificationClient *t, LPCWSTR id) { (void)t; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE nc_def(IMMNotificationClient *t, EDataFlow f, ERole r, LPCWSTR id) { (void)t; (void)f; (void)r; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE nc_prop(IMMNotificationClient *t, LPCWSTR id, const PROPERTYKEY k) { (void)t; (void)id; (void)k; return S_OK; }
static IMMNotificationClientVtbl nc_vtbl = { nc_qi, nc_ref, nc_ref, nc_state, nc_dev, nc_dev, nc_def, nc_prop };
static IMMNotificationClient nc = { &nc_vtbl };

int main(void)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr)) { printf("RESULT wasapi FAIL CoCreateInstance 0x%08lx\n", hr); return 1; }
    IMMDeviceCollection *col;
    UINT nr = 0, nc_ = 0;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col))) { IMMDeviceCollection_GetCount(col, &nr); IMMDeviceCollection_Release(col); }
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col))) { IMMDeviceCollection_GetCount(col, &nc_); IMMDeviceCollection_Release(col); }
    CHECK(nr == 1, "render endpoints %u", nr);
    CHECK(IMMDeviceEnumerator_RegisterEndpointNotificationCallback(en, &nc) == S_OK, "RegisterEndpointNotificationCallback");
    IMMDevice *dev = NULL;
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (FAILED(hr)) { printf("RESULT wasapi FAIL GetDefaultAudioEndpoint 0x%08lx\n", hr); return 1; }
    LPWSTR id = NULL;
    IMMDevice_GetId(dev, &id);
    IMMDevice *dev2 = NULL;
    CHECK(id && IMMDeviceEnumerator_GetDevice(en, id, &dev2) == S_OK && dev2, "GetDevice(GetId())");
    IPropertyStore *ps = NULL;
    PROPVARIANT pv; PropVariantInit(&pv);
    char name[128] = "";
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
        WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, name, sizeof name, NULL, NULL);
    PropVariantClear(&pv);
    CHECK(!strncmp(name, "Speakers (", 10), "FriendlyName \"%s\"", name);
    IMMEndpoint *ep = NULL;
    EDataFlow flow = eAll;
    if (SUCCEEDED(IMMDevice_QueryInterface(dev, &IID_IMMEndpoint, (void **)&ep))) { IMMEndpoint_GetDataFlow(ep, &flow); IMMEndpoint_Release(ep); }
    CHECK(flow == eRender, "IMMEndpoint::GetDataFlow %d", flow);
    printf("wasapi: %u render, %u capture endpoint(s); default \"%s\"\n", nr, nc_, name);

    IAudioClient *ac = NULL;
    hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (FAILED(hr)) { printf("RESULT wasapi FAIL Activate 0x%08lx\n", hr); return 1; }
    WAVEFORMATEX *mix = NULL;
    IAudioClient_GetMixFormat(ac, &mix);
    WAVEFORMATEXTENSIBLE *mx = (WAVEFORMATEXTENSIBLE *)mix;
    CHECK(mix && mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->nChannels == 2 && mix->nSamplesPerSec == 48000 &&
          mix->wBitsPerSample == 32 && mx->SubFormat.Data1 == 3 && mx->SubFormat.Data2 == 0 && mx->SubFormat.Data3 == 0x10, "mix format");
    REFERENCE_TIME defp = 0, minp = 0;
    IAudioClient_GetDevicePeriod(ac, &defp, &minp);
    CHECK(defp > 0 && minp > 0 && minp <= defp, "GetDevicePeriod %lld %lld", defp, minp);
    WAVEFORMATEX s16 = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 }, *closest = NULL;
    hr = IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_SHARED, &s16, &closest);
    CHECK(hr == S_FALSE && closest && closest->nSamplesPerSec == 48000, "IsFormatSupported(44.1k) 0x%08lx", hr);
    if (closest) CoTaskMemFree(closest);
    closest = NULL;
    CHECK(IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_SHARED, mix, &closest) == S_OK && !closest, "IsFormatSupported(mix)");
    CHECK(IAudioClient_IsFormatSupported(ac, AUDCLNT_SHAREMODE_EXCLUSIVE, mix, NULL) == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED, "exclusive IsFormatSupported");
    CHECK(IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_EXCLUSIVE, 0, 100000, 100000, mix, NULL) == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED, "exclusive Initialize");
    {   /* 44.1 kHz int16: refused without AUTOCONVERTPCM, taken with it */
        IAudioClient *c2 = NULL;
        IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&c2);
        CHECK(IAudioClient_Initialize(c2, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &s16, NULL) == AUDCLNT_E_UNSUPPORTED_FORMAT, "44.1k without AUTOCONVERTPCM");
        CHECK(IAudioClient_Initialize(c2, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                      1000000, 0, &s16, NULL) == S_OK, "44.1k with AUTOCONVERTPCM");
        UINT32 bs = 0;
        IAudioClient_GetBufferSize(c2, &bs);
        CHECK(bs >= 44100 / 10, "AUTOCONVERTPCM buffer %u frames for 100 ms", bs);
        CHECK(IAudioClient_Initialize(c2, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, NULL) == AUDCLNT_E_ALREADY_INITIALIZED, "second Initialize");
        IAudioClient_Release(c2);
        IAudioClient3 *c3 = NULL;
        UINT32 d3 = 0, f3 = 0, mn3 = 0, mx3 = 0;
        IMMDevice_Activate(dev, &IID_IAudioClient3, CLSCTX_ALL, NULL, (void **)&c3);
        CHECK(c3 && IAudioClient3_GetSharedModeEnginePeriod(c3, mix, &d3, &f3, &mn3, &mx3) == S_OK && d3 > 0, "IAudioClient3 engine period");
        if (c3) IAudioClient3_Release(c3);
    }

    /* the stream: event-driven, mix format */
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, NULL);
    if (FAILED(hr)) { printf("RESULT wasapi FAIL Initialize 0x%08lx\n", hr); return 1; }
    CHECK(IAudioClient_Start(ac) == AUDCLNT_E_EVENTHANDLE_NOT_SET, "Start without an event handle");
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(IAudioClient_SetEventHandle(ac, ev) == S_OK, "SetEventHandle");
    UINT32 bufsz = 0;
    IAudioClient_GetBufferSize(ac, &bufsz);
    REFERENCE_TIME lat = 0;
    IAudioClient_GetStreamLatency(ac, &lat);
    IAudioRenderClient *rc = NULL;
    IAudioClock *clk = NULL;
    ISimpleAudioVolume *sv = NULL;
    IAudioCaptureClient *wrong = NULL;
    IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&rc);
    IAudioClient_GetService(ac, &IID_IAudioClock, (void **)&clk);
    IAudioClient_GetService(ac, &IID_ISimpleAudioVolume, (void **)&sv);
    CHECK(rc && clk && sv, "GetService");
    CHECK(IAudioClient_GetService(ac, &IID_IAudioCaptureClient, (void **)&wrong) == AUDCLNT_E_WRONG_ENDPOINT_TYPE, "capture client on a render stream");
    float v = 0;
    CHECK(sv && ISimpleAudioVolume_SetMasterVolume(sv, 1.0f, NULL) == S_OK && ISimpleAudioVolume_GetMasterVolume(sv, &v) == S_OK && v == 1.0f, "ISimpleAudioVolume");
    IAudioEndpointVolume *epv = NULL;
    IMMDevice_Activate(dev, &IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&epv);
    CHECK(epv != NULL, "IAudioEndpointVolume");
    float mn = 0, mxv = 0, inc = 0;
    if (epv) { IAudioEndpointVolume_GetVolumeRange(epv, &mn, &mxv, &inc); IAudioEndpointVolume_SetMasterVolumeLevelScalar(epv, 1.0f, NULL); }
    UINT64 freq = 0;
    IAudioClock_GetFrequency(clk, &freq);
    printf("wasapi: buffer %u frames, period %lld, latency %lld (100 ns), clock %llu Hz, volume range %.1f..%.1f dB\n",
           bufsz, defp, lat, freq, mn, mxv);

    const int rate = mix->nSamplesPerSec, total = rate * 4;
    double ph = 0, step = 2 * 3.14159265358979 * 440 / rate;
    int written = 0, events = 0, halved = 0;
    BYTE *data;
    /* pre-fill the whole buffer, then start */
    if (SUCCEEDED(IAudioRenderClient_GetBuffer(rc, bufsz, &data))) {
        float *f = (float *)data;
        for (UINT32 i = 0; i < bufsz; i++, ph += step) f[2 * i] = f[2 * i + 1] = (float)(0.5 * sin(ph));
        IAudioRenderClient_ReleaseBuffer(rc, bufsz, 0);
        written += bufsz;
    } else CHECK(0, "GetBuffer(prefill)");
    CHECK(IAudioRenderClient_GetBuffer(rc, 1, &data) == AUDCLNT_E_BUFFER_TOO_LARGE, "GetBuffer over a full buffer");
    DWORD t0 = GetTickCount();
    CHECK(IAudioClient_Start(ac) == S_OK, "Start");
    CHECK(IAudioClient_Start(ac) == AUDCLNT_E_NOT_STOPPED, "second Start");
    while (written < total) {
        if (WaitForSingleObject(ev, 2000) != WAIT_OBJECT_0) { CHECK(0, "no event for 2 s"); break; }
        events++;
        UINT32 pad = 0;
        IAudioClient_GetCurrentPadding(ac, &pad);
        UINT32 n = bufsz - pad;
        if (n > (UINT32)(total - written)) n = total - written;
        if (!n) continue;
        if (FAILED(IAudioRenderClient_GetBuffer(rc, n, &data))) { CHECK(0, "GetBuffer(%u) pad %u", n, pad); break; }
        float *f = (float *)data;
        for (UINT32 i = 0; i < n; i++, ph += step) f[2 * i] = f[2 * i + 1] = (float)(0.5 * sin(ph));
        IAudioRenderClient_ReleaseBuffer(rc, n, 0);
        written += n;
        if (!halved && written >= rate * 2) {     /* what is written from here on is heard at half amplitude */
            halved = 1;
            UINT64 p = 0;
            IAudioClock_GetPosition(clk, &p, NULL);
            /* the change takes effect at mixing time: wait until the mixer has taken what we wrote so far */
            for (int k = 0; k < 200; k++) { IAudioClient_GetCurrentPadding(ac, &pad); if (pad < (UINT32)rate / 50) break; Sleep(2); }
            if (epv) IAudioEndpointVolume_SetMasterVolumeLevelScalar(epv, 0.5f, NULL);
            printf("wasapi: endpoint volume 0.5 at stream second %.3f (heard %.3f)\n", (double)written / rate, (double)p / freq);
        }
    }
    /* drain: until the clock says everything was heard */
    UINT64 pos = 0;
    for (int k = 0; k < 400; k++) {
        IAudioClock_GetPosition(clk, &pos, NULL);
        if (pos >= (UINT64)written * mix->nBlockAlign) break;
        Sleep(10);
    }
    DWORD el = GetTickCount() - t0;
    float sc = 0;
    if (epv) { IAudioEndpointVolume_GetMasterVolumeLevelScalar(epv, &sc); CHECK(fabsf(sc - 0.5f) < 0.01f, "endpoint scalar %.3f", sc); }
    float db = 0;
    if (epv) { IAudioEndpointVolume_GetMasterVolumeLevel(epv, &db); CHECK(fabsf(db + 6.02f) < 0.1f, "endpoint level %.2f dB", db); }
    IAudioClient_Stop(ac);
    if (epv) IAudioEndpointVolume_SetMasterVolumeLevelScalar(epv, 1.0f, NULL);
    BOOL mute = TRUE;
    if (epv) { IAudioEndpointVolume_GetMute(epv, &mute); CHECK(!mute, "mute"); }
    UINT32 pad = 99;
    IAudioClient_GetCurrentPadding(ac, &pad);
    CHECK(IAudioClient_Reset(ac) == S_OK, "Reset");
    CHECK(pos == (UINT64)written * mix->nBlockAlign, "clock position %llu of %llu bytes", pos, (UINT64)written * mix->nBlockAlign);
    CHECK(el > 3700 && el < 6000, "4 s of sound took %lu ms", el);
    CHECK(events > 4 * 1000 / 30, "%d events in 4 s", events);
    printf("wasapi: %d frames written in %lu ms, %d events, clock %.3f s\n", written, el, events, (double)pos / freq);
    IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(en, &nc);
    if (epv) IAudioEndpointVolume_Release(epv);
    IAudioClock_Release(clk); ISimpleAudioVolume_Release(sv); IAudioRenderClient_Release(rc); IAudioClient_Release(ac);
    IMMDevice_Release(dev); IMMDeviceEnumerator_Release(en);
    CoTaskMemFree(mix); CoTaskMemFree(id);
    if (fails) { printf("RESULT wasapi FAIL %d\n", fails); return 1; }
    printf("RESULT wasapi OK events=%d\n", events);
    return 0;
}
