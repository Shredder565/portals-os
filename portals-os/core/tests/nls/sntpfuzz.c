/* sntpfuzz.c - win32/nls/kernel/sntp.h on the host under ASan and UBSan: good and bad replies, then random ones. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8; typedef uint32_t u32; typedef uint64_t u64; typedef int64_t s64;
#include "../../win32/nls/kernel/sntp.h"
static int bad;
#define CHECK(x) do { if (!(x)) { bad++; printf("FAILED line %d: %s\n", __LINE__, #x); } } while (0)
static void put(u8 *p, u64 v) { for (int i = 0; i < 8; i++) p[i] = (u8)(v >> (56 - 8 * i)); }
static u64 stamp(s64 ft) { u64 s = (u64)ft / 10000000 - 9435484800ull; return s << 32 | (u64)((u64)ft % 10000000) * 4294967296ull / 10000000; }
static void good(u8 *p, u64 nonce, s64 t2, s64 t3) { memset(p, 0, 48); p[0] = 4 << 3 | 4; p[1] = 2; put(p + 16, stamp(t2 - 600000000)); put(p + 24, nonce); put(p + 32, stamp(t2)); put(p + 40, stamp(t3)); }
int main(void)
{
    u8 p[48];
    s64 off, delay, t1 = 134000000000000000ll;                       /* in 2025 */
    good(p, 77, t1 + 50000000 + 100000, t1 + 50000000 + 200000);     /* we are 5 s slow, 10 ms each way */
    CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_OK && llabs(off - 50000000) < 20 && llabs(delay - 200000) < 20);
    CHECK(sntp_reply(p, 47, 77, t1, t1, &off, &delay) == SNTP_SHORT && sntp_reply(p, 48, 78, t1, t1 + 300000, &off, &delay) == SNTP_NOT_OURS && sntp_reply(p, 48, 0, t1, t1, &off, &delay) == SNTP_NOT_OURS);
    p[1] = 0; CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_GO_AWAY);
    p[1] = 16; CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_UNSYNCHRONISED);
    p[1] = 2; p[0] |= 0xC0; CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_UNSYNCHRONISED);
    p[0] = 4 << 3 | 3; CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_NOT_A_REPLY);
    good(p, 77, t1, t1 - 10000000); CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_NONSENSE);
    good(p, 77, t1, t1); put(p + 40, 0); CHECK(sntp_reply(p, 48, 77, t1, t1 + 300000, &off, &delay) == SNTP_NONSENSE);
    good(p, 77, t1, t1); CHECK(sntp_reply(p, 48, 77, t1, t1 + 60000000, &off, &delay) == SNTP_NONSENSE);
    CHECK(sntp_time(0x83AA7E8000000000ull) == 116444736000000000ll);                    /* 1970 */
    CHECK(sntp_time(0) == sntp_time(0xFFFFFFFF00000000ull) + 10000000);                 /* the era after February 2036 */
    u8 q[48]; sntp_ask(q, 0x0102030405060708ull); CHECK(q[0] == 0x23 && q[40] == 1 && q[47] == 8);
    unsigned long seen[7] = { 0 };
    srand(1);
    for (long n = 0; n < 3000000; n++) {
        u32 len = (u32)(rand() % 60);
        u8 *b = malloc(len ? len : 1);                               /* exactly as long as it is: reading on is found */
        good(p, 99, t1 + (s64)(rand() % 1000) * 1000, t1 + 1000000);
        for (u32 i = 0; i < len; i++) b[i] = i < 48 && rand() % 4 ? p[i] : (u8)rand();
        if (n % 3 == 0 && len >= 48) { memcpy(b, p, 48); b[rand() % 48] ^= (u8)(1 << rand() % 8); }
        int r = sntp_reply(b, len, 99, t1 + rand(), t1 + rand(), &off, &delay);
        if (r < 0 || r > 6) return 1;
        seen[r]++;
        free(b);
    }
    for (int i = 0; i < 7; i++) if (!seen[i]) { bad++; printf("outcome %d never seen\n", i); }
    printf("%s sntp replies: 12 cases, 3000000 random packets (%lu accepted)\n", bad ? "FAIL" : "PASS", seen[0]);
    return bad != 0;
}
