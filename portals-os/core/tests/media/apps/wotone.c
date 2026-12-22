/* wotone.c FREQ MS - a sine through winmm waveOut (22.05 kHz mono 16-bit,
 * amplitude 12000), MS milliseconds, in 100 ms buffers. */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

int main(int argc, char **argv)
{
    int freq = argc > 1 ? atoi(argv[1]) : 1000, ms = argc > 2 ? atoi(argv[2]) : 3000, nb = ms / 100;
    static short buf[100][2205];
    static WAVEHDR h[100];
    if (nb > 100) nb = 100;
    double ph = 0, st = 2 * 3.14159265358979 * freq / 22050;
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0 };
    HWAVEOUT wo;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (waveOutOpen(&wo, WAVE_MAPPER, &wf, (DWORD_PTR)ev, 0, CALLBACK_EVENT)) { printf("RESULT wotone FAIL open\n"); return 1; }
    for (int b = 0; b < nb; b++) {
        for (int i = 0; i < 2205; i++, ph += st) buf[b][i] = (short)(12000 * sin(ph));
        h[b].lpData = (char *)buf[b]; h[b].dwBufferLength = sizeof buf[b];
        waveOutPrepareHeader(wo, &h[b], sizeof h[b]);
        waveOutWrite(wo, &h[b], sizeof h[b]);
    }
    DWORD t0 = GetTickCount();
    while (!(h[nb - 1].dwFlags & WHDR_DONE) && GetTickCount() - t0 < (DWORD)ms + 5000) WaitForSingleObject(ev, 100);
    int ok = (h[nb - 1].dwFlags & WHDR_DONE) != 0;
    waveOutReset(wo);
    for (int b = 0; b < nb; b++) waveOutUnprepareHeader(wo, &h[b], sizeof h[b]);
    waveOutClose(wo);
    printf("RESULT wotone %s freq=%d\n", ok ? "OK" : "FAIL", freq);
    return 0;
}
