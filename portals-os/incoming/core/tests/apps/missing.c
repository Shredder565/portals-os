/* missing.c - calls a Windows API Portals does not implement (Beep);
 * Portals must name it and stop only this program. */
#include <stdio.h>
#include <windows.h>
int main(void) {
    puts("RESULT missing calling Beep");
    fflush(stdout);
    Beep(440, 100);
    puts("RESULT missing FAIL still running");
    return 1;
}
