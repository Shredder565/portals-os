/*
 * rtl8125.c - Realtek RTL8125 (2.5 Gbit/s) and RTL8126 (5 Gbit/s) Ethernet: most desktop boards and many laptops since 2020.
 *
 * QEMU has no such chip; the driver was written against a model of it (tests/net/test_rtl8125.c). Which registers there are and the
 * values of the undocumented "MAC OCP" ones are what Linux's r8169 driver uses; the code is ours.
 *
 * The descriptors are those of the RTL8168: a ring of 16-byte entries each way, OWN = the chip's. Different from it: 32-bit
 * interrupt mask and status, another doorbell, and a second register space (MAC OCP) behind an address/data register; the PHY's
 * registers are behind a second one. One queue, no offloads. The PHY keeps the settings of its own start (and the firmware's).
 */
#include "netdrv.h"

#define NRX   256
#define NTX   64
#define BUFSZ 2048
#define OWN   (1u << 31)
#define EOR   (1u << 30)
#define FS    (1u << 29)
#define LS    (1u << 28)
#define RXRES (1u << 21)                /* receive error */

enum {
    R_MAC = 0x00, R_MAR = 0x08, R_TXDESC = 0x20, R_INT_CFG0 = 0x34, R_CMD = 0x37, R_IMR = 0x38, R_ISR = 0x3C, R_TXCFG = 0x40, R_RXCFG = 0x44,
    R_LOCK = 0x50, R_CFG1 = 0x52, R_CFG2 = 0x53, R_CFG3 = 0x54, R_CFG5 = 0x56, R_PHYSTAT = 0x6C, R_INT_CFG1 = 0x7A, R_TXPOLL = 0x90,
    R_MACOCP = 0xB0, R_PHYOCP = 0xB8, R_MCU = 0xD3, R_RMS = 0xDA, R_CPLUS = 0xE0, R_RXDESC = 0xE4, R_MISC = 0xF0, R_MACBAK = 0x19E0
};
#define CMD_RX     0x08
#define CMD_TX     0x04
#define CMD_RESET  0x10
#define CMD_STOP   0x80
#define MCU_OOB    0x80                 /* "out of band": the chip keeps frames for its sleep mode */
#define MCU_EMPTY  0x30
#define MCU_READY  0x02
#define RXDV_GATE  (1u << 19)           /* MISC: nothing comes in from the PHY */
#define INTS       (0x01u | 0x02u | 0x04u | 0x08u | 0x20u)      /* RX ok, error, TX ok, error, link change */

typedef struct { volatile u32 opts1, opts2; volatile u64 addr; } desc;
typedef struct {
    volatile u8 *regs;
    desc *rx, *tx;
    u8 *rxbuf, *txbuf; u64 rxbuf_phys, txbuf_phys;
    u32 rx_next, tx_next, ver;
    u64 rx_phys, tx_phys;
    int up;
    const char *name;
} rtl25;

static int mac_wait(volatile u8 *p, u8 mask, u8 want)            /* up to 4 ms */
{
    for (int i = 0; i < 42; i++) { if ((ng_rd8(p) & mask) == want) return 0; udelay(100); }
    return -1;
}
static void ocp_wr(rtl25 *r, u32 reg, u32 v) { ng_wr32(r->regs + R_MACOCP, 1u << 31 | reg << 15 | v); }
static u32  ocp_rd(rtl25 *r, u32 reg) { ng_wr32(r->regs + R_MACOCP, reg << 15); return ng_rd32(r->regs + R_MACOCP) & 0xFFFF; }
static void ocp_mod(rtl25 *r, u32 reg, u32 clear, u32 set) { ocp_wr(r, reg, (ocp_rd(r, reg) & ~clear) | set); }

static int phy_wait(rtl25 *r, u32 busy)                          /* bit 31: 0 when a write is done, 1 when read data is there */
{
    for (int i = 0; i < 40; i++) { if ((ng_rd32(r->regs + R_PHYOCP) & (1u << 31)) == busy) return 0; udelay(25); }
    return -1;
}
static void phy_wr(rtl25 *r, u32 reg, u32 v) { ng_wr32(r->regs + R_PHYOCP, 1u << 31 | reg << 15 | v); phy_wait(r, 0); }
static int  phy_rd(rtl25 *r, u32 reg)
{
    ng_wr32(r->regs + R_PHYOCP, reg << 15);
    return phy_wait(r, 1u << 31) ? -1 : (int)(ng_rd32(r->regs + R_PHYOCP) & 0xFFFF);
}

static void r25_poll(netif *nif)
{
    rtl25 *r = nif->drv;
    for (int n = 0; n < NRX && !(r->rx[r->rx_next].opts1 & OWN); n++) {
        desc *d = &r->rx[r->rx_next];
        u32 st = d->opts1;
        int len = (int)(st & 0x3FFF) - 4;                            /* without the checksum at the end */
        mb();
        if ((st & FS) && (st & LS) && !(st & RXRES) && len >= 14 && len <= BUFSZ) net_input(nif, r->rxbuf + (u64)r->rx_next * BUFSZ, len);
        d->opts2 = 0;
        mb();
        d->opts1 = OWN | (r->rx_next == NRX - 1 ? EOR : 0) | BUFSZ;
        r->rx_next = (r->rx_next + 1) % NRX;
    }
    int up = (ng_rd8(r->regs + R_PHYSTAT) & 2) != 0;
    if (up != r->up) {
        r->up = up;
        kprintf("[net] %s: cable %s\n", nif->name, up ? "connected" : "not connected");
        if (up && !dhcp_bound(nif)) dhcp_start(nif);                 /* now somebody can answer */
    }
}

static int r25_tx(netif *nif, const void *frame, int len)
{
    rtl25 *r = nif->drv;
    desc *d = &r->tx[r->tx_next];
    if ((d->opts1 & OWN) || len < 14 || len > BUFSZ) return -1;
    u8 *b = r->txbuf + (u64)r->tx_next * BUFSZ;
    memcpy(b, frame, (size_t)len);
    if (len < 60) { memset(b + len, 0, (size_t)(60 - len)); len = 60; }
    d->opts2 = 0;
    mb();
    d->opts1 = OWN | FS | LS | (r->tx_next == NTX - 1 ? EOR : 0) | (u32)len;
    r->tx_next = (r->tx_next + 1) % NTX;
    mb();
    ng_wr16(r->regs + R_TXPOLL, 1);
    return 0;
}

static void r25_irq(int vector, void *ctx)
{
    rtl25 *r = ((netif *)ctx)->drv;
    u32 isr = ng_rd32(r->regs + R_ISR);
    if (!(isr & INTS) || isr == 0xFFFFFFFF) return;                  /* not us */
    ng_wr32(r->regs + R_ISR, isr);
    netdrv_irq(vector, ctx);
}

static void r25_stop(rtl25 *r)
{
    volatile u8 *g = r->regs;
    ng_wr32(g + R_IMR, 0);
    ng_wr32(g + R_ISR, 0xFFFFFFFF);
    ng_wr32(g + R_RXCFG, ng_rd32(g + R_RXCFG) & ~0x3Fu);             /* accept nothing */
    ng_wr32(g + R_MISC, ng_rd32(g + R_MISC) | RXDV_GATE);
    udelay(2000);
    if (r->ver != 0x609) ng_wr8(g + R_CMD, ng_rd8(g + R_CMD) | CMD_STOP);
    mac_wait(g + R_MCU, MCU_EMPTY, MCU_EMPTY);
    ng_wr8(g + R_CMD, CMD_RESET);
    for (int i = 0; i < 100 && (ng_rd8(g + R_CMD) & CMD_RESET); i++) udelay(100);
}

/* After a reset and after S3. */
static int r25_hw_start(rtl25 *r)
{
    volatile u8 *g = r->regs;
    int is26 = r->ver == 0x649 || r->ver == 0x64A, isA = r->ver == 0x609;
    for (int i = 0; i < NRX; i++) {
        r->rx[i].addr = r->rxbuf_phys + (u64)i * BUFSZ;
        r->rx[i].opts2 = 0;
        r->rx[i].opts1 = OWN | (i == NRX - 1 ? EOR : 0) | BUFSZ;
    }
    for (int i = 0; i < NTX; i++) { r->tx[i].addr = r->txbuf_phys + (u64)i * BUFSZ; r->tx[i].opts1 = i == NTX - 1 ? EOR : 0; }
    r->rx_next = r->tx_next = 0;

    r25_stop(r);
    if (ng_rd8(g + R_CMD) & CMD_RESET) return -1;
    /* out of the firmware's sleep mode */
    ng_wr8(g + R_MCU, ng_rd8(g + R_MCU) & (u8)~MCU_OOB);
    ocp_mod(r, 0xE8DE, 1u << 14, 0);
    mac_wait(g + R_MCU, MCU_READY, MCU_READY);
    ocp_wr(r, 0xC0AA, 0x07D0); ocp_wr(r, 0xC0A6, 0x0150); ocp_wr(r, 0xC01E, 0x5555);
    mac_wait(g + R_MCU, MCU_READY, MCU_READY);

    ng_wr8(g + R_LOCK, 0xC0);                                        /* unlock the configuration registers */
    /* no ASPM: power saving of the PCIe link makes many boards lose the card */
    ocp_mod(r, 0xE092, 0x00FF, 0);
    if (is26) ng_wr8(g + R_INT_CFG0, 0);
    else ng_wr8(g + R_CFG2, ng_rd8(g + R_CFG2) & 0x7F);
    ng_wr8(g + R_CFG5, ng_rd8(g + R_CFG5) & 0xFE);
    ng_wr16(g + R_CPLUS, ng_rd16(g + R_CPLUS) & (u16)~0x0060);       /* no VLAN stripping, no checksum bits */

    ng_wr8(g + R_INT_CFG0, 0);                                       /* interrupts the old way: one mask, one status */
    for (u32 o = 0xA00; o < (isA ? 0xB00u : 0xA80u); o += 4) ng_wr32(g + o, 0);      /* and at once */
    if (!isA) ng_wr16(g + R_INT_CFG1, 0);

    ng_wr8(g + R_CFG3, ng_rd8(g + R_CFG3) & 0xFD);                   /* never "ready for L2/L3" */
    ng_wr16(g + 0x382, 0x221B);
    ng_wr8(g + 0x4500, 0); ng_wr16(g + 0x4800, 0);                   /* one receive queue */
    ocp_mod(r, 0xD40A, 0x0010, 0);
    ng_wr8(g + R_CFG1, ng_rd8(g + R_CFG1) & 0xEF);
    ocp_wr(r, 0xC140, 0xFFFF); ocp_wr(r, 0xC142, 0xFFFF);
    if (is26) ng_wr8(g + 0xD8, ng_rd8(g + 0xD8) & 0xFD);
    const struct { u16 reg, clear, set; } t[] = {
        { 0xD3E2, 0x0FFF, 0x03A9 }, { 0xD3E4, 0x00FF, 0 }, { 0xE860, 0, 0x0080 },
        { 0xEB58, 0x0001, 0 },                                       /* the descriptors above, not the newer ones */
        { 0xE614, 0x0700, is26 ? 0x0400 : isA ? 0x0300 : 0x0200 }, { 0xE63E, 0x0C30, is26 || isA ? 0x0020 : 0 },
        { 0xC0B4, 0, 0x000C }, { 0xEB6A, 0x00FF, 0x0033 }, { 0xEB50, 0x03E0, 0x0040 }, { 0xE056, 0x00F0, 0x0030 },
        { 0xE040, 0x1000, 0 }, { 0xEA1C, 0x0003, 0x0001 }, { 0xEA1C, is26 ? 0x0300 : 0x0004, 0 }, { 0xE0C0, 0x4F0F, 0x4403 },
        { 0xE052, 0x0080, 0x0068 }, { 0xD430, 0x0FFF, 0x047F }, { 0xEA1C, 0x0004, 0 }, { 0xEB54, 0, 0x0001 } };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) ocp_mod(r, t[i].reg, t[i].clear, t[i].set);
    udelay(1);
    ocp_mod(r, 0xEB54, 0x0001, 0);
    ng_wr16(g + 0x1880, ng_rd16(g + 0x1880) & (u16)~0x0030);
    ocp_wr(r, 0xE098, 0xC302);
    for (int i = 0; i < 10 && (ocp_rd(r, 0xE00E) & (1u << 13)); i++) udelay(1000);
    ocp_mod(r, 0xE040, 0, 0x0003);                                   /* the two ends may doze between frames (EEE) */
    if (isA) ocp_mod(r, 0xEB62, 0, 0x0006);

    ng_wr16(g + R_RMS, BUFSZ - 1);                                   /* biggest frame */
    ng_wr32(g + R_TXDESC + 4, (u32)(r->tx_phys >> 32)); ng_wr32(g + R_TXDESC, (u32)r->tx_phys);
    ng_wr32(g + R_RXDESC + 4, (u32)(r->rx_phys >> 32)); ng_wr32(g + R_RXDESC, (u32)r->rx_phys);
    ng_wr8(g + R_LOCK, 0);
    ng_wr32(g + R_MISC, ng_rd32(g + R_MISC) & ~RXDV_GATE);
    ng_rd8(g + R_CMD);
    ng_wr8(g + R_CMD, CMD_TX | CMD_RX);
    ng_wr32(g + R_TXCFG, 3u << 24 | 7u << 8 | 1u << 7);              /* gap between frames, DMA burst, automatic FIFO */
    ng_wr32(g + R_MAR, 0xFFFFFFFF); ng_wr32(g + R_MAR + 4, 0xFFFFFFFF);      /* all multicast */
    ng_wr32(g + R_RXCFG, 8u << 27 | (isA ? 0 : 1u << 11) | 7u << 8 | 0x0E);  /* us, multicast, broadcast */
    return 0;
}

/* The firmware may have switched the PHY off, or to a slow speed to save power while "off". */
static void r25_phy_start(rtl25 *r)
{
    int ctl = phy_rd(r, 0xA400), adv = phy_rd(r, 0xA408), g1 = phy_rd(r, 0xA412), g2 = phy_rd(r, 0xA5D4);
    if (ctl < 0 || adv < 0 || g1 < 0 || g2 < 0) { kprintf("[net] %s: its PHY does not answer\n", r->name); return; }
    int adv2 = adv | 0x0DE1, g1b = g1 | 0x0200, g2b = g2 | 0x0080 | (r->ver == 0x649 || r->ver == 0x64A ? 0x0100 : 0);
    if (!(ctl & 0x0C00) && (ctl & 0x1000) && adv2 == adv && g1b == g1 && g2b == g2) return;     /* on, and offers every speed */
    phy_wr(r, 0xA408, (u32)adv2); phy_wr(r, 0xA412, (u32)g1b); phy_wr(r, 0xA5D4, (u32)g2b);
    phy_wr(r, 0xA400, 0x1200);                                       /* power on, negotiate the speed again: 2-4 s */
}

static void r25_pm_stop(netif *nif) { r25_stop(nif->drv); }
static int r25_pm_start(netif *nif)
{
    rtl25 *r = nif->drv;
    if (r25_hw_start(r)) return -1;
    r25_phy_start(r);
    if (nif->flags & NETIF_IRQ) ng_wr32(r->regs + R_IMR, INTS);
    return 0;
}

int rtl8125_start(pci_dev_t *pci)
{
    int bar = -1;
    for (int i = 0; i < 6 && bar < 0; i++) if (pci->bar[i] && !(pci->bar_flags[i] & PCI_BAR_IO) && pci->bar_size[i] >= 0x8000) bar = i;     /* BAR2 */
    if (bar < 0) return -1;
    rtl25 *r = kzalloc(sizeof *r);
    if (!r) return -1;
    pci_enable(pci, 1);
    r->regs = pci_map_regs(pci, bar);
    if (!r->regs) { kfree(r); return -1; }
    r->ver = ng_rd32(r->regs + R_TXCFG) >> 20 & 0x7CF;
    r->name = r->ver == 0x609 ? "rtl8125a" : r->ver == 0x641 ? "rtl8125b" : r->ver == 0x649 || r->ver == 0x64A ? "rtl8126a" : "rtl8125";
    r->rx = ng_dma_alloc(NRX * sizeof(desc), &r->rx_phys);
    r->tx = ng_dma_alloc(NTX * sizeof(desc), &r->tx_phys);
    r->rxbuf = ng_dma_alloc((size_t)NRX * BUFSZ, &r->rxbuf_phys);
    r->txbuf = ng_dma_alloc((size_t)NTX * BUFSZ, &r->txbuf_phys);
    if (!r->rx || !r->tx || !r->rxbuf || !r->txbuf) return -1;
    if (r25_hw_start(r)) { kprintf("[net] %s (%03x): it does not leave reset\n", r->name, r->ver); kfree(r); return -1; }

    netif *nif = netdrv_new_if(r->name, r);
    if (!nif) return -1;
    u32 lo = ng_rd32(r->regs + R_MACBAK), hi = ng_rd32(r->regs + R_MACBAK + 4);
    if ((!lo && !(hi & 0xFFFF)) || (lo & 1) || lo == 0xFFFFFFFF) { lo = ng_rd32(r->regs + R_MAC); hi = ng_rd32(r->regs + R_MAC + 4); }
    for (int i = 0; i < 6; i++) nif->mac[i] = (u8)(i < 4 ? lo >> (8 * i) : hi >> (8 * (i - 4)));
    ng_wr8(r->regs + R_LOCK, 0xC0);
    ng_wr32(r->regs + R_MAC + 4, hi & 0xFFFF); ng_rd32(r->regs + R_MAC + 4);
    ng_wr32(r->regs + R_MAC, lo); ng_rd32(r->regs + R_MAC);
    ng_wr8(r->regs + R_LOCK, 0);
    r25_phy_start(r);
    nif->tx = r25_tx;
    nif->poll = r25_poll;
    if (ng_irq_pci(pci, r25_irq, nif, 0)) {
        nif->flags |= NETIF_IRQ;
        ng_wr32(r->regs + R_IMR, INTS);
    }
    r->up = (ng_rd8(r->regs + R_PHYSTAT) & 2) != 0;
    kprintf("[net] %s: %s (version %03x), cable %s\n", nif->name, r->name, r->ver, r->up ? "connected" : "not connected (yet)");
    pci->driver_data = nif;
    netdrv_pm(nif, pci, r25_pm_stop, r25_pm_start);
    netdrv_register(nif);
    return 0;
}
