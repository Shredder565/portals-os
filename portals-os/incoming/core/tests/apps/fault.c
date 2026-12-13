/* fault.c - executes an invalid instruction; Portals must end only this
 * program (exception 6) and keep going. */
#include <stdio.h>
int main(void) {
    puts("RESULT fault about to run an invalid instruction");
    fflush(stdout);
    __asm__ volatile("ud2");
    puts("RESULT fault FAIL still running");
    return 1;
}
