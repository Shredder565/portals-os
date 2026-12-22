/*
 * host_glue.c - kglue.h for host unit tests: a fake clock that only moves
 * when the test says so (or when the stack waits), and a repeatable
 * "random" source.
 */
#include "../../net/net.h"

u64 host_now;                       /* the fake clock, in ms */
u32 host_random_fixed;              /* if not 0: ng_random returns this */
static u32 rng = 12345;

u64  ng_now_ms(void) { return host_now; }
void ng_wait(void) { host_now++; }  /* "sleep until the next tick" */
u64  ng_lock(void) { return 0; }
void ng_unlock(u64 f) { (void)f; }
u32  ng_random(void)
{
    if (host_random_fixed) return host_random_fixed;
    rng = rng * 1103515245u + 12345u;
    return rng >> 1;
}

u32  ng_time2000(void) { return 0x2A2B2C2D; }
int  ng_thread_start(void (*fn)(void)) { (void)fn; return -1; }   /* no thread: tests drive net_poll */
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

/* the user/kernel boundary of sock_sys.c: one process, plain memory */
u32 current_pid(void) { return 1; }
const char *ng_process_name(void) { return "test.exe"; }
int copy_from_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }
int copy_to_user(void *dst, const void *src, size_t n) { memcpy(dst, src, n); return 0; }
