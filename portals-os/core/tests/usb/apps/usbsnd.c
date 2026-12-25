/* usbsnd.c [seconds] - sound while devices come and go (tests/usb/sound-test.py): plays 440 Hz without a pause through waveOut
 * (WAVE_MAPPER), records from the default input whenever there is one and prints the frequency it hears, lists the
 * MMDevAPI endpoints, prints IMMNotificationClient's calls, and on "b" keeps a WASAPI client on one named endpoint. */
#define COBJMACROS
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static IMMDeviceEnumerator *en;
static void name_of(const WCHAR *id, char *o)
{
    IMMDevice *d; IPropertyStore *p; PROPVARIANT v;
    strcpy(o, "(none)");
    if (!id || FAILED(IMMDeviceEnumerator_GetDevice(en, id, &d))) return;
    PropVariantInit(&v);
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(d, STGM_READ, &p))) { if (SUCCEEDED(IPropertyStore_GetValue(p, &PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) sprintf(o, "%ls", v.pwszVal); IPropertyStore_Release(p); }
    IMMDevice_Release(d);
}
static HRESULT STDMETHODCALLTYPE n_qi(IMMNotificationClient *t, REFIID r, void **o) { (void)r; *o = t; return S_OK; }
static ULONG STDMETHODCALLTYPE n_ref(IMMNotificationClient *t) { (void)t; return 2; }
static HRESULT STDMETHODCALLTYPE n_state(IMMNotificationClient *t, LPCWSTR id, DWORD s) { char n[128]; (void)t; name_of(id, n); printf("NOTIFY state %lu %s\n", s, n); return S_OK; }
static HRESULT STDMETHODCALLTYPE n_added(IMMNotificationClient *t, LPCWSTR id) { (void)t; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE n_default(IMMNotificationClient *t, EDataFlow f, ERole r, LPCWSTR id) { char n[128]; (void)t; name_of(id, n); if (r == eConsole) printf("NOTIFY default %s %s\n", f == eRender ? "render" : "capture", n); return S_OK; }
static HRESULT STDMETHODCALLTYPE n_prop(IMMNotificationClient *t, LPCWSTR id, const PROPERTYKEY k) { (void)t; (void)id; (void)k; return S_OK; }
static IMMNotificationClientVtbl nv = { n_qi, n_ref, n_ref, n_state, n_added, n_added, n_default, n_prop };
static IMMNotificationClient nc = { &nv };

static volatile int stop;
static DWORD WINAPI play(void *arg)
{
    static short b[8][2 * 2205];
    static WAVEHDR h[8];
    WAVEFORMATEX f = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 };
    HWAVEOUT w;
    double ph = 0;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    (void)arg;
    if (waveOutOpen(&w, WAVE_MAPPER, &f, (DWORD_PTR)ev, 0, CALLBACK_EVENT)) { printf("RESULT usbsnd FAIL waveOutOpen\n"); return 1; }
    for (int i = 0; i < 8; i++) { h[i].lpData = (char *)b[i]; h[i].dwBufferLength = sizeof b[i]; waveOutPrepareHeader(w, &h[i], sizeof h[i]); h[i].dwFlags |= WHDR_DONE; }
    for (int i = 0; !stop; i = (i + 1) & 7) {
        while (!(h[i].dwFlags & WHDR_DONE) && !stop) WaitForSingleObject(ev, 100);
        for (int k = 0; k < 2205; k++) { short v = (short)(12000 * sin(ph)); ph += 2 * M_PI * 440 / 44100; b[i][2 * k] = b[i][2 * k + 1] = v; }
        waveOutWrite(w, &h[i], sizeof h[i]);
    }
    waveOutReset(w);
    for (int i = 0; i < 8; i++) waveOutUnprepareHeader(w, &h[i], sizeof h[i]);
    waveOutClose(w);
    return 0;
}
static DWORD WINAPI rec(void *arg)
{
    static short b[4][8000];
    static WAVEHDR h[4];
    WAVEFORMATEX f = { WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0 };
    (void)arg;
    while (!stop) {
        HWAVEIN w;
        if (!waveInGetNumDevs() || waveInOpen(&w, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL)) { Sleep(200); continue; }
        printf("REC open, %u input device(s)\n", waveInGetNumDevs());
        for (int i = 0; i < 4; i++) { h[i].lpData = (char *)b[i]; h[i].dwBufferLength = sizeof b[i]; h[i].dwFlags = 0; waveInPrepareHeader(w, &h[i], sizeof h[i]); waveInAddBuffer(w, &h[i], sizeof h[i]); }
        waveInStart(w);
        DWORD last = GetTickCount();
        for (int i = 0; !stop && waveInGetNumDevs(); ) {
            if (!(h[i].dwFlags & WHDR_DONE)) { Sleep(20); if (GetTickCount() - last > 5000) break; continue; }
            last = GetTickCount();
            double bestp = 0, sum = 0; int bestf = 0, n = 8000;
            for (int k = 0; k < n; k++) sum += (double)b[i][k] * b[i][k];
            for (int fr = 200; fr <= 3000; fr += 10) {
                double c = 2 * cos(2 * M_PI * fr / 16000), s1 = 0, s2 = 0;
                for (int k = 0; k < 2000; k++) { double s0 = b[i][k + 3000] + c * s1 - s2; s2 = s1; s1 = s0; }
                double p = s1 * s1 + s2 * s2 - c * s1 * s2;
                if (p > bestp) { bestp = p; bestf = fr; }
            }
            printf("REC %d Hz rms %d\n", bestf, (int)sqrt(sum / n));
            waveInAddBuffer(w, &h[i], sizeof h[i]);
            i = (i + 1) & 3;
        }
        waveInReset(w);
        for (int i = 0; i < 4; i++) waveInUnprepareHeader(w, &h[i], sizeof h[i]);
        waveInClose(w);
        printf("REC closed\n");
    }
    return 0;
}
static void list(void)
{
    IMMDeviceCollection *c; UINT n = 0;
    IMMDevice *dd; WCHAR *did = NULL;
    IMMDeviceEnumerator_EnumAudioEndpoints(en, eAll, DEVICE_STATE_ACTIVE, &c);
    IMMDeviceCollection_GetCount(c, &n);
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dd))) IMMDevice_GetId(dd, &did);
    printf("LIST %u endpoints, waveOut %u waveIn %u\n", n, waveOutGetNumDevs(), waveInGetNumDevs());
    for (UINT i = 0; i < n; i++) {
        IMMDevice *d; WCHAR *id; char nm[128];
        IMMDeviceCollection_Item(c, i, &d);
        IMMDevice_GetId(d, &id);
        name_of(id, nm);
        printf("LIST %u %s%s %ls\n", i, nm, did && !lstrcmpW(did, id) ? " (default)" : "", id);
        CoTaskMemFree(id);
        IMMDevice_Release(d);
    }
    IMMDeviceCollection_Release(c);
}
/* a client on the endpoint that is the default now, by its id: it must be told when that device goes */
static DWORD WINAPI bound(void *arg)
{
    IMMDevice *d0, *d; WCHAR *id; IAudioClient *ac; IAudioRenderClient *rc; WAVEFORMATEX *f; UINT32 n, pad; BYTE *p; char nm[128];
    (void)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &d0);
    IMMDevice_GetId(d0, &id);
    IMMDeviceEnumerator_GetDevice(en, id, &d);
    name_of(id, nm);
    HRESULT r = IMMDevice_Activate(d, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    IAudioClient_GetMixFormat(ac, &f);
    if (!r) r = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 2000000, 0, f, NULL);
    if (!r) r = IAudioClient_GetService(ac, &IID_IAudioRenderClient, (void **)&rc);
    if (!r) r = IAudioClient_Start(ac);
    printf("BOUND to %s: %08lx\n", nm, (unsigned long)r);
    IAudioClient_GetBufferSize(ac, &n);
    while (!r && !stop) {
        r = IAudioClient_GetCurrentPadding(ac, &pad);
        if (!r && n - pad > 480) { r = IAudioRenderClient_GetBuffer(rc, 480, &p); if (!r) r = IAudioRenderClient_ReleaseBuffer(rc, 480, AUDCLNT_BUFFERFLAGS_SILENT); }
        Sleep(10);
    }
    DWORD st = 0;
    IMMDevice_GetState(d, &st);
    printf("BOUND ended %08lx state %lu\n", (unsigned long)r, st);
    return 0;
}
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 60;
    setvbuf(stdout, NULL, _IOLBF, 1024);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en))) { printf("RESULT usbsnd FAIL enumerator\n"); return 1; }
    printf("register %08lx\n", (unsigned long)IMMDeviceEnumerator_RegisterEndpointNotificationCallback(en, &nc));
    list();
    HANDLE t[3] = { CreateThread(NULL, 0, play, NULL, 0, NULL), CreateThread(NULL, 0, rec, NULL, 0, NULL), NULL };
    printf("usbsnd ready\n");
    char line[64];
    DWORD end = GetTickCount() + (DWORD)secs * 1000;
    while ((int)(end - GetTickCount()) > 0 && fgets(line, sizeof line, stdin)) {
        if (line[0] == 'l') list();
        if (line[0] == 'b' && !t[2]) t[2] = CreateThread(NULL, 0, bound, NULL, 0, NULL);
        if (line[0] == 'q') break;
    }
    stop = 1;
    WaitForMultipleObjects(t[2] ? 3 : 2, t, TRUE, 10000);
    IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(en, &nc);
    IMMDeviceEnumerator_Release(en);
    printf("RESULT usbsnd OK\n");
    return 0;
}
