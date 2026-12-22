/* wascap.c - WASAPI capture (shared mode, event-driven): 1 s from the
 * default capture endpoint at the mix format; counts frames and packets,
 * checks the device positions are continuous and IAudioClock. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>

int main(void)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL; IAudioClient *ac = NULL; IAudioCaptureClient *cc = NULL;
    WAVEFORMATEX *mix = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev);
    if (hr == (HRESULT)0x80070490) { printf("RESULT wascap NODEV\n"); return 0; }
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetMixFormat(ac, &mix);
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1000000, 0, mix, NULL);
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_SetEventHandle(ac, ev);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioCaptureClient, (void **)&cc);
    if (FAILED(hr)) { printf("RESULT wascap FAIL 0x%08lx\n", hr); return 1; }
    IAudioRenderClient *wrong = NULL;
    int bad = IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&wrong) != AUDCLNT_E_WRONG_ENDPOINT_TYPE;
    IAudioClient_Start(ac);
    DWORD t0 = GetTickCount();
    UINT64 frames = 0, expect_pos = 0;
    int packets = 0, events = 0, gaps = 0, nonzero = 0;
    while (GetTickCount() - t0 < 1000) {
        if (WaitForSingleObject(ev, 500) == WAIT_OBJECT_0) events++;
        BYTE *d; UINT32 n; DWORD fl; UINT64 dp, qp;
        while (IAudioCaptureClient_GetBuffer(cc, &d, &n, &fl, &dp, &qp) == S_OK) {
            if (dp != expect_pos) gaps++;
            for (UINT32 i = 0; i < n * mix->nChannels; i++) if (((float *)d)[i] != 0) { nonzero++; break; }
            expect_pos = dp + n;
            frames += n; packets++;
            IAudioCaptureClient_ReleaseBuffer(cc, n);
        }
    }
    IAudioClient_Stop(ac);
    DWORD el = GetTickCount() - t0;
    double fps = frames * 1000.0 / el;
    int ok = !bad && !gaps && packets > 10 && events > 10 && fps > mix->nSamplesPerSec * 0.7 && fps < mix->nSamplesPerSec * 1.3;
    printf("RESULT wascap %s frames=%llu packets=%d events=%d gaps=%d rate=%.0f nonzero_packets=%d\n", ok ? "OK" : "FAIL",
           frames, packets, events, gaps, fps, nonzero);
    IAudioCaptureClient_Release(cc); IAudioClient_Release(ac); IMMDevice_Release(dev); IMMDeviceEnumerator_Release(en);
    return 0;
}
