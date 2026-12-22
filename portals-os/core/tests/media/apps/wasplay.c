/* wasplay.c FREQ MS - WASAPI shared mode in polling mode (no event): a sine
 * at FREQ Hz (amplitude 12000) as 44.1 kHz 16-bit stereo through
 * AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM (the mixer converts to 48 kHz), for MS
 * milliseconds. Used with dsplay and wotone: three APIs at the same time. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

int main(int argc, char **argv)
{
    int freq = argc > 1 ? atoi(argv[1]) : 2000, ms = argc > 2 ? atoi(argv[2]) : 3000;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL; IAudioClient *ac = NULL; IAudioRenderClient *rc = NULL; IAudioClock *clk = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eMultimedia, &dev);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 };
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 2000000, 0, &wf, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&rc);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &IID_IAudioClock, (void **)&clk);
    if (FAILED(hr)) { printf("RESULT wasplay FAIL 0x%08lx\n", hr); return 1; }
    UINT32 bufsz = 0;
    IAudioClient_GetBufferSize(ac, &bufsz);
    int total = 44100 * ms / 1000, written = 0, started = 0;
    double ph = 0, step = 2 * 3.14159265358979 * freq / 44100;
    DWORD t0 = GetTickCount();
    while (written < total) {
        UINT32 pad = 0;
        IAudioClient_GetCurrentPadding(ac, &pad);
        UINT32 n = bufsz - pad;
        if (n > (UINT32)(total - written)) n = total - written;
        BYTE *d;
        if (n && SUCCEEDED(IAudioRenderClient_GetBuffer(rc, n, &d))) {
            short *s = (short *)d;
            for (UINT32 i = 0; i < n; i++, ph += step) s[2 * i] = s[2 * i + 1] = (short)(12000 * sin(ph));
            IAudioRenderClient_ReleaseBuffer(rc, n, 0);
            written += n;
        }
        if (!started) { IAudioClient_Start(ac); started = 1; }
        Sleep(20);
    }
    UINT64 pos = 0, f = 1;
    IAudioClock_GetFrequency(clk, &f);
    for (int k = 0; k < 300; k++) { IAudioClock_GetPosition(clk, &pos, NULL); if (pos >= (UINT64)written * 4) break; Sleep(10); }
    IAudioClient_Stop(ac);
    DWORD el = GetTickCount() - t0;
    printf("RESULT wasplay %s freq=%d heard=%.2fs elapsed=%lums\n", pos >= (UINT64)written * 4 && el < (DWORD)ms + 2000 ? "OK" : "FAIL",
           freq, (double)pos / f, el);
    IAudioClock_Release(clk); IAudioRenderClient_Release(rc); IAudioClient_Release(ac); IMMDevice_Release(dev); IMMDeviceEnumerator_Release(en);
    return 0;
}
