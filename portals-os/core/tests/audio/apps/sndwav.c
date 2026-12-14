/* sndwav.c FILE - PlaySound(FILE, SND_FILENAME | SND_SYNC); also sndPlaySound
 * of a missing file with SND_NODEFAULT (must fail quietly). */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: sndwav FILE\n"); return 2; }
    BOOL miss = sndPlaySoundA("C:\\NO\\SUCH.WAV", SND_SYNC | SND_NODEFAULT);
    DWORD t0 = GetTickCount();
    BOOL ok = PlaySoundA(argv[1], NULL, SND_FILENAME | SND_SYNC);
    DWORD ms = GetTickCount() - t0;
    printf("RESULT sndwav %s ms=%lu missing=%d\n", ok && !miss && ms >= 2900 ? "OK" : "FAIL", ms, miss);
    return ok ? 0 : 1;
}
