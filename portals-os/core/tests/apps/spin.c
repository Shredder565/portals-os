/* spin.c - a CPU-bound program for scheduler tests: it computes without
 * ever waiting and prints a line about every 200 ms. "spin N" stops after
 * N seconds (default: runs until it is killed or Ctrl+C). */
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 0;
    DWORD start = GetTickCount(), next = start + 200;
    unsigned long long work = 0, n = 0;
    for (;;) {
        for (int i = 0; i < 100000; i++) work = work * 6364136223846793005ull + 1442695040888963407ull;
        DWORD now = GetTickCount();
        if ((int)(now - next) >= 0) {
            printf("spin alive %llu\n", ++n);
            fflush(stdout);
            next += 200;
            if (secs && now - start >= (DWORD)secs * 1000) break;
        }
    }
    printf("RESULT spin done %llu\n", work & 1);
    return 0;
}
