/*
 * dw_i2c.c - Synopsys DesignWare I2C master (Intel LPSS: Haswell-ULT to
 * Meteor Lake, Bay Trail / Apollo Lake; AMD FCH), polled.
 *
 * A transfer: with the controller disabled, write the target address
 * (IC_TAR), enable, then push one entry per byte into the transmit FIFO
 * through IC_DATA_CMD - the data byte for a write, or the READ bit for a
 * byte to receive - with RESTART on the first byte of every message after
 * the first and STOP on the very last byte. The controller generates START
 * when the FIFO gets its first entry. Received bytes are drained from the
 * receive FIFO as they come; we never have more reads outstanding than the
 * receive FIFO can hold. A NACK (no device, or it refuses) raises TX_ABRT:
 * IC_TX_ABRT_SOURCE says why, the controller flushes its FIFO and sends STOP.
 *
 * No interrupts: transfers are short (a touchpad report is ~30 bytes, under
 * a millisecond at 400 kHz) and done from driver threads; we poll IC_STATUS
 * with a timeout. Timing: the SCL high/low counts the firmware programmed
 * (or handed over in the ACPI SSCN/FMCN methods) are kept; if there are
 * none they are computed from the input clock for 100 or 400 kHz.
 *
 * The register access goes through rd/wr hooks, so tests/input runs this
 * file on the host against a register-level model of the controller.
 */
#define I2C_IMPL
#include "dw_i2c.h"

static u32 rd(dw_i2c *d, u32 off) { return d->rd ? d->rd(d, off) : *(volatile u32 *)(d->base + off); }
static void wr(dw_i2c *d, u32 off, u32 v) { if (d->wr) d->wr(d, off, v); else *(volatile u32 *)(d->base + off) = v; }

static int set_enable(dw_i2c *d, int on)
{
    wr(d, DW_IC_ENABLE, on ? 1 : 0);
    for (int i = 0; i < 1000; i++) {
        if ((rd(d, DW_IC_ENABLE_STATUS) & 1) == (u32)(on ? 1 : 0)) return 0;
        udelay(25);
    }
    return I2C_E_TIMEOUT;
}

static int dw_xfer(i2c_bus *bus, i2c_msg *msgs, int n)
{
    dw_i2c *d = bus->priv;
    int ret = 0;
    u64 deadline = tick_ms() + (d->timeout_ms ? d->timeout_ms : 200);
    /* wait for a free bus, then address the target */
    while ((rd(d, DW_IC_STATUS) & DW_STAT_MST_ACT)) { if (tick_ms() > deadline) return I2C_E_BUS; udelay(50); }
    if (set_enable(d, 0)) return I2C_E_TIMEOUT;
    u32 con = DW_CON_MASTER | DW_CON_SLAVE_DIS | DW_CON_RESTART_EN | (bus->speed_hz > 100000 ? DW_CON_SPEED_FAST : DW_CON_SPEED_STD);
    if (msgs[0].addr > 0x7F) con |= DW_CON_10BIT;
    wr(d, DW_IC_CON, con);
    wr(d, DW_IC_TAR, msgs[0].addr | (msgs[0].addr > 0x7F ? 0x1000 : 0));
    wr(d, DW_IC_INTR_MASK, 0);
    if (set_enable(d, 1)) return I2C_E_TIMEOUT;
    rd(d, DW_IC_CLR_INTR);

    u32 outstanding = 0;                                       /* reads queued, bytes not yet taken */
    for (int m = 0; m < n && !ret; m++) {
        i2c_msg *g = &msgs[m];
        if (g->addr != msgs[0].addr) { ret = I2C_E_ARG; break; }          /* one target per transfer */
        u32 sent = 0, got = 0;
        int rdm = g->flags & I2C_M_RD;
        while ((sent < g->len || (rdm && got < g->len)) && !ret) {
            u32 raw = rd(d, DW_IC_RAW_INTR_STAT);
            if (raw & DW_INT_TX_ABRT) { ret = I2C_E_NACK; break; }
            int progress = 0;
            /* take what arrived */
            while (rdm && got < g->len && (rd(d, DW_IC_STATUS) & DW_STAT_RFNE)) {
                g->buf[got++] = (u8)rd(d, DW_IC_DATA_CMD);
                outstanding--;
                progress = 1;
            }
            /* queue the next byte */
            if (sent < g->len && (rd(d, DW_IC_STATUS) & DW_STAT_TFNF) && (!rdm || outstanding < d->rx_depth)) {
                u32 cmd = rdm ? DW_CMD_READ : g->buf[sent];
                if (sent == 0 && m > 0) cmd |= DW_CMD_RESTART;
                if (sent == (u32)g->len - 1 && m == n - 1) cmd |= DW_CMD_STOP;
                wr(d, DW_IC_DATA_CMD, cmd);
                sent++;
                if (rdm) outstanding++;
                progress = 1;
            }
            if (!progress) {
                if (tick_ms() > deadline) { ret = I2C_E_TIMEOUT; break; }
                udelay(20);
            }
        }
    }
    /* the transmit FIFO must drain and STOP go out */
    while (!ret) {
        u32 raw = rd(d, DW_IC_RAW_INTR_STAT);
        if (raw & DW_INT_TX_ABRT) { ret = I2C_E_NACK; break; }
        u32 st = rd(d, DW_IC_STATUS);
        if ((st & DW_STAT_TFE) && !(st & DW_STAT_MST_ACT)) break;
        if (tick_ms() > deadline) { ret = I2C_E_TIMEOUT; break; }
        udelay(20);
    }
    if (ret == I2C_E_NACK) {
        d->last_abort = rd(d, DW_IC_TX_ABRT_SOURCE);
        if (d->last_abort & 0x1000) ret = I2C_E_BUS;           /* arbitration lost */
        rd(d, DW_IC_CLR_TX_ABRT);
    }
    rd(d, DW_IC_CLR_INTR);
    if (ret) set_enable(d, 0);                                 /* flushes both FIFOs */
    return ret;
}

int dw_i2c_init(dw_i2c *d)
{
    if (d->resets_off && (rd(d, (u32)d->resets_off) & 3) != 3) {    /* LPSS: release the block from reset (never assert it: the firmware may use the bus) */
        wr(d, (u32)d->resets_off, rd(d, (u32)d->resets_off) | 3);
        udelay(50);
    }
    if (rd(d, DW_IC_COMP_TYPE) != DW_COMP_TYPE_VALUE) return -1;
    d->version = rd(d, DW_IC_COMP_VERSION);
    u32 p1 = rd(d, DW_IC_COMP_PARAM_1);
    d->tx_depth = ((p1 >> 16) & 0xFF) + 1; d->rx_depth = ((p1 >> 8) & 0xFF) + 1;
    if (d->rx_depth < 2 || d->rx_depth > 256) d->rx_depth = 16;
    if (set_enable(d, 0)) return -1;
    if (!d->clk_hz) d->clk_hz = 133000000;
    if (!d->bus.speed_hz) d->bus.speed_hz = 400000;
    /* SCL timing: given (ACPI) > left by the firmware > computed (I2C spec minimum high/low times plus margin) */
    u32 ss_h = d->ss_hcnt ? d->ss_hcnt : rd(d, DW_IC_SS_SCL_HCNT), ss_l = d->ss_lcnt ? d->ss_lcnt : rd(d, DW_IC_SS_SCL_LCNT);
    u32 fs_h = d->fs_hcnt ? d->fs_hcnt : rd(d, DW_IC_FS_SCL_HCNT), fs_l = d->fs_lcnt ? d->fs_lcnt : rd(d, DW_IC_FS_SCL_LCNT);
    u32 khz = d->clk_hz / 1000;
    if (ss_h < 8 || ss_l < 8) { ss_h = khz * 4000 / 1000000 + 1; ss_l = khz * 4700 / 1000000 + 1; }
    if (fs_h < 8 || fs_l < 8) { fs_h = khz * 600 / 1000000 + 1; fs_l = khz * 1300 / 1000000 + 1; }
    wr(d, DW_IC_SS_SCL_HCNT, ss_h); wr(d, DW_IC_SS_SCL_LCNT, ss_l);
    wr(d, DW_IC_FS_SCL_HCNT, fs_h); wr(d, DW_IC_FS_SCL_LCNT, fs_l);
    d->ss_hcnt = ss_h; d->ss_lcnt = ss_l; d->fs_hcnt = fs_h; d->fs_lcnt = fs_l;
    if (d->sda_hold) wr(d, DW_IC_SDA_HOLD, d->sda_hold);
    else if (d->version >= 0x3131312A && !rd(d, DW_IC_SDA_HOLD)) wr(d, DW_IC_SDA_HOLD, khz * 300 / 1000000 + 1);   /* 300 ns */
    wr(d, DW_IC_INTR_MASK, 0);
    wr(d, DW_IC_RX_TL, 0); wr(d, DW_IC_TX_TL, d->tx_depth / 2);
    wr(d, DW_IC_CON, DW_CON_MASTER | DW_CON_SLAVE_DIS | DW_CON_RESTART_EN | (d->bus.speed_hz > 100000 ? DW_CON_SPEED_FAST : DW_CON_SPEED_STD));
    d->bus.xfer = dw_xfer;
    d->bus.priv = d;
    return i2c_register(&d->bus) < 0 ? -1 : 0;
}
