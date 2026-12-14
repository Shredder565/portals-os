/* sndrec.c - waveIn: records 1 s (16 kHz mono 16-bit, resampled by the
 * mixer from the device rate) into 4 buffers with CALLBACK_EVENT, then
 * waveInStop / waveInReset / waveInClose. */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#define RATE 16000
#define NB 4
static short buf[NB][RATE / 4];
int main(void)
{
    UINT n = waveInGetNumDevs();
    if (!n) { printf("RESULT sndrec NODEV\n"); return 0; }
    WAVEINCAPSA caps;
    if (waveInGetDevCapsA(0, &caps, sizeof caps)) { printf("RESULT sndrec FAIL caps\n"); return 1; }
    printf("sndrec: recording from \"%s\"\n", caps.szPname);
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 1, RATE, RATE * 2, 2, 16, 0 };
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HWAVEIN h;
    MMRESULT r = waveInOpen(&h, WAVE_MAPPER, &wf, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
    if (r) { printf("RESULT sndrec FAIL open %u\n", r); return 1; }
    WaitForSingleObject(ev, 1000);                       /* WIM_OPEN */
    WAVEHDR hd[NB] = { 0 };
    for (int i = 0; i < NB; i++) {
        memset(buf[i], 0x55, sizeof buf[i]);
        hd[i].lpData = (char *)buf[i]; hd[i].dwBufferLength = sizeof buf[i];
        waveInPrepareHeader(h, &hd[i], sizeof hd[i]);
        waveInAddBuffer(h, &hd[i], sizeof hd[i]);
    }
    DWORD t0 = GetTickCount();
    waveInStart(h);
    int done = 0;
    while (done < NB && GetTickCount() - t0 < 15000) {
        WaitForSingleObject(ev, 500);
        done = 0;
        for (int i = 0; i < NB; i++) if (hd[i].dwFlags & WHDR_DONE) done++;
    }
    DWORD ms = GetTickCount() - t0;
    MMTIME mt = { TIME_BYTES };
    waveInGetPosition(h, &mt, sizeof mt);
    waveInStop(h);
    waveInReset(h);
    DWORD bytes = 0;
    int changed = 0;
    for (int i = 0; i < NB; i++) {
        bytes += hd[i].dwBytesRecorded;
        for (int k = 0; k < RATE / 4; k++) if ((unsigned short)buf[i][k] != 0x5555) { changed++; break; }
        waveInUnprepareHeader(h, &hd[i], sizeof hd[i]);
    }
    r = waveInClose(h);
    int ok = done == NB && bytes == sizeof buf && changed == NB && !r && ms >= 800;
    printf("RESULT sndrec %s buffers=%d bytes=%lu ms=%lu pos=%lu written=%d\n", ok ? "OK" : "FAIL", done, bytes, ms, mt.u.cb, changed);
    return !ok;
}
