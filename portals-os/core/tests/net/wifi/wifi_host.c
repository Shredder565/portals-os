/*
 * wifi_host.c - kglue.h on the build machine for the Wi-Fi tests: a clock
 * that only moves when the test pumps it (host_pump is called once per
 * simulated millisecond, also while the TCP/IP stack "sleeps" in ng_wait, so
 * a blocking ping keeps the simulated radio running), random bytes (a fixed
 * stream when asked), and the TLS library's host hooks.
 */
#include "../../../net/wifi/ieee80211.h"

u64 host_now = 1000;
void (*host_pump)(void);
s64 tls_host_time_override;
int wifi_host_fixed_random;
static u32 rs = 0x1234567, rng = 12345;

u64  ng_now_ms(void) { return host_now; }
void ng_wait(void) { if (host_pump) host_pump(); else host_now++; }
u64  ng_lock(void) { return 0; }
void ng_unlock(u64 f) { (void)f; }
u32  ng_random(void) { rng = rng * 1103515245u + 12345u; return rng >> 1; }
u32  ng_time2000(void) { return 0x2A2B2C2D; }
int  ng_thread_start(void (*fn)(void)) { (void)fn; return -1; }
void ng_wake(void) { }
const char *ng_strchr(const char *s, int c) { return strchr(s, c); }
const char *ng_strstr(const char *h, const char *n) { return strstr(h, n); }
unsigned long long ng_strtoul(const char *s, const char **end, int base) { return strtoull(s, (char **)end, base); }
int ng_stricmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a, y = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y || !x) return x - y;
    }
}
u32 current_pid(void) { return 1; }
const char *ng_process_name(void) { return "test.exe"; }
int copy_from_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }
int copy_to_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }

void tls_random(void *buf, size_t n)
{
    u8 *p = buf;
    if (!wifi_host_fixed_random) {
        FILE *f = fopen("/dev/urandom", "rb");
        if (f && fread(p, 1, n, f) == n) { fclose(f); return; }
        if (f) fclose(f);
    }
    while (n--) { rs = rs * 1664525u + 1013904223u; *p++ = (u8)(rs >> 24); }
}
void wifi_random(u8 *out, int n) { tls_random(out, (size_t)n); }
