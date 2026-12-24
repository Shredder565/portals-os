/*
 * sound.c - the master volume for the shell programs (the tray's volume
 * flyout, Settings > Sound): the audio endpoint's volume through MMDevAPI
 * (IAudioEndpointVolume of the default render device), mirrored in the
 * registry (HKCU\Software\Portals\Sound: Volume 0..100, Mute) so that the
 * shell can put it back after a restart.
 */
#define COBJMACROS
#include "ui.h"
#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>

#define SOUND_KEY L"Software\\Portals\\Sound"
static IAudioEndpointVolume *endpoint(void)
{
    static IAudioEndpointVolume *ev;
    static int tried;
    if (ev || tried) return ev;
    tried = 1;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    if (FAILED(CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&en)) || !en) return NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)) && dev) {
        IMMDevice_Activate(dev, &IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&ev);
        IMMDevice_Release(dev);
    }
    IMMDeviceEnumerator_Release(en);
    return ev;
}

int ui_sound_device(void) { return endpoint() != NULL; }

void ui_sound_get(int *pct, int *mute)
{
    DWORD v = 100, m = 0;
    reg_get_dw(HKEY_CURRENT_USER, SOUND_KEY, L"Volume", &v);
    reg_get_dw(HKEY_CURRENT_USER, SOUND_KEY, L"Mute", &m);
    if (v > 100) v = 100;
    *pct = (int)v; *mute = m != 0;
}

void ui_sound_set(int pct, int mute)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    reg_set_dw(HKEY_CURRENT_USER, SOUND_KEY, L"Volume", (DWORD)pct);
    reg_set_dw(HKEY_CURRENT_USER, SOUND_KEY, L"Mute", (DWORD)(mute != 0));
    IAudioEndpointVolume *ev = endpoint();
    if (ev) {
        IAudioEndpointVolume_SetMasterVolumeLevelScalar(ev, pct / 100.0f, NULL);
        IAudioEndpointVolume_SetMute(ev, mute != 0, NULL);
    }
}

/* what the audio endpoint itself says (after a change: did it take it?); 0 without a device */
int ui_sound_endpoint(int *pct, int *mute)
{
    IAudioEndpointVolume *ev = endpoint();
    float f = 0;
    BOOL m = FALSE;
    if (!ev || FAILED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(ev, &f)) || FAILED(IAudioEndpointVolume_GetMute(ev, &m))) return 0;
    *pct = (int)(f * 100 + 0.5f); *mute = m != 0;
    return 1;
}
