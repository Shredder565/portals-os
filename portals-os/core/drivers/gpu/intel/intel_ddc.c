/*
 * intel_ddc.c - talking to the monitor: EDID over GMBUS (the display
 * engine's I2C controller, for HDMI/DVI) and over the DisplayPort AUX
 * channel (I2C-over-AUX for DP/eDP), plus native DPCD reads.
 *
 * Both are polled (no interrupts) and bounded by timeouts, so a port
 * without a monitor, or one whose AUX power well the firmware left off,
 * costs a few milliseconds and returns an error.
 */
#include "intel_gpu.h"

/* ---- GMBUS ------------------------------------------------------------------------------- */
/* GMBUS pin pair of a DDI port (port 0 = A). The pin numbers differ per PCH
 * (i915 intel_gmbus.c tables gmbus_pins_skl / _cnp / _icp). 0 = none. */
int intel_gmbus_pin(igpu *g, int port)
{
    switch (g->pch) {
    case PCH_SPT: case PCH_KBP:                      /* DDI B -> DPB (5), C -> DPC (4), D -> DPD (6) */
        return port == 1 ? 5 : port == 2 ? 4 : port == 3 ? 6 : 0;
    case PCH_CNP: case PCH_CMP:                      /* B -> 1, C -> 2, D -> 4 */
        return port == 1 ? 1 : port == 2 ? 2 : port == 3 ? 4 : 0;
    case PCH_ICP: case PCH_MCC: case PCH_JSP: case PCH_TGP: case PCH_ADP: {
        /* combo PHY ports: pins 1.. ; Type-C ports: pins 9.. (TC1 is port C on
         * display 11, port D on display 12+) */
        int tc_first = g->dver == 11 ? 2 : 3;
        if (port < tc_first) return port + 1;
        if (port - tc_first < 6) return 9 + port - tc_first;
        return 0;
    }
    }
    return 0;
}

static int gmbus_wait(igpu *g, u32 bits, u32 *st, u32 timeout_us)
{
    for (u32 t = 0; ; t += 10) {
        u32 s = ig_rd(g, GMBUS2);
        if (st) *st = s;
        if (s & (bits | GMBUS_SATOER)) return (s & GMBUS_SATOER) ? -2 : 0;
        if (t >= timeout_us) return -1;
        udelay(10);
    }
}

static void gmbus_clock_gating(igpu *g, int gate)
{
    /* SPT/KBP/CNP: the GMBUS unit must not be clock gated while in use
     * (i915 pch_gmbus_clock_gating) */
    if (g->pch != PCH_SPT && g->pch != PCH_KBP && g->pch != PCH_CNP && g->pch != PCH_CMP) return;
    u32 v = ig_rd(g, SOUTH_DSPCLK_GATE_D);
    ig_wr(g, SOUTH_DSPCLK_GATE_D, gate ? v & ~GMBUS_CLOCK_GATE_DISABLE : v | GMBUS_CLOCK_GATE_DISABLE);
}

/* An indexed read (write the index byte, repeated start, read len bytes)
 * from the I2C device addr on the pin pair: one GMBUS transaction. */
int intel_gmbus_read(igpu *g, int pin, u8 addr, u8 index, u8 *buf, int len)
{
    if (!pin || len <= 0 || len > 256) return -1;
    int r = 0;
    gmbus_clock_gating(g, 0);
    ig_wr(g, GMBUS0, (u32)pin);                      /* 100 kHz, the pin pair */
    ig_wr(g, GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_INDEX | GMBUS_CYCLE_WAIT | (u32)len << 16 | (u32)index << 8 |
                     (u32)addr << 1 | 1);
    for (int got = 0; got < len; ) {
        u32 st;
        int w = gmbus_wait(g, GMBUS_HW_RDY, &st, 50000);
        if (w) { r = w; break; }
        u32 v = ig_rd(g, GMBUS3);
        for (int k = 0; k < 4 && got < len; k++, v >>= 8) buf[got++] = (u8)v;
    }
    if (r == 0) {
        r = gmbus_wait(g, GMBUS_HW_WAIT, NULL, 20000);
        ig_wr(g, GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
        for (int t = 0; t < 2000 && (ig_rd(g, GMBUS2) & GMBUS_ACTIVE); t++) udelay(10);
    } else {                                         /* NAK / timeout: reset the controller */
        ig_wr(g, GMBUS1, GMBUS_SW_CLR_INT);
        ig_wr(g, GMBUS1, 0);
    }
    ig_wr(g, GMBUS0, 0);
    gmbus_clock_gating(g, 1);
    return r;
}

/* ---- DP AUX ------------------------------------------------------------------------------ */
/* One AUX message: tx (header + payload, up to 20 bytes) -> rx (reply). */
static int aux_xfer(igpu *g, int ch, const u8 *tx, int txlen, u8 *rx, int rxmax)
{
    u32 ctl = DP_AUX_CTL(ch);
    for (int t = 0; ig_rd(g, ctl) & AUX_SEND_BUSY; t++) {
        if (t > 1000) return -1;
        udelay(10);
    }
    for (int tries = 0; tries < 3; tries++) {
        for (int i = 0; i < 5; i++) {
            u32 v = 0;
            for (int k = 0; k < 4; k++) v |= (u32)(i * 4 + k < txlen ? tx[i * 4 + k] : 0) << (24 - 8 * k);
            ig_wr(g, DP_AUX_DATA(ch, i), v);
        }
        /* Skylake+ format: precharge + preamble = 32 sync pulses, 18 for fast wake */
        ig_wr(g, ctl, AUX_SEND_BUSY | AUX_DONE | AUX_TIMEOUT | AUX_TIMEOUT_MAX | AUX_RECV_ERROR |
                      (u32)txlen << 20 | AUX_FW_SYNC(18) | AUX_SYNC(32));
        u32 st = 0;
        int t;
        for (t = 0; t < 1000; t++) {                 /* hardware time-out is 1.6 ms */
            st = ig_rd(g, ctl);
            if (!(st & AUX_SEND_BUSY)) break;
            udelay(10);
        }
        ig_wr(g, ctl, st | AUX_DONE | AUX_TIMEOUT | AUX_RECV_ERROR);  /* write-1-to-clear */
        if (t == 1000) return -1;
        if (st & AUX_TIMEOUT) return -1;             /* nobody there */
        if (st & AUX_RECV_ERROR) { udelay(400); continue; }
        int n = (int)AUX_SIZE(st);
        if (n < 1 || n > 20) { udelay(400); continue; }
        if (n > rxmax) n = rxmax;
        for (int i = 0; i < n; i++) rx[i] = (u8)(ig_rd(g, DP_AUX_DATA(ch, i / 4)) >> (24 - 8 * (i % 4)));
        return n;
    }
    return -1;
}

/* A request with ACK/DEFER handling; returns the payload length or -1. */
static int aux_msg(igpu *g, int ch, const u8 *tx, int txlen, u8 *data, int max)
{
    u8 rx[20];
    for (int tries = 0; tries < 16; tries++) {
        int n = aux_xfer(g, ch, tx, txlen, rx, (int)sizeof rx);
        if (n < 1) return -1;
        u8 native = (rx[0] >> 4) & 3, i2c = (rx[0] >> 6) & 3;
        if (native == 2 || i2c == 2) { udelay(500); continue; }    /* DEFER */
        if (native == 1 || i2c == 1) return -1;                      /* NACK */
        n--;
        if (n > max) n = max;
        for (int i = 0; i < n; i++) data[i] = rx[1 + i];
        return n;
    }
    return -1;
}

int intel_aux_read_dpcd(igpu *g, int ch, u32 addr, u8 *buf, int len)
{
    int got = 0;
    while (got < len) {
        int n = len - got > 16 ? 16 : len - got;
        u32 a = addr + (u32)got;
        u8 tx[4] = { (u8)(0x90 | ((a >> 16) & 0xF)), (u8)(a >> 8), (u8)a, (u8)(n - 1) };
        int r = aux_msg(g, ch, tx, 4, buf + got, n);
        if (r <= 0) return got ? got : -1;
        got += r;
    }
    return got;
}

/* I2C over AUX: write the offset (middle-of-transaction), read in chunks of
 * 16 bytes, then an address-only read without MOT ends the transaction. */
int intel_aux_i2c_read(igpu *g, int ch, u8 addr, u8 offset, u8 *buf, int len)
{
    u8 tx[5] = { 0x40, 0, addr, 0, offset };        /* I2C write | MOT, 1 byte */
    u8 dummy[1];
    if (aux_msg(g, ch, tx, 5, dummy, 0) < 0) return -1;
    int got = 0, r = 0;
    while (got < len) {
        int n = len - got > 16 ? 16 : len - got;
        u8 rq[4] = { 0x50, 0, addr, (u8)(n - 1) };   /* I2C read | MOT */
        int k = aux_msg(g, ch, rq, 4, buf + got, n);
        if (k <= 0) { r = -1; break; }
        got += k;
    }
    u8 stop[3] = { 0x10, 0, addr };                  /* I2C read, no MOT, address only: stop */
    aux_msg(g, ch, stop, 3, dummy, 0);
    return r;
}

/* ---- EDID -------------------------------------------------------------------------------- */
static int edid_block_ok(const u8 *e)
{
    static const u8 hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    u8 s = 0;
    for (int i = 0; i < 128; i++) s += e[i];
    return s == 0 && memcmp(e, hdr, 8) == 0;
}

static int ext_ok(const u8 *e)
{
    u8 s = 0;
    for (int i = 0; i < 128; i++) s += e[i];
    return s == 0;
}

/* The EDID of the output the firmware lit: DP/eDP through the AUX channel
 * of the port, HDMI/DVI through the port's GMBUS pin pair. Base block plus
 * the first extension (CEA-861) if there is one. */
int intel_read_edid(igpu *g)
{
    g->edid_len = 0;
    g->edid_src = "none";
    u8 *e = g->edid;
    if (g->out == OUT_DP || g->out == OUT_EDP) {
        int ch = g->port;
        if (g->plat && strcmp(g->plat->name, "Rocket Lake") == 0 && g->port >= 3) ch = 2 + g->port - 3;  /* Rocket Lake: TC1 uses AUX C */
        if (intel_aux_read_dpcd(g, ch, 0, g->dpcd, 16) == 16) g->dpcd_ok = 1;
        for (int tries = 0; tries < 2 && !g->edid_len; tries++)
            if (intel_aux_i2c_read(g, ch, 0x50, 0, e, 128) == 0 && edid_block_ok(e)) {
                g->edid_len = 128;
                g->edid_src = "DP AUX";
                if (e[126] && intel_aux_i2c_read(g, ch, 0x50, 128, e + 128, 128) == 0 && ext_ok(e + 128)) g->edid_len = 256;
            }
    } else if (g->out == OUT_HDMI || g->out == OUT_DVI) {
        g->gmbus_pin = intel_gmbus_pin(g, g->port);
        for (int tries = 0; tries < 2 && !g->edid_len; tries++)
            if (intel_gmbus_read(g, g->gmbus_pin, 0x50, 0, e, 128) == 0 && edid_block_ok(e)) {
                g->edid_len = 128;
                g->edid_src = "GMBUS";
                if (e[126] && intel_gmbus_read(g, g->gmbus_pin, 0x50, 128, e + 128, 128) == 0 && ext_ok(e + 128)) g->edid_len = 256;
            }
    }
    return g->edid_len;
}
