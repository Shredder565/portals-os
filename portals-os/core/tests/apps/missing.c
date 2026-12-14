/* missing.c - calls a Windows API Portals does not implement (SetVolumeLabelA;
 * it used to be Beep, which now plays through the mixer); Portals must name it
 * and stop only this program. */
#include <stdio.h>
#include <windows.h>
int main(void) {
    puts("RESULT missing calling SetVolumeLabelA");
    fflush(stdout);
    SetVolumeLabelA("C:\\", "PORTALS");
    puts("RESULT missing FAIL still running");
    return 1;
}
