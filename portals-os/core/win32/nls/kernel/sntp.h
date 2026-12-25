/* sntp.h - an SNTP client's packets (RFC 4330 / RFC 5905, client mode), without any I/O: kernel/time_sys.c sends them, and
 * tests/nls builds this file on the host and fuzzes it. A reply is believed only if it carries our random number back. */
#ifndef PORTALS_SNTP_H
#define PORTALS_SNTP_H
#define SNTP_LEN 48
enum { SNTP_OK, SNTP_SHORT, SNTP_NOT_A_REPLY, SNTP_NOT_OURS, SNTP_UNSYNCHRONISED, SNTP_GO_AWAY, SNTP_NONSENSE };
/* the question. The time stamp in it is a random number: it tells nobody our clock, and nobody who cannot read our
 * packets can answer for the server */
static inline void sntp_ask(u8 p[SNTP_LEN], u64 nonce)
{
    memset(p, 0, SNTP_LEN);
    p[0] = 0 << 6 | 4 << 3 | 3;                                      /* version 4, client */
    for (int i = 0; i < 8; i++) p[40 + i] = (u8)(nonce >> (56 - 8 * i));
}
static inline u64 sntp_u64(const u8 *p) { u64 v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }
/* NTP time stamp -> FILETIME units. The seconds count from 1900 and wrap in 2036: below 2^31 they belong to the next era */
static inline s64 sntp_time(u64 v)
{
    u64 s = v >> 32, f = v & 0xFFFFFFFF;
    if (s < 0x80000000u) s += 1ull << 32;
    return (s64)((s + 9435484800ull) * 10000000ull + ((f * 10000000ull) >> 32));
}
/* the reply to `nonce`, sent at t1 and received at t4 (our clock, FILETIME units): *offset = what our clock lacks,
 * *delay = the time on the way. */
static inline int sntp_reply(const u8 *p, u32 len, u64 nonce, s64 t1, s64 t4, s64 *offset, s64 *delay)
{
    if (len < SNTP_LEN) return SNTP_SHORT;
    int li = p[0] >> 6, vn = (p[0] >> 3) & 7, mode = p[0] & 7;
    if (mode != 4 || vn < 3 || vn > 4) return SNTP_NOT_A_REPLY;
    if (!nonce || sntp_u64(p + 24) != nonce) return SNTP_NOT_OURS;
    if (p[1] == 0) return SNTP_GO_AWAY;                              /* "kiss of death": the server does not want us */
    if (li == 3 || p[1] > 15) return SNTP_UNSYNCHRONISED;
    u64 rx = sntp_u64(p + 32), tx = sntp_u64(p + 40), ref = sntp_u64(p + 16);
    u32 rootdelay = (u32)(sntp_u64(p + 4) >> 32), rootdisp = (u32)(sntp_u64(p + 8) >> 32);
    if (!rx || !tx || !ref || (rootdelay >> 16) > 15 || (rootdisp >> 16) > 15) return SNTP_NONSENSE;
    s64 t2 = sntp_time(rx), t3 = sntp_time(tx);
    if (t3 < t2 || t4 < t1 || t3 - t2 > 10000000 || t4 - t1 > 50000000) return SNTP_NONSENSE;      /* a second in the server, 5 on the way */
    s64 d = (t4 - t1) - (t3 - t2);
    *delay = d < 0 ? 0 : d;
    *offset = ((t2 - t1) + (t3 - t4)) / 2;
    return SNTP_OK;
}
#endif
