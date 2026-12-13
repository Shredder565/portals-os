/* crtfmt.c - uses msvcrt's own printf family (not mingw's built-in one),
 * so it exercises the Portals printf engine directly. */
#define __USE_MINGW_ANSI_STDIO 0
#include <stdio.h>
#include <string.h>
int main(void) {
    char b[256];
    sprintf(b, "%d|%u|%x|%X|%s|%c|%ld|%lld|%5.2f|%-5d|%05d|%+d|%e|%g|%g|%.3s|%%",
            -42, 4000000000u, 0xbeef, 0xbeef, "str", 'z', -7L, -1234567890123LL,
            3.14159, 7, 42, 5, 12345.678, 0.0001, 1e20, "abcdef");
    printf("%s\n", b);
    printf("ptr=%p size=%Iu\n", (void *)b, sizeof b);
    const char *want = "-42|4000000000|beef|BEEF|str|z|-7|-1234567890123| 3.14|7    |00042|+5|1.234568e+004|0.0001|1e+020|abc|%";
    printf("RESULT crtfmt %s\n", strcmp(b, want) == 0 ? "OK" : "FAIL");
    return 0;
}
