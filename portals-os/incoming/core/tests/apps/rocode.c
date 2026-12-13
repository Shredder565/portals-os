/* rocode.c - tries to overwrite its own code. Code pages are read-only, so
 * this must end the program with a page fault. */
#include <stdio.h>
#include <string.h>
static int victim(void) { return 1; }
int main(void) {
    puts("RESULT rocode about to write into its own code");
    fflush(stdout);
    memset((void *)victim, 0xC3, 1);
    printf("RESULT rocode FAIL code was writable (%d)\n", victim());
    return 1;
}
