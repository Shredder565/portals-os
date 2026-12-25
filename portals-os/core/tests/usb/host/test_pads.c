/* test_pads.c - host tests of drivers/input/gamepad.c (and hidparse.c on hostile descriptors): known reports of every
 * kind of pad, and fuzzing. Built with ASan/UBSan by run-host.sh. */
#include <stdio.h>
#include <stdlib.h>
#define size_t kapi_size_t
#define ssize_t kapi_ssize_t
#define uintptr_t kapi_uintptr_t
#undef NULL
#include "../../../drivers/input/gamepad.h"
#include "pad_desc.h"

static int bad, checks;
#define CK(c) do { checks++; if (!(c)) { bad++; printf("FAIL pads: %s (line %d)\n", #c, __LINE__); } } while (0)
static u32 rs = 12345;
static u32 rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static void known(void)
{
    static hid_desc d; pad_map m; pad_state s;
    pad_neutral(&s);
    CK(hid_parse(desc_generic, sizeof desc_generic, &d) > 0);
    CK(pad_map_init(&m, &d, 0x0079, 0x0006) == 0);
    CK(m.kind == PAD_KIND_GENERIC && m.nbtn == 12 && m.npov == 1 && m.naxes == 4 && m.axis_mask == 0x27);
    u8 r1[] = { 0, 255, 128, 64, 0x10 | 3, 0x81 };                          /* hat 3 = right, buttons 1, 5, 12 */
    CK(pad_hid_report(&m, r1, 6, &s) == 1);
    CK(s.ax[PAD_AX_X] == 0 && s.ax[PAD_AX_Y] == 65535 && s.ax[PAD_AX_Z] == 128 * 257 && s.ax[PAD_AX_RZ] == 64 * 257);
    CK(s.pov[0] == 9000 && s.buttons == (1u << 0 | 1u << 4 | 1u << 11));
    r1[4] = 0; CK(pad_hid_report(&m, r1, 6, &s) == 1 && s.pov[0] == -1);
    CK(pad_hid_report(&m, r1, 2, &s) == 1 && s.ax[PAD_AX_Z] == 128 * 257);     /* a short report changes only what it has */
    CK(pad_hid_report(&m, r1, 0, &s) == 0);

    pad_neutral(&s);
    CK(hid_parse(desc_stick, sizeof desc_stick, &d) > 0 && pad_map_init(&m, &d, 0x046D, 0xC215) == 0);
    CK(m.naxes == 4 && m.axis_mask == (1u << PAD_AX_X | 1u << PAD_AX_Y | 1u << PAD_AX_RZ | 1u << PAD_AX_S0) && m.nbtn == 6);
    u8 r2[] = { 3, 0x00, 0x80, 0xFF, 0x7F, 0xFF, 0x03, 0x80, 0x02 | 0x50, 0x02 };       /* X min, Y max, twist max, throttle mid, hat 2 of 4 = down, buttons 1 3 6 */
    CK(pad_hid_report(&m, r2, sizeof r2, &s) == 1);
    CK(s.ax[PAD_AX_X] == 0 && s.ax[PAD_AX_Y] == 65535 && s.ax[PAD_AX_RZ] == 65535 && s.ax[PAD_AX_S0] == 128 * 257);
    CK(s.pov[0] == 18000 && s.buttons == (1u | 4u | 32u));
    r2[0] = 4; CK(pad_hid_report(&m, r2, sizeof r2, &s) == 0);               /* another report ID is not ours */

    pad_neutral(&s);
    CK(hid_parse(desc_ds4, sizeof desc_ds4, &d) > 0 && pad_map_init(&m, &d, 0x054C, 0x09CC) == 0);
    CK(m.kind == PAD_KIND_DS4 && m.nbtn == 14 && m.naxes == 6);
    u8 r3[64] = { 1, 0, 255, 128, 0, 0x20 | 1, 0x32, 0x01, 10, 250 };         /* cross + up-right, R1, share, options, PS */
    r3[30] = 0x15;
    CK(pad_hid_report(&m, r3, 64, &s) == 1);
    CK(s.lx == -32768 && s.ly == -32767 && s.rx == 128 && s.ry == 32767 && s.lt == 10 && s.rt == 250);
    CK(s.xbtn == (0x1000 | 0x0001 | 0x0008 | 0x0200 | 0x0020 | 0x0010 | 0x0400));
    CK(s.pov[0] == 4500 && s.buttons == (2u | 1u << 5 | 1u << 8 | 1u << 9 | 1u << 12) && s.battery == 50);
    u8 out[64];
    CK(pad_rumble_hid(PAD_KIND_DS4, out, 0xFF00, 0x8000) == 32 && out[0] == 5 && out[1] == 1 && out[4] == 0x80 && out[5] == 0xFF);
    CK(pad_map_init(&m, &d, 0x054C, 0x0CE6) == 0 && m.kind == PAD_KIND_DS5);
    u8 r4[64] = { 1, 255, 0, 0, 255, 1, 2, 9, 0x80 | 6, 0x81, 0x02 };         /* L2 1, R2 2; triangle + left; L1, R3; touch */
    r4[53] = 0x0A; pad_neutral(&s);
    CK(pad_hid_report(&m, r4, 64, &s) == 1);
    CK(s.lx == 32767 && s.ly == 32767 && s.rx == -32768 && s.lt == 1 && s.rt == 2 && s.xbtn == (0x8000 | 4 | 0x100 | 0x80) && s.battery == 100);
    CK(s.buttons == (8u | 1u << 4 | 1u << 11 | 1u << 13));
    CK(pad_rumble_hid(PAD_KIND_DS5, out, 0xFF00, 0x8000) == 48 && out[0] == 2 && out[1] == 3 && out[3] == 0x80 && out[4] == 0xFF);
    CK(pad_rumble_hid(PAD_KIND_GENERIC, out, 1, 1) == 0);

    /* Xbox 360: a mouse is no pad; the 20-byte report */
    pad_neutral(&s);
    u8 x[20] = { 0, 0x14, 0x11, 0x14, 200, 3, 0x00, 0x80, 0xFF, 0x7F, 0x34, 0x12, 0, 0 };
    CK(pad_x360_report(x, 20, &s) == 1);
    CK(s.xbtn == 0x1411 && s.lt == 200 && s.rt == 3 && s.lx == -32768 && s.ly == 32767 && s.rx == 0x1234 && s.ry == 0);
    CK(s.pov[0] == 0 && s.ax[PAD_AX_X] == 0 && s.ax[PAD_AX_Y] == 0 && s.ax[PAD_AX_Z] == 32768 + 197 * 128 && s.buttons == (1u | 1u << 7));
    x[0] = 1; CK(pad_x360_report(x, 20, &s) == 0);
    x[0] = 0; CK(pad_x360_report(x, 13, &s) == 0);
    int pr; u8 w[29] = { 0x08, 0x80 };
    CK(pad_x360w_report(w, 2, &s, &pr) == 0 && pr == 1);
    w[1] = 0; CK(pad_x360w_report(w, 2, &s, &pr) == 0 && pr == 0);
    w[0] = 0; w[1] = 1; memcpy(w + 4, x, 20); CK(pad_x360w_report(w, 29, &s, &pr) == 1 && pr == -1 && s.lt == 200);
    CK(pad_rumble_x360(out, 0x8000, 0x4000) == 8 && out[1] == 8 && out[3] == 0x80 && out[4] == 0x40);

    /* GIP */
    u8 g[18] = { 0x20, 0, 7, 14, 0x14, 0x21, 0xFF, 0x03, 0x00, 0x02, 0x00, 0x80, 1, 0, 0, 0, 0, 0 }, ack[13]; int na;
    pad_neutral(&s);
    CK(pad_gip_report(g, 18, &s, ack, &na) == 1 && na == 0);
    CK(s.xbtn == (0x1000 | 0x10 | 0x01 | 0x200) && s.lt == 255 && s.rt == 128 && s.lx == -32768 && s.ly == 1);
    u8 gd[6] = { 0x07, 0x30, 9, 2, 1, 0x5B };
    CK(pad_gip_report(gd, 6, &s, ack, &na) == 1 && na == 13 && (s.xbtn & 0x400) && ack[0] == 1 && ack[2] == 9 && ack[3] == 9 && ack[5] == 7 && ack[7] == 2);
    CK(pad_gip_report(g, 18, &s, ack, &na) == 1 && (s.xbtn & 0x400));         /* input does not clear the guide button */
    gd[4] = 0; pad_gip_report(gd, 6, &s, ack, &na); CK(!(s.xbtn & 0x400));
    CK(pad_gip_report(g, 10, &s, ack, &na) == 0);                             /* says 14 bytes, has 6 */
    CK(pad_rumble_gip(out, 4, 65535, 0) == 13 && out[0] == 9 && out[2] == 4 && out[8] == 100 && out[9] == 0);
    /* a mouse descriptor is not a pad */
    static const u8 mouse[] = { 5,1, 9,2, 0xA1,1, 9,1, 0xA1,0, 5,9, 0x19,1, 0x29,3, 0x15,0, 0x25,1, 0x95,3, 0x75,1, 0x81,2, 0x95,1, 0x75,5, 0x81,3,
                                5,1, 9,0x30, 9,0x31, 0x15,0x81, 0x25,0x7F, 0x75,8, 0x95,2, 0x81,6, 0xC0, 0xC0 };
    CK(hid_parse(mouse, sizeof mouse, &d) > 0 && pad_map_init(&m, &d, 1, 1) != 0);
}

static void fuzz(int rounds)
{
    static hid_desc d;
    static const struct { const u8 *p; int n; } seeds[] = { { desc_generic, sizeof desc_generic }, { desc_stick, sizeof desc_stick }, { desc_ds4, sizeof desc_ds4 } };
    int pads = 0;
    for (int i = 0; i < rounds; i++) {
        int k = (int)(rnd() % 4), n;
        u8 *b;                                                                 /* exact-size heap blocks: ASan sees one byte too far */
        if (k < 3) { n = seeds[k].n; b = malloc((unsigned long)n); memcpy(b, seeds[k].p, (u64)n); for (int c = (int)(rnd() % 6); c >= 0; c--) b[rnd() % (u32)n] = (u8)rnd(); if (rnd() % 4 == 0) n = (int)(rnd() % (u32)n); }
        else { n = (int)(rnd() % 200) + 1; b = malloc((unsigned long)n); for (int c = 0; c < n; c++) b[c] = (u8)rnd(); }
        u8 *e = malloc((unsigned long)(n ? n : 1));
        memcpy(e, b, (u64)n);
        pad_map m; pad_state s;
        pad_neutral(&s);
        static const u16 pids[4] = { 1, 0x09CC, 0x0CE6, 2 };
        if (hid_parse(e, n, &d) > 0 && pad_map_init(&m, &d, rnd() % 2 ? 0x054C : 1, pids[rnd() % 4]) == 0) {
            pads++;
            for (int r = 0; r < 8; r++) {
                int l = (int)(rnd() % 70);
                u8 *q = malloc((unsigned long)(l ? l : 1));
                for (int c = 0; c < l; c++) q[c] = (u8)rnd();
                if (l && rnd() % 2) q[0] = 1;
                pad_hid_report(&m, q, l, &s);
                if (s.pov[0] < -1 || s.pov[0] >= 36000) { bad++; printf("FAIL pads: hat %d\n", s.pov[0]); }
                free(q);
            }
        }
        free(b); free(e);
        int l = (int)(rnd() % 40), pr, na;
        u8 *q = malloc((unsigned long)(l ? l : 1)), ack[13];
        for (int c = 0; c < l; c++) q[c] = (u8)rnd();
        if (l && rnd() % 2) q[0] = rnd() % 2 ? 0x20 : 0x07;
        if (l > 1 && rnd() % 2) q[1] = (u8)(rnd() % 2 ? 0x14 : 0x30);
        pad_gip_report(q, l, &s, ack, &na);
        if (l && rnd() % 2) q[0] = 0;
        pad_x360_report(q, l, &s);
        pad_x360w_report(q, l, &s, &pr);
        free(q);
    }
    printf("   fuzz: %d descriptors and reports, %d of them pads\n", rounds, pads);
}

int main(void)
{
    known();
    fuzz(300000);
    printf(bad ? "FAIL pads: %d of %d checks\n" : "PASS pads: %d failures in %d checks\n", bad, checks);
    return bad != 0;
}
