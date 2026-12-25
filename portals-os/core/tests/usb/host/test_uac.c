/* test_uac.c - host tests of drivers/usb/uac_desc.c: the descriptors of two devices (uacdev.py: a class 1.0 headset, a class 2.0
 * asynchronous DAC), rates, feedback values of every kind, sample formats, and hostile descriptors (ASan/UBSan). */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#define AUDIO_HOST
#include "../../../drivers/usb/uac_desc.c"
#include "uac_cfg.inc"

static int bad, checks;
#define CK(c) do { checks++; if (!(c)) { bad++; printf("FAIL uac: %s (line %d)\n", #c, __LINE__); } } while (0)
static u32 rs = 777;
static u32 rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void devices(void)
{
    uac_func f; uac_path p;
    CK(uac_parse(cfg_headset, sizeof cfg_headset, 0, &f) == 2 && f.ver == 1);
    const uac_alt *o = &f.alt[0], *i = &f.alt[1];
    CK(!o->in && o->iface == 1 && o->alt == 1 && o->ep == 1 && o->mps == 192 && o->channels == 2 && o->slot == 2 && o->bits == 16 && o->sync == 3 && o->freq_ctl && !o->fb_ep);
    CK(uac_rate_ok(o, 44100) && uac_rate_ok(o, 48000) && !uac_rate_ok(o, 32000));
    CK(i->in && i->iface == 2 && i->ep == 0x82 && i->channels == 1 && uac_rate_ok(i, 16000));
    uac_find_path(&f, o, &p);
    CK(p.term_type == 0x0302 && p.nfu == 1 && p.fu[0].id == 5 && p.fu[0].mute == 1 && p.fu[0].vol == 6);
    uac_find_path(&f, i, &p);
    CK(p.term_type == 0x0402 && p.nfu == 1 && p.fu[0].id == 6 && p.fu[0].mute == 1 && p.fu[0].vol == 1);
    CK(uac_score(o, 48000, 0) > 0 && uac_score(o, 44100, 0) > 0 && uac_score(o, 96000, 0) == 0);          /* 96 kHz does not fit in 192 bytes a millisecond */

    CK(uac_parse(cfg_dac, sizeof cfg_dac, 0, &f) == 2 && f.ver == 2);
    o = &f.alt[0]; i = &f.alt[1];
    CK(!o->in && o->sync == 1 && o->fb_ep == 0x81 && o->fb_mps == 4 && o->fb_interval == 4 && o->slot == 4 && o->bits == 24 && o->channels == 2);
    CK(i->in && i->slot == 3 && i->interval == 4);
    uac_find_path(&f, o, &p);
    CK(p.term_type == 0x0301 && p.clock == 10 && p.nfu == 1 && p.fu[0].mute == 1 && p.fu[0].vol == 6);
    CK(uac_score(o, 96000, 1) > 0 && uac_score(o, 192000, 1) == 0);
    CK(uac_parse(cfg_dac, sizeof cfg_dac, 1, &f) == 0);                       /* that is no control interface */
}

static void rates(void)
{
    CK(uac_nominal(48000, 0, 1) == 48u << 16 && uac_nominal(48000, 1, 1) == 6u << 16 && uac_nominal(48000, 1, 4) == 48u << 16);
    u32 acc = 0, step = uac_nominal(44100, 0, 1), n = 0, lo = 99, hi = 0;
    for (int k = 0; k < 10000; k++) { u32 v = (u32)uac_next(&acc, step); n += v; if (v < lo) lo = v; if (v > hi) hi = v; }
    CK(lo == 44 && hi == 45 && n >= 440999 && n <= 441000);
    /* feedback: 48.1 kHz */
    u32 nom = uac_nominal(48000, 1, 1), v = (u32)(48100.0 / 8000 * 65536);
    u8 b[4] = { (u8)v, (u8)(v >> 8), (u8)(v >> 16), 0 };
    CK(uac_feedback(b, 4, 1, 1, nom) == v);
    CK(uac_feedback(b, 3, 1, 1, nom) == v);                                   /* 16.16 cut to three bytes */
    u32 ms = (u32)(48.1 * 65536);
    b[0] = (u8)ms; b[1] = (u8)(ms >> 8); b[2] = (u8)(ms >> 16);
    CK(abs((int)uac_feedback(b, 4, 1, 1, nom) - (int)v) <= 8);                /* per millisecond instead of per microframe */
    u32 q = (u32)(48.1 * 16384);
    b[0] = (u8)q; b[1] = (u8)(q >> 8); b[2] = (u8)(q >> 16);
    CK(abs((int)uac_feedback(b, 3, 0, 1, 48u << 16) - (int)ms) <= 4);         /* full speed: 10.14 */
    CK(uac_feedback(b, 2, 0, 1, 48u << 16) == 0);
    memset(b, 0, 4);
    CK(uac_feedback(b, 4, 1, 1, nom) == 0);
    memset(b, 0xFF, 4);
    v = uac_feedback(b, 4, 1, 1, nom);
    CK(v == 0 || (v > nom - nom / 8 - 1 && v < nom + nom / 8 + 1));
    /* a DAC with a fast crystal: simulate its buffer for a minute of packets with feedback, it must not run full or dry */
    double fill = 480, dev = 48000 * 1.0005 / 8000;
    u32 st = nom; acc = 0; double mn = 1e9, mx = 0;
    for (int k = 0; k < 8000 * 60; k++) {
        fill += uac_next(&acc, st) - dev;
        if (fill < mn) mn = fill;
        if (fill > mx) mx = fill;
        if (k % 8 == 7) { u32 w = (u32)(dev * 65536); u8 x[4] = { (u8)w, (u8)(w >> 8), (u8)(w >> 16), (u8)(w >> 24) }; u32 r = uac_feedback(x, 4, 1, 1, nom); if (r) st = r; }
    }
    CK(mn > 470 && mx < 490);
    u8 rg[26] = { 2, 0, 0x44, 0xAC, 0, 0, 0x44, 0xAC, 0, 0, 0, 0, 0, 0, 0x80, 0xBB, 0, 0, 0, 0x77, 1, 0, 0x80, 0xBB, 0, 0 };       /* 44100; 48000..96000 in steps of 48000 */
    CK(uac2_range_ok(rg, 26, 44100) && uac2_range_ok(rg, 26, 48000) && uac2_range_ok(rg, 26, 96000) && !uac2_range_ok(rg, 26, 88200) && !uac2_range_ok(rg, 14, 48000));
}

static void samples(void)
{
    static const struct { u8 ch, slot, bits, fl; int tol; } fm[] = { { 2, 2, 16, 0, 0 }, { 2, 3, 24, 0, 0 }, { 2, 4, 24, 0, 0 }, { 2, 4, 32, 0, 0 }, { 2, 4, 32, 1, 1 }, { 6, 2, 16, 0, 0 }, { 1, 2, 16, 0, 1 }, { 2, 1, 8, 0, 256 } };
    for (unsigned k = 0; k < sizeof fm / sizeof *fm; k++) {
        uac_alt a = { .channels = fm[k].ch, .slot = fm[k].slot, .bits = fm[k].bits, .is_float = fm[k].fl };
        s16 in[200], out[200];
        for (int i = 0; i < 200; i++) in[i] = i == 0 ? 32767 : i == 1 ? -32768 : (s16)rnd();
        if (a.channels == 1) for (int i = 0; i < 200; i += 2) in[i + 1] = in[i];
        u8 *w = malloc((size_t)100 * a.channels * a.slot);
        uac_pack(&a, in, 100, w);
        uac_unpack(&a, w, 100, out);
        int e = 0;
        for (int i = 0; i < 200; i++) if (abs(out[i] - in[i]) > e) e = abs(out[i] - in[i]);
        checks++;
        if (e > fm[k].tol) { bad++; printf("FAIL uac: format %d ch %d-bit in %d: error %d\n", a.channels, a.bits, a.slot, e); }
        free(w);
    }
    uac_alt a = { .channels = 1, .slot = 4, .is_float = 1 };
    u8 nan[8] = { 0, 0, 0xC0, 0x7F, 0, 0, 0x80, 0xFF }; s16 o[4];
    uac_unpack(&a, nan, 2, o);
    CK(o[0] == 0 && o[2] == 0);
}

static void fuzz(int rounds)
{
    int ok = 0;
    for (int r = 0; r < rounds; r++) {
        const u8 *seed = rnd() & 1 ? cfg_headset : cfg_dac;
        int n = seed == cfg_headset ? (int)sizeof cfg_headset : (int)sizeof cfg_dac;
        u8 *b = malloc((size_t)n);
        memcpy(b, seed, (size_t)n);
        for (int c = (int)(rnd() % 8); c > 0; c--) b[rnd() % (u32)n] = (u8)(rnd() % 3 ? rnd() % 32 : rnd());
        int len = rnd() % 4 ? n : (int)(rnd() % (u32)n);
        u8 *x = malloc((size_t)(len ? len : 1));
        memcpy(x, b, (size_t)len);
        uac_func f;
        int na = uac_parse(x, len, (int)(rnd() % 8 ? 0 : rnd() % 256), &f);
        for (int i = 0; i < na; i++) {
            const uac_alt *a = &f.alt[i];
            uac_path p;
            uac_find_path(&f, a, &p);
            for (int hs = 0; hs < 2; hs++) {
                if (!uac_score(a, 48000, hs)) continue;
                ok++;
                /* what the driver does with a setting it accepted: a packet must fit its buffer and the 128-byte frame rest */
                u32 step = uac_nominal(48000, hs, a->interval);
                int fsz = a->channels * a->slot, k = (int)((step + 0xFFFF) >> 16), max = uac_max_packet(a);
                if (k * fsz > max || fsz > 128) { bad++; printf("FAIL uac: accepted a setting that does not fit (%d x %d > %d)\n", k, fsz, max); }
                s16 *s = calloc((size_t)k, 4); u8 *w = malloc((size_t)max);
                uac_pack(a, s, k, w); uac_unpack(a, w, k, s);
                free(s); free(w);
            }
        }
        free(b); free(x);
        u8 fb[5]; for (int i = 0; i < 5; i++) fb[i] = (u8)rnd();
        u32 nom = uac_nominal(48000, (int)(rnd() & 1), (int)(rnd() % 5));
        u32 v = uac_feedback(fb, (int)(rnd() % 6), (int)(rnd() & 1), (int)(rnd() % 5), nom);
        (void)v;
        u8 rg[40]; for (int i = 0; i < 40; i++) rg[i] = (u8)rnd();
        uac2_range_ok(rg, (int)(rnd() % 41), 48000);
    }
    printf("   fuzz: %d descriptors, %d settings accepted\n", rounds, ok);
}

int main(void)
{
    devices(); rates(); samples(); fuzz(400000);
    printf(bad ? "FAIL uac: %d of %d checks\n" : "PASS uac: %d failures in %d checks\n", bad, checks);
    return bad != 0;
}
