/* stackovf.c - endless recursion. The guard page under the program stack
 * must turn this into a clean "stack overflow" end of the program. */
#include <stdio.h>
static int down(volatile char *prev) {
    volatile char buf[2048];
    buf[0] = prev ? prev[0] + 1 : 0;
    return down(buf) + buf[1];
}
int main(void) {
    puts("RESULT stackovf recursing forever");
    fflush(stdout);
    return down(NULL);
}
