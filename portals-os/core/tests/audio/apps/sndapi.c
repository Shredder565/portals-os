/* sndapi.c - winmm API checks (quiet: it plays silence): device caps,
 * format queries, CALLBACK_EVENT, waveOutReset returning every buffer,
 * WAVERR_* errors, loops, PlaySound from memory (async, then purged),
 * timeGetTime and timeSetEvent. */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("sndapi: FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static volatile LONG ticks;
static void CALLBACK tproc(UINT id, UINT msg, DWORD_PTR user, DWORD_PTR a, DWORD_PTR b)
{ (void)id; (void)msg; (void)user; (void)a; (void)b; InterlockedIncrement(&ticks); }

static unsigned char silence8[4][2205];         /* 11025 Hz mono 8-bit: 200 ms each */
static unsigned char wavmem[44 + 8000];

int main(void)
{
    CHECK(waveOutGetNumDevs() == 1, "waveOutGetNumDevs %u", waveOutGetNumDevs());
    WAVEOUTCAPSW cw;
    MMRESULT r = waveOutGetDevCapsW(WAVE_MAPPER, &cw, sizeof cw);
    CHECK(r == 0 && cw.szPname[0] && (cw.dwSupport & WAVECAPS_VOLUME) && cw.wChannels == 2, "caps %u", r);
    WAVEOUTCAPSA ca;
    r = waveOutGetDevCapsA(0, &ca, sizeof ca);
    CHECK(r == 0 && ca.szPname[0], "capsA %u", r);
    printf("sndapi: device \"%s\"\n", ca.szPname);
    CHECK(waveOutGetDevCapsA(5, &ca, sizeof ca) == MMSYSERR_BADDEVICEID, "bad device id");

    WAVEFORMATEX f48 = { 3 /* WAVE_FORMAT_IEEE_FLOAT */, 2, 48000, 48000 * 8, 8, 32, 0 };
    CHECK(waveOutOpen(NULL, WAVE_MAPPER, &f48, 0, 0, WAVE_FORMAT_QUERY) == 0, "query float");
    WAVEFORMATEX fadpcm = { 2, 1, 22050, 11025, 1024, 4, 0 };
    CHECK(waveOutOpen(NULL, WAVE_MAPPER, &fadpcm, 0, 0, WAVE_FORMAT_QUERY) == WAVERR_BADFORMAT, "query adpcm");
    WAVEFORMATEX f8 = { WAVE_FORMAT_PCM, 1, 11025, 11025, 1, 8, 0 };
    HWAVEOUT h;
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    r = waveOutOpen(&h, WAVE_MAPPER, &f8, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
    CHECK(r == 0, "open event %u", r);
    CHECK(WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0, "WOM_OPEN event");
    WAVEHDR hd[4];
    memset(hd, 0, sizeof hd);
    memset(silence8, 0x80, sizeof silence8);
    for (int i = 0; i < 4; i++) { hd[i].lpData = (char *)silence8[i]; hd[i].dwBufferLength = sizeof silence8[i]; }
    CHECK(waveOutWrite(h, &hd[0], sizeof hd[0]) == WAVERR_UNPREPARED, "unprepared write");
    for (int i = 0; i < 4; i++) waveOutPrepareHeader(h, &hd[i], sizeof hd[i]);
    for (int i = 0; i < 4; i++) waveOutWrite(h, &hd[i], sizeof hd[i]);
    CHECK(waveOutUnprepareHeader(h, &hd[3], sizeof hd[3]) == WAVERR_STILLPLAYING, "unprepare queued");
    CHECK(waveOutClose(h) == WAVERR_STILLPLAYING, "close while playing");
    DWORD t0 = GetTickCount();
    while (!(hd[0].dwFlags & WHDR_DONE) && GetTickCount() - t0 < 5000) WaitForSingleObject(ev, 100);
    CHECK(hd[0].dwFlags & WHDR_DONE, "first buffer done");
    CHECK(!(hd[3].dwFlags & WHDR_DONE), "last buffer still queued");
    r = waveOutReset(h);
    int all = 1;
    for (int i = 0; i < 4; i++) if (!(hd[i].dwFlags & WHDR_DONE) || (hd[i].dwFlags & WHDR_INQUEUE)) all = 0;
    CHECK(r == 0 && all, "reset returns every buffer");
    MMTIME mt = { TIME_BYTES };
    waveOutGetPosition(h, &mt, sizeof mt);
    CHECK(mt.u.cb == 0, "position after reset %lu", mt.u.cb);
    /* a loop: one 200 ms buffer played 3 times */
    hd[0].dwFlags |= WHDR_BEGINLOOP | WHDR_ENDLOOP;
    hd[0].dwLoops = 3;
    t0 = GetTickCount();
    waveOutWrite(h, &hd[0], sizeof hd[0]);
    while (!(hd[0].dwFlags & WHDR_DONE) && GetTickCount() - t0 < 5000) WaitForSingleObject(ev, 100);
    DWORD lms = GetTickCount() - t0;
    mt.wType = TIME_BYTES;
    waveOutGetPosition(h, &mt, sizeof mt);
    CHECK((hd[0].dwFlags & WHDR_DONE) && mt.u.cb == 3 * sizeof silence8[0] && lms >= 550, "loop x3: %lu bytes in %lu ms", mt.u.cb, lms);
    waveOutPause(h);
    waveOutRestart(h);
    for (int i = 0; i < 4; i++) CHECK(waveOutUnprepareHeader(h, &hd[i], sizeof hd[i]) == 0, "unprepare");
    CHECK(waveOutClose(h) == 0, "close");
    CHECK(WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0, "WOM_CLOSE event");
    CHECK(waveOutClose(h) == MMSYSERR_INVALHANDLE, "closed handle");
    DWORD sv = 0;
    CHECK(waveOutSetVolume((HWAVEOUT)0, 0x40004000) == 0 && waveOutGetVolume((HWAVEOUT)0, &sv) == 0 && sv == 0x40004000, "device (program) volume %08lx", sv);
    waveOutSetVolume((HWAVEOUT)0, 0xFFFFFFFF);
    char txt[128];
    CHECK(waveOutGetErrorTextA(WAVERR_BADFORMAT, txt, sizeof txt) == 0 && strstr(txt, "format"), "error text");

    /* PlaySound from memory: 0.5 s of silence, async, then stopped */
    DWORD n = 8000;
    memcpy(wavmem, "RIFF", 4); *(DWORD *)(wavmem + 4) = 36 + n; memcpy(wavmem + 8, "WAVEfmt ", 8);
    *(DWORD *)(wavmem + 16) = 16;
    WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 1, 16000, 16000, 1, 8, 0 };
    memcpy(wavmem + 20, &wf, 16); memcpy(wavmem + 36, "data", 4); *(DWORD *)(wavmem + 40) = n;
    memset(wavmem + 44, 0x80, n);
    t0 = GetTickCount();
    CHECK(PlaySoundA((LPCSTR)wavmem, NULL, SND_MEMORY | SND_ASYNC), "PlaySound memory async");
    CHECK(GetTickCount() - t0 < 300, "async returns at once");
    CHECK(!PlaySoundA((LPCSTR)wavmem, NULL, SND_MEMORY | SND_ASYNC | SND_NOSTOP), "SND_NOSTOP while playing");
    Sleep(100);
    CHECK(PlaySoundA(NULL, NULL, 0), "PlaySound(NULL) stops");
    t0 = GetTickCount();
    CHECK(PlaySoundA((LPCSTR)wavmem, NULL, SND_MEMORY | SND_SYNC), "PlaySound memory sync");
    DWORD sms = GetTickCount() - t0;
    CHECK(sms >= 450 && sms < 3000, "sync took %lu ms", sms);
    CHECK(!PlaySoundA("C:\\NOPE.WAV", NULL, SND_FILENAME | SND_NODEFAULT), "missing file");

    /* multimedia timer */
    DWORD a = timeGetTime();
    Sleep(50);
    CHECK(timeGetTime() - a >= 45, "timeGetTime");
    CHECK(timeBeginPeriod(1) == 0, "timeBeginPeriod");
    UINT id = timeSetEvent(10, 1, tproc, 0, TIME_PERIODIC);
    Sleep(300);
    timeKillEvent(id);
    LONG t = ticks;
    CHECK(id && t >= 10 && t <= 40, "timeSetEvent ticks %ld", t);
    timeEndPeriod(1);
    CHECK(midiOutGetNumDevs() == 0, "no MIDI");
    printf("RESULT sndapi %s checks=%d failed=%d\n", fails ? "FAIL" : "OK", checks, fails);
    return fails != 0;
}
