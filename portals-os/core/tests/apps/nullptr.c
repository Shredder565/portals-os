/* nullptr.c - writes through a NULL pointer. Page 0 is not mapped, so this
 * must end the program with a page fault (access violation). */
#include <stdio.h>
int main(void) {
    puts("RESULT nullptr about to write to address 0");
    fflush(stdout);
    *(volatile int *)0 = 42;
    puts("RESULT nullptr FAIL still running");
    return 1;
}
