/* ucrtapp.exe - a program for the Universal CRT (ucrtbase.dll through the
 * api-ms-win-crt-*.dll API sets), as x86_64-w64-mingw32ucrt-gcc and MSVC
 * build them: start-up (_configure_narrow_argv, _initialize_narrow_environment,
 * __p___argc/__p___argv, _set_app_type, _crt_atexit ...), printf/scanf through
 * __stdio_common_vfprintf / vsprintf / vsscanf, strtod, qsort, the heap. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static void bye(void) { printf("ucrtapp: atexit handler ran\n"); }

int main(int argc, char **argv)
{
    int fails = 0;
    char buf[96];
    snprintf(buf, sizeof buf, "%d|%s|%.3f|%e|%5.1f|%x|%lld", 42, "str", 3.14159, 12345.678, -2.26, 255, -9000000000LL);
    if (strcmp(buf, "42|str|3.142|1.234568e+04| -2.3|ff|-9000000000")) { printf("snprintf: [%s]\n", buf); fails++; }
    int n = snprintf(NULL, 0, "%s-%d", "abc", 12345);
    if (n != 9) { printf("snprintf count %d\n", n); fails++; }

    int a = 0; unsigned u = 0; char w[16] = ""; double d = 0; char c = 0;
    int k = sscanf("17 word 2.5 0x1F z", "%d %15s %lf %x %c", &a, w, &d, &u, &c);
    if (k != 5 || a != 17 || strcmp(w, "word") || d != 2.5 || u != 31 || c != 'z') { printf("sscanf %d: %d %s %f %u %c\n", k, a, w, d, u, c); fails++; }

    char *end;
    double x = strtod("12.5e2xyz", &end);
    if (x != 1250.0 || strcmp(end, "xyz")) fails++;
    if (strtod("0x1.8p1", NULL) != 3.0 || !isinf(strtod("inf", NULL)) || strtod("1e-3", NULL) != 0.001) fails++;
    if (strtod("0.1", NULL) != 0.1 || strtod("2.2250738585072014e-308", NULL) != 2.2250738585072014e-308) { printf("strtod precision\n"); fails++; }
    if (strtol("-0x1f", NULL, 0) != -31 || strtoul("777", NULL, 8) != 511 || strtoll("9223372036854775807", NULL, 10) != 9223372036854775807LL) fails++;

    int v[] = { 5, 3, 9, 1, 7, 2, 8, 6, 4, 0 };
    qsort(v, 10, sizeof v[0], cmp);
    for (int i = 0; i < 10; i++) if (v[i] != i) { fails++; break; }

    char *p = malloc(100), *q;
    strcpy(p, "heap");
    q = realloc(p, 100000);
    int *z = calloc(50, sizeof(int));
    if (!q || strcmp(q, "heap") || !z || z[49]) fails++;
    free(q); free(z);

    if (argc != 3 || strcmp(argv[1], "alpha") || strcmp(argv[2], "two words")) { printf("argc %d\n", argc); fails++; }
    if (!getenv("PATH")) fails++;
    atexit(bye);
    printf("RESULT ucrtapp %s argc=%d %s\n", fails ? "FAIL" : "OK", argc, buf);
    return fails;
}
