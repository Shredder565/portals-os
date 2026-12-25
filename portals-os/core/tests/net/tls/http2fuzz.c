/*
 * http2fuzz.c [ROUNDS] - net/http/http2.c against servers that lie: HPACK's examples of RFC 7541 (appendix C), what a server must
 * not do (each must end the stream or the connection, and nothing may be waited for), then conversations with random damage.
 * Under ASan and UBSan; the frames arrive in heap blocks of their exact size.
 */
#include "../../../net/http/http2.h"
#include <stdio.h>
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static char seen[70000];
static int note(void *x, const char *n, size_t nn, const char *v, size_t vn) { (void)x; size_t l = strlen(seen); if (l + nn + vn + 4 < sizeof seen) sprintf(seen + l, "%.*s=%.*s;", (int)nn, n, (int)vn, v); return 0; }
static size_t unhex(const char *h, u8 *o) { size_t n = 0; for (; *h; h++) { if (*h == ' ') continue; unsigned v; sscanf(h, "%2x", &v); o[n++] = (u8)v; h++; } return n; }
static void hp(hpack_table *t, const char *hex, const char *want, size_t size, int entries)
{
    u8 b[600], *p = malloc(600);
    size_t n = unhex(hex, b);
    p = realloc(p, n ? n : 1); memcpy(p, b, n);
    seen[0] = 0;
    int r = hpack_decode(t, p, n, note, NULL);
    CHECK(want ? !r && !strcmp(seen, want) && t->size == size && t->n == entries : r != 0, "hpack %s: %d %s (table %zu, %d)", hex, r, seen, t->size, t->n);
    free(p);
}
/* ---- a server from a script ---- */
static u8 *script; static size_t sn, sat;
static u8 sent[1 << 18]; static size_t sent_n;
static int t_send(void *c, const void *p, size_t n) { (void)c; if (sent_n + n <= sizeof sent) { memcpy(sent + sent_n, p, n); sent_n += n; } return 0; }
static int t_recv(void *c, u8 *p, size_t n) { (void)c; size_t k = sn - sat; if (!k) return 0; if (k > n) k = n; if (k > 1 && rand() % 4 == 0) k = 1 + (size_t)rand() % k; memcpy(p, script + sat, k); sat += k; return (int)k; }
static int t_pending(void *c) { (void)c; return sat < sn; }
static u8 out[1 << 21]; static size_t on;
static void fr(int type, int flags, u32 id, const void *p, size_t n) { u8 *b = out + on; b[0] = (u8)(n >> 16); b[1] = (u8)(n >> 8); b[2] = (u8)n; b[3] = (u8)type; b[4] = (u8)flags; st32be(b + 5, id); if (n) memcpy(b + 9, p, n); on += 9 + n; }
static void fr32(int type, u32 id, u32 v) { u8 b[4]; st32be(b, v); fr(type, 0, id, b, 4); }
static void begin(void) { on = 0; fr(4, 0, 0, NULL, 0); }
/* one request against what is in out[] -> the error of the first step that has one; *body: bytes read */
static int talk(int post, size_t *body)
{
    h2_io io = { NULL, t_send, t_recv, t_pending };
    script = malloc(on ? on : 1); memcpy(script, out, on); sn = on; sat = 0; sent_n = 0;
    h2conn *h = h2_open(&io);
    h2stream *s = NULL;
    char *raw = NULL;
    static u8 b[40000];
    int r = h2_request(h, post ? "POST" : "GET", "https", "a.example", "/x", "Accept: */*\r\n", post, &s);
    *body = 0;
    if (!r && post) r = h2_body(s, b, 30000, 1);
    if (!r) r = h2_head(s, &raw);
    if (!r) while ((r = h2_read(s, b, 1 + rand() % (int)sizeof b)) > 0) *body += (size_t)r;
    tls_free(raw);
    if (s) h2_end(s);
    h2_usable(h);
    h2_free(h);
    free(script);
    return r;
}
static int goaway_code(void) { int c = -1; for (size_t i = 24; i + 9 <= sent_n; ) { size_t n = (size_t)sent[i] << 16 | (size_t)sent[i + 1] << 8 | sent[i + 2]; if (sent[i + 3] == 7 && n >= 8 && c <= 0) c = (int)ld32be(sent + i + 13); i += 9 + n; } return c; }
static const u8 ok200[] = { 0x88 }, len5[] = { 0x88, 0x0F, 0x0D, 0x01, '5' };        /* :status 200; content-length: 5 */
#define BAD(code, what) do { size_t n_; int r_ = talk(0, &n_); CHECK(r_ < 0 && goaway_code() == (code), "%s: %d, GOAWAY %d", what, r_, goaway_code()); } while (0)
#define STREAM_BAD(what) do { size_t n_; int r_ = talk(0, &n_); CHECK(r_ < 0 && goaway_code() <= 0, "%s: %d, GOAWAY %d", what, r_, goaway_code()); } while (0)
int main(int argc, char **argv)
{
    long rounds = argc > 1 ? atol(argv[1]) : 200000;
    hpack_table t;
    hpack_init(&t);                                  /* C.3, C.4: requests; C.6: responses with Huffman and a table of 256 */
    hp(&t, "8286 8441 0f77 7777 2e65 7861 6d70 6c65 2e63 6f6d", ":method=GET;:scheme=http;:path=/;:authority=www.example.com;", 57, 1);
    hp(&t, "8286 84be 5808 6e6f 2d63 6163 6865", ":method=GET;:scheme=http;:path=/;:authority=www.example.com;cache-control=no-cache;", 110, 2);
    hp(&t, "8287 85bf 400a 6375 7374 6f6d 2d6b 6579 0c63 7573 746f 6d2d 7661 6c75 65", ":method=GET;:scheme=https;:path=/index.html;:authority=www.example.com;custom-key=custom-value;", 164, 3);
    hpack_free(&t); hpack_init(&t);
    hp(&t, "8286 8441 8cf1 e3c2 e5f2 3a6b a0ab 90f4 ff", ":method=GET;:scheme=http;:path=/;:authority=www.example.com;", 57, 1);
    hp(&t, "8286 84be 5886 a8eb 1064 9cbf", ":method=GET;:scheme=http;:path=/;:authority=www.example.com;cache-control=no-cache;", 110, 2);
    hp(&t, "8287 85bf 4088 25a8 49e9 5ba9 7d7f 8925 a849 e95b b8e8 b4bf", ":method=GET;:scheme=https;:path=/index.html;:authority=www.example.com;custom-key=custom-value;", 164, 3);
    hpack_free(&t); hpack_init(&t); t.max = t.limit = 256;
    hp(&t, "4882 6402 5885 aec3 771a 4b61 96d0 7abe 9410 54d4 44a8 2005 9504 0b81 66e0 82a6 2d1b ff6e 919d 29ad 1718 63c7 8f0b 97c8 e9ae 82ae 43d3", ":status=302;cache-control=private;date=Mon, 21 Oct 2013 20:13:21 GMT;location=https://www.example.com;", 222, 4);
    hp(&t, "4883 640e ffc1 c0bf", ":status=307;cache-control=private;date=Mon, 21 Oct 2013 20:13:21 GMT;location=https://www.example.com;", 222, 4);
    hp(&t, "88c1 6196 d07a be94 1054 d444 a820 0595 040b 8166 e084 a62d 1bff c05a 839b d9ab 77ad 94e7 821d d7f2 e6c7 b335 dfdf cd5b 3960 d5af 2708 7f36 72c1 ab27 0fb5 291f 9587 3160 65c0 03ed 4ee5 b106 3d50 07",
       ":status=200;cache-control=private;date=Mon, 21 Oct 2013 20:13:22 GMT;location=https://www.example.com;content-encoding=gzip;set-cookie=foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1;", 215, 3);
    hpack_free(&t); hpack_init(&t);
    static const char *const wrong[] = { "80", "be", "ff ff ff ff ff ff 0f", "82 20", "3f e2 1f", "40 05 61", "00 81 ff 00", "00 81 00 00", "00 84 ff ff ff ff 00", "0f ff ff ff ff 0f", "40 01 00 01 61", "7f" };
    for (int i = 0; i < 12; i++) hp(&t, wrong[i], NULL, 0, 0);
    hpack_free(&t);
    size_t n;
    int r;
    begin(); fr(1, 4, 1, len5, 5); fr(0, 1, 1, "hello", 5); r = talk(0, &n); CHECK(!r && n == 5, "a plain answer: %d %zu", r, n);
    begin(); fr(1, 0, 1, len5, 2); fr(9, 0, 1, len5 + 2, 1); fr(9, 4, 1, len5 + 3, 2); fr(0, 8, 1, "\3hello123", 9); fr(0, 1, 1, NULL, 0); r = talk(0, &n); CHECK(!r && n == 5, "CONTINUATION, padding: %d %zu", r, n);
    begin(); fr(1, 0x24, 1, "\0\0\0\0\7\x88", 6); fr(77, 9, 1, "??", 2); fr(6, 0, 0, "12345678", 8); fr(0, 1, 1, "x", 1); r = talk(0, &n); CHECK(!r && n == 1 && memmem(sent, sent_n, "\0\0\x08\x06\x01\0\0\0\0" "12345678", 17), "priority, an unknown frame, PING answered: %d %zu", r, n);
    begin(); fr(1, 5, 1, ok200, 1); r = talk(1, &n); CHECK(!r && !n, "an answer before the body is sent: %d", r);
    /* the connection must end */
    on = 0; fr(1, 4, 1, ok200, 1); BAD(1, "no SETTINGS first");
    begin(); fr(5, 4, 1, "\0\0\0\2\x82", 5); BAD(1, "PUSH_PROMISE");
    begin(); fr(0, 0, 0, "x", 1); BAD(1, "DATA on stream 0"); begin(); fr(0, 0, 9, "x", 1); BAD(1, "DATA on a stream nobody opened"); begin(); fr(1, 4, 2, ok200, 1); BAD(1, "HEADERS on an even stream");
    begin(); fr(0, 8, 1, "\5abc", 4); BAD(1, "more padding than frame"); begin(); fr(1, 4, 1, "\xff\xff\xff\xff\xff\xff", 6); BAD(9, "broken HPACK");
    begin(); fr(1, 0, 1, ok200, 1); fr(0, 0, 1, "x", 1); BAD(1, "DATA inside a header block"); begin(); fr(9, 4, 1, ok200, 1); BAD(1, "CONTINUATION from nowhere");
    begin(); fr(6, 0, 0, "1234", 4); BAD(6, "PING of 4 bytes"); begin(); fr(4, 0, 0, "12345", 5); BAD(6, "SETTINGS of 5 bytes"); begin(); fr(4, 0, 0, "\0\4\x80\0\0\0", 6); BAD(3, "a window of 2^31");
    begin(); fr(4, 0, 0, "\0\5\0\0\0\1", 6); BAD(1, "frames of 1 byte"); begin(); fr(4, 0, 0, "\0\2\0\0\0\1", 6); BAD(1, "a server that allows push"); begin(); fr32(8, 0, 0x7FFFFFFF); BAD(3, "the connection's window overflows"); begin(); fr32(8, 0, 0); BAD(1, "WINDOW_UPDATE of 0");
    begin(); fr(3, 0, 1, "123", 3); BAD(6, "RST_STREAM of 3 bytes"); begin(); fr(3, 0, 77, "1234", 4); BAD(1, "RST_STREAM of an idle stream"); begin(); out[on] = 0; out[on + 1] = 0x40; out[on + 2] = 1; memset(out + on + 3, 0, 6); on += 9 + 16385; BAD(6, "a frame of 16385 bytes");
    begin(); for (int i = 0; i < 80; i++) fr(i ? 9 : 1, 0, 1, NULL, 0); BAD(11, "CONTINUATION without end"); static u8 z[16384]; begin(); for (int i = 0; i < 20; i++) fr(i ? 9 : 1, 0, 1, z, 16384); BAD(11, "a header block without end");
    begin(); for (int i = 0; i < 10100; i++) fr(6, 1, 0, "12345678", 8); BAD(11, "PING without end"); begin(); for (int i = 0; i < 10100; i++) fr(4, 0, 0, NULL, 0); BAD(11, "SETTINGS without end");
    begin(); fr(1, 4, 1, ok200, 1); for (int i = 0; i < 80; i++) fr(0, 0, 1, z, 16384);
    { h2_io io = { NULL, t_send, t_recv, t_pending }; script = malloc(on); memcpy(script, out, on); sn = on; sat = 0; sent_n = 0; h2conn *h = h2_open(&io); h2stream *s; char *raw; r = h2_request(h, "GET", "https", "a", "/", NULL, 0, &s);
      if (!r) r = h2_head(s, &raw);
      if (!r) tls_free(raw);
      h2_usable(h);
      static u8 big[400000];
      size_t got = 0;
      while ((r = h2_read(s, big, sizeof big)) > 0) got += (size_t)r;
      CHECK(r < 0 && got <= 256 * 1024, "more than our window (nobody reads): %d, %zu kept", r, got); h2_end(s); h2_free(h); free(script); }
    /* the stream must end, others could go on */
    begin(); fr(0, 1, 1, "x", 1); STREAM_BAD("DATA before HEADERS"); begin(); fr(1, 5, 1, "\x40\1a\1b", 5); STREAM_BAD("no :status"); begin(); fr(1, 5, 1, "\x88\x88", 2); STREAM_BAD("two :status"); begin(); fr(1, 5, 1, "\x40\1a\1b\x88", 6); STREAM_BAD(":status after a field");
    begin(); fr(1, 5, 1, "\x88\0\1A\1b", 6); STREAM_BAD("a name in capitals"); begin(); fr(1, 5, 1, "\x88\0\1a\3b\r\n", 8); STREAM_BAD("a line end in a value"); begin(); fr(1, 5, 1, "\x88\0\12connection\5close", 19); STREAM_BAD("a connection field"); begin(); fr(1, 5, 1, "\x88\x82", 2); STREAM_BAD("a request's pseudo field");
    begin(); fr(1, 4, 1, len5, 5); fr(0, 1, 1, "hell", 4); STREAM_BAD("shorter than content-length"); begin(); fr(1, 4, 1, len5, 5); fr(0, 1, 1, "hello!", 6); STREAM_BAD("longer than content-length"); begin(); fr(1, 5, 1, len5, 5); STREAM_BAD("content-length and no body");
    begin(); fr(1, 4, 1, ok200, 1); fr(1, 4, 1, "\0\1a\1b", 5); STREAM_BAD("trailers that do not end the stream"); begin(); fr(3, 0, 1, "\0\0\0\7", 4); r = talk(0, &n); CHECK(r == HTTP_E_AGAIN, "REFUSED_STREAM: again (%d)", r);
    begin(); fr(7, 0, 0, "\0\0\0\0\0\0\0\0", 8); r = talk(0, &n); CHECK(r == HTTP_E_AGAIN, "GOAWAY before our stream: again (%d)", r); begin(); fr(1, 5, 1, "\x08\3" "103", 5); STREAM_BAD("a 103 that ends the stream");
    begin(); fr(1, 4, 1, ok200, 1); r = talk(0, &n); CHECK(r < 0, "the connection ends in the middle: %d", r); begin(); r = talk(1, &n); CHECK(r < 0, "... or before the answer: %d", r);
    printf("   ok %d fixed cases\n", checks);
    /* random damage */
    srand(3);
    long good = 0, ended = 0;
    for (long i = 0; i < rounds; i++) {
        begin();
        if (rand() % 3 == 0) fr(4, 0, 0, "\0\4\0\0\1\0\0\3\0\0\0\5", 12);
        fr32(8, 0, 1 + (u32)rand() % 100000); fr32(8, 1, 1 + (u32)rand() % 100000);
        fr(1, 4, 1, "\x88\x40\x0a" "custom-key\x0c" "custom-value\x5f\x1dtext/html; charset=iso-8859-1", 57);
        fr(0, 0, 1, z, (size_t)(rand() % 40)); fr(6, 0, 0, "12345678", 8); fr(0, 1, 1, z, (size_t)(rand() % 40));
        size_t fixed = 9;
        int kind = i ? rand() % 4 : 9;
        if (kind == 9) { }
        else if (kind == 0) { on = fixed; for (int k = rand() % 12; k >= 0; k--) { u8 b[80]; size_t bn = (size_t)rand() % 80; for (size_t j = 0; j < bn; j++) b[j] = (u8)rand(); fr(rand() % 11, rand() % 3 ? rand() & 0x2D : rand(), rand() % 5 ? 1 : (u32)rand() % 4, b, bn); } }
        else for (int k = 1 + rand() % 6; k; k--) { size_t at = (kind == 1 ? 0 : fixed) + (size_t)rand() % (on - fixed); out[at] = rand() % 2 ? (u8)(out[at] ^ 1 << rand() % 8) : (u8)rand(); }
        if (i && rand() % 8 == 0) on = (size_t)rand() % (on + 1);
        r = talk(rand() % 4 == 0, &n);
        if (!r) good++; else ended++;
        if (!i && r) { fails++; printf("FAIL: the undamaged one: %d\n", r); }
    }
    static u8 zb[4096];
    for (long i = 0; i < rounds; i++) {
        size_t bn = (size_t)rand() % 60;
        u8 *b = malloc(bn ? bn : 1);
        for (size_t j = 0; j < bn; j++) b[j] = rand() % 3 ? (u8)rand() : (u8)"\x82\x40\x0f\x20\x3f\xbe\xff\x00\x85"[rand() % 9];
        hpack_init(&t);
        for (int k = 0; k < 3; k++) { seen[0] = 0; if (hpack_decode(&t, b, bn, note, NULL)) break; }
        if (t.size > t.max || t.n > 128) { fails++; printf("FAIL: the table grows\n"); }
        hpack_free(&t);
        hpack_huffman(b, bn, (char *)zb, 1 + (size_t)rand() % 100);
        free(b);
    }
    printf("== http2: %d fixed cases, %d failed; %ld damaged conversations (%ld ended well, %ld with an error), %ld header blocks\n", checks, fails, rounds, good, ended, rounds);
    return fails != 0;
}
