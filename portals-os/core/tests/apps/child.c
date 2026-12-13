/* child.c - started by process.exe: checks its command line and an
 * environment variable the parent set, then returns 7. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    const char *v = getenv("PORTALS_TEST");
    int ok = argc == 3 && !strcmp(argv[1], "alpha") && !strcmp(argv[2], "beta gamma") && v && !strcmp(v, "inherited");
    printf("RESULT child %s argc=%d env=%s\n", ok ? "OK" : "FAIL", argc, v ? v : "(none)");
    return ok ? 7 : 1;
}
