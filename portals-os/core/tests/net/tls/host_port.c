/* host_port.c - port.h for host builds of core/net/tls: random bytes from /dev/urandom. */
#include "../../../net/tls/port.h"

s64 tls_host_time_override;

void tls_random(void *buf, size_t n)
{
    static FILE *f;
    if (!f) f = fopen("/dev/urandom", "rb");
    if (!f || fread(buf, 1, n, f) != n) { fprintf(stderr, "no /dev/urandom\n"); abort(); }
}
