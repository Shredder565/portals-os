/* sndtone.c - plays a 440 Hz sine through waveOut (44.1 kHz stereo 16-bit,
 * resampled by the kernel mixer to the device rate): 2 s at full volume,
 * then waveOutSetVolume(0x80008000) and 2 s more (half amplitude). Checks
 * that the callbacks come in order (WOM_OPEN, WOM_DONE for every buffer in
 * queue order, WOM_CLOSE), the timing and waveOutGetPosition.
 * tests/audio/analyze.py checks what came out of the sound card. */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <math.h>

#define RATE 44100
#define NB   40                         /* 40 buffers of 100 ms */
#define FR   (RATE / 10)
static WAVEHDR hdr[NB];
static short buf[NB][FR * 2];
static volatile LONG ev[128], nev;
static volatile DWORD done_ms[NB];

static void CALLBACK cb(HWAVEOUT h, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2)
{
    (void)h; (void)inst; (void)p2;
    LONG i = InterlockedIncrement(&nev) - 1;
    int code = msg == WOM_OPEN ? 1000 : msg == WOM_CLOSE ? 2000 : msg == WOM_DONE ? (int)((WAVEHDR *)p1 - hdr) : 3000;
    if (msg == WOM_DONE && code >= 0 && code < NB) done_ms[code] = GetTickCount();
    if (i < 128) ev[i] = code;
}

static int wait_done(int i, DWORD ms)
{
    DWORD t0 = GetTickCount();
    while (!(hdr[i].dwFlags & WHDR_DONE)) { if (GetTickCount() - t0 > ms) return 0; Sleep(5); }
    return 1;
}

int main(void)
{
    int fail = 0;
    double ph = 0, step = 2 * 3.14159265358979 * 440 / RATE;
    for (int b = 0; b < NB; b++)
        for (int i = 0; i < FR; i++, ph += step) buf[b][2 * i] = buf[b][2 * i + 1] = (short)(16000 * sin(ph));
    UINT n = waveOutGetNumDevs();
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, RATE, RATE * 4, 4, 16, 0 };
    HWAVEOUT h;
    MMRESULT r = waveOutOpen(&h, WAVE_MAPPER, &wf, (DWORD_PTR)cb, 0, CALLBACK_FUNCTION);
    if (r) { printf("RESULT sndtone FAIL open %u (devices %u)\n", r, n); return 1; }
    for (int b = 0; b < NB; b++) {
        hdr[b].lpData = (char *)buf[b]; hdr[b].dwBufferLength = sizeof buf[b];
        waveOutPrepareHeader(h, &hdr[b], sizeof hdr[b]);
    }
    printf("sndtone: playing 440 Hz, 2 s at full volume\n"); fflush(stdout);
    DWORD t0 = GetTickCount();
    for (int b = 0; b < NB / 2; b++) waveOutWrite(h, &hdr[b], sizeof hdr[b]);
    if (!wait_done(NB / 2 - 1, 15000)) { printf("sndtone: first half not done\n"); fail = 1; }
    DWORD t1 = GetTickCount();
    MMTIME mt = { TIME_BYTES };
    waveOutGetPosition(h, &mt, sizeof mt);
    DWORD pos1 = mt.u.cb;
    waveOutSetVolume(h, 0x80008000);
    DWORD vol = 0;
    waveOutGetVolume(h, &vol);
    printf("sndtone: 2 s at half volume (%08lx)\n", vol); fflush(stdout);
    DWORD t2 = GetTickCount();
    for (int b = NB / 2; b < NB; b++) waveOutWrite(h, &hdr[b], sizeof hdr[b]);
    if (!wait_done(NB - 1, 15000)) { printf("sndtone: second half not done\n"); fail = 1; }
    DWORD t3 = GetTickCount();
    mt.wType = TIME_BYTES; waveOutGetPosition(h, &mt, sizeof mt);
    DWORD pos2 = mt.u.cb;
    mt.wType = TIME_MS; waveOutGetPosition(h, &mt, sizeof mt);
    DWORD posms = mt.u.ms;
    mt.wType = TIME_SAMPLES; waveOutGetPosition(h, &mt, sizeof mt);
    DWORD possmp = mt.u.sample;
    for (int b = 0; b < NB; b++) if (waveOutUnprepareHeader(h, &hdr[b], sizeof hdr[b])) fail = 1;
    if (waveOutClose(h)) fail = 1;
    /* callbacks: OPEN, DONE 0..39 in order, CLOSE */
    int order = nev == NB + 2 && ev[0] == 1000 && ev[NB + 1] == 2000;
    for (int i = 0; i < NB && order; i++) if (ev[i + 1] != i) order = 0;
    if (!order) { printf("sndtone: callbacks out of order (%ld):", nev); for (int i = 0; i < nev && i < 50; i++) printf(" %ld", ev[i]); printf("\n"); fail = 1; }
    DWORD total = NB * sizeof buf[0];
    if (pos2 != total || possmp != total / 4 || posms < 3990 || posms > 4010) { printf("sndtone: position %lu bytes %lu samples %lu ms (want %lu)\n", pos2, possmp, posms, total); fail = 1; }
    if (vol != 0x80008000) { printf("sndtone: volume %08lx\n", vol); fail = 1; }
    DWORD d1 = t1 - t0, d2 = t3 - t2;
    /* WOM_DONE comes when the card has played the buffer: 2 s each, plus the ring latency */
    if (d1 < 1800 || d1 > 6000 || d2 < 1800 || d2 > 6000) { printf("sndtone: timing %lu / %lu ms\n", d1, d2); fail = 1; }
    /* buffers complete about 100 ms apart */
    DWORD gap = done_ms[NB / 2 - 1] - done_ms[0];
    printf("RESULT sndtone %s order=%d first=%lums second=%lums pos=%lu/%lu spread=%lums\n", fail ? "FAIL" : "OK", order, d1, d2, pos1, pos2, gap);
    return fail;
}
