/* dsplay.c FREQ MS - DirectSound: a looping 1 s secondary buffer (22.05 kHz
 * mono 16-bit) holding a FREQ Hz sine (amplitude 16000) played at
 * SetVolume(-602) (half amplitude: about 8000) for MS milliseconds.
 * Also: enumeration, the primary buffer (SetFormat with DSSCL_PRIORITY),
 * Lock across the end of the buffer, position notifications (offsets 0 and
 * half, DSBPN_OFFSETSTOP), GetCurrentPosition, GetStatus, a buffer played
 * once ending by itself, SetFrequency, DuplicateSoundBuffer, a 3D buffer. */
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <dsound.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

static int fails, ndev;
#define CHECK(c, ...) do { if (!(c)) { printf("dsplay: FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
static BOOL CALLBACK en(LPGUID g, LPCSTR desc, LPCSTR mod, LPVOID ctx) { (void)g; (void)mod; (void)ctx; printf("dsplay: device \"%s\"\n", desc); ndev++; return TRUE; }

int main(int argc, char **argv)
{
    int freq = argc > 1 ? atoi(argv[1]) : 660, ms = argc > 2 ? atoi(argv[2]) : 3000;
    DirectSoundEnumerateA(en, NULL);
    CHECK(ndev == 2, "%d devices enumerated", ndev);
    IDirectSound8 *ds = NULL;
    HRESULT hr = DirectSoundCreate8(NULL, &ds, NULL);
    if (FAILED(hr)) { printf("RESULT dsplay FAIL DirectSoundCreate8 0x%08lx\n", hr); return 1; }
    CHECK(IDirectSound8_SetCooperativeLevel(ds, GetDesktopWindow(), DSSCL_PRIORITY) == DS_OK, "SetCooperativeLevel");
    DSCAPS caps = { sizeof caps };
    CHECK(IDirectSound8_GetCaps(ds, &caps) == DS_OK && caps.dwMaxSecondarySampleRate >= 48000, "GetCaps");
    DSBUFFERDESC pd = { sizeof pd, DSBCAPS_PRIMARYBUFFER | DSBCAPS_CTRLVOLUME };
    IDirectSoundBuffer *prim = NULL;
    CHECK(IDirectSound8_CreateSoundBuffer(ds, &pd, &prim, NULL) == DS_OK, "primary buffer");
    WAVEFORMATEX pf = { WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0 }, got;
    if (prim) {
        CHECK(IDirectSoundBuffer_SetFormat(prim, &pf) == DS_OK, "primary SetFormat");
        CHECK(IDirectSoundBuffer_GetFormat(prim, &got, sizeof got, NULL) == DS_OK && got.nSamplesPerSec == 44100, "primary GetFormat");
    }

    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0 };
    DSBUFFERDESC bd = { sizeof bd, DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY | DSBCAPS_CTRLPOSITIONNOTIFY |
                        DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_GLOBALFOCUS, 44100, 0, &wf };
    IDirectSoundBuffer *b1 = NULL;
    IDirectSoundBuffer8 *b = NULL;
    hr = IDirectSound8_CreateSoundBuffer(ds, &bd, &b1, NULL);
    if (FAILED(hr)) { printf("RESULT dsplay FAIL CreateSoundBuffer 0x%08lx\n", hr); return 1; }
    CHECK(IDirectSoundBuffer_QueryInterface(b1, &IID_IDirectSoundBuffer8, (void **)&b) == S_OK, "IDirectSoundBuffer8");
    void *p1, *p2; DWORD n1, n2;
    CHECK(IDirectSoundBuffer8_Lock(b, 0, 0, &p1, &n1, &p2, &n2, DSBLOCK_ENTIREBUFFER) == DS_OK && n1 == 44100 && !p2, "Lock entire buffer");
    double ph = 0, st = 2 * 3.14159265358979 * freq / 22050;
    for (DWORD i = 0; i < n1 / 2; i++, ph += st) ((short *)p1)[i] = (short)(16000 * sin(ph));
    IDirectSoundBuffer8_Unlock(b, p1, n1, p2, n2);
    CHECK(IDirectSoundBuffer8_Lock(b, 40000, 8000, &p1, &n1, &p2, &n2, 0) == DS_OK && n1 == 4100 && n2 == 3900, "Lock across the end (%lu %lu)", n1, n2);
    IDirectSoundBuffer8_Unlock(b, p1, n1, p2, n2);
    IDirectSoundNotify *nt = NULL;
    HANDLE ev[3] = { CreateEventW(NULL, FALSE, FALSE, NULL), CreateEventW(NULL, FALSE, FALSE, NULL), CreateEventW(NULL, FALSE, FALSE, NULL) };
    DSBPOSITIONNOTIFY pn[3] = { { 0, ev[0] }, { 22050, ev[1] }, { DSBPN_OFFSETSTOP, ev[2] } };
    CHECK(IDirectSoundBuffer8_QueryInterface(b, &IID_IDirectSoundNotify, (void **)&nt) == S_OK &&
          IDirectSoundNotify_SetNotificationPositions(nt, 3, pn) == DS_OK, "notifications");
    CHECK(IDirectSoundBuffer8_SetVolume(b, -602) == DS_OK, "SetVolume");
    LONG vol = 0;
    CHECK(IDirectSoundBuffer8_GetVolume(b, &vol) == DS_OK && vol == -602, "GetVolume %ld", vol);
    CHECK(IDirectSoundBuffer8_SetPan(b, 0) == DS_OK, "SetPan");
    DWORD status = 0, play0 = 0, write0 = 0, play1 = 0, write1 = 0;
    CHECK(IDirectSoundBuffer8_Play(b, 0, 0, DSBPLAY_LOOPING) == DS_OK, "Play");
    IDirectSoundBuffer8_GetStatus(b, &status);
    CHECK(status == (DSBSTATUS_PLAYING | DSBSTATUS_LOOPING), "status 0x%lx", status);
    Sleep(100);
    IDirectSoundBuffer8_GetCurrentPosition(b, &play0, &write0);
    DWORD t0 = GetTickCount();
    int nn[2] = { 0, 0 };
    while (GetTickCount() - t0 < (DWORD)ms - 100) {
        DWORD r = WaitForMultipleObjects(2, ev, FALSE, 50);
        if (r < 2) nn[r]++;
        if (GetTickCount() - t0 > 400 && !play1) IDirectSoundBuffer8_GetCurrentPosition(b, &play1, &write1);
    }
    CHECK(play1 != play0 && write1 != play1, "cursors move (play %lu -> %lu, write %lu)", play0, play1, write1);
    CHECK(((write1 + 44100 - play1) % 44100) < 22050, "write cursor ahead of play cursor by %lu bytes", (write1 + 44100 - play1) % 44100);
    IDirectSoundBuffer8_Stop(b);
    IDirectSoundBuffer8_GetStatus(b, &status);
    CHECK(status == 0, "status after Stop 0x%lx", status);
    CHECK(WaitForSingleObject(ev[2], 0) == WAIT_OBJECT_0, "DSBPN_OFFSETSTOP");
    int exp = ms / 500;
    CHECK(nn[0] + nn[1] >= exp - 2 && nn[0] + nn[1] <= exp + 2 && nn[0] >= 1 && nn[1] >= 1, "notifications %d + %d", nn[0], nn[1]);

    /* a buffer played once (0.2 s of silence) ends by itself; SetFrequency; DuplicateSoundBuffer */
    DSBUFFERDESC od = { sizeof od, DSBCAPS_CTRLFREQUENCY | DSBCAPS_STATIC, 8820, 0, &wf };
    IDirectSoundBuffer *once = NULL, *dup = NULL;
    CHECK(IDirectSound8_CreateSoundBuffer(ds, &od, &once, NULL) == DS_OK, "second buffer");
    DWORD fq = 0;
    CHECK(IDirectSoundBuffer_SetFrequency(once, 44100) == DS_OK && IDirectSoundBuffer_GetFrequency(once, &fq) == DS_OK && fq == 44100, "SetFrequency");
    CHECK(IDirectSoundBuffer_SetVolume(once, 0) == DSERR_CONTROLUNAVAIL, "SetVolume without DSBCAPS_CTRLVOLUME");
    IDirectSoundBuffer_Play(once, 0, 0, 0);
    t0 = GetTickCount();
    do { Sleep(20); IDirectSoundBuffer_GetStatus(once, &status); } while (status && GetTickCount() - t0 < 3000);
    DWORD took = GetTickCount() - t0;
    CHECK(!status && took >= 50 && took < 1500, "buffer played once: status 0x%lx after %lu ms (0.1 s at 44.1 kHz)", status, took);
    CHECK(IDirectSound8_DuplicateSoundBuffer(ds, once, &dup) == DS_OK && dup, "DuplicateSoundBuffer");
    if (dup) IDirectSoundBuffer_Release(dup);
    IDirectSoundBuffer_Release(once);
    WAVEFORMATEX mono = wf;
    DSBUFFERDESC d3 = { sizeof d3, DSBCAPS_CTRL3D, 4410, 0, &mono };
    IDirectSoundBuffer *b3 = NULL;
    IDirectSound3DBuffer *i3 = NULL;
    CHECK(IDirectSound8_CreateSoundBuffer(ds, &d3, &b3, NULL) == DS_OK && IDirectSoundBuffer_QueryInterface(b3, &IID_IDirectSound3DBuffer, (void **)&i3) == S_OK &&
          IDirectSound3DBuffer_SetPosition(i3, 1, 2, 3, DS3D_IMMEDIATE) == DS_OK, "3D buffer");
    D3DVECTOR v3 = { 0, 0, 0 };
    if (i3) { IDirectSound3DBuffer_GetPosition(i3, &v3); IDirectSound3DBuffer_Release(i3); }
    CHECK(v3.y == 2, "3D position");
    if (b3) IDirectSoundBuffer_Release(b3);
    IDirectSoundNotify_Release(nt);
    IDirectSoundBuffer8_Release(b);
    IDirectSoundBuffer_Release(b1);
    if (prim) IDirectSoundBuffer_Release(prim);
    IDirectSound8_Release(ds);
    if (fails) { printf("RESULT dsplay FAIL %d\n", fails); return 1; }
    printf("RESULT dsplay OK notifies=%d\n", nn[0] + nn[1]);
    return 0;
}
