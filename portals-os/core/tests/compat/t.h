/* t.h - the small harness of tests/compat: CHECK counts, DONE prints the RESULT line test.sh looks for. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static int n_ok, n_bad;
#define CHECK(c) do { if (c) n_ok++; else { n_bad++; printf("  %s:%d: %s (error %lu)\n", __FILE__, __LINE__, #c, GetLastError()); } } while (0)
#define DONE(name) do { printf("RESULT %s %s %d checks\n", name, n_bad ? "FAIL" : "OK", n_ok + n_bad); fflush(stdout); return n_bad ? 1 : 0; } while (0)
