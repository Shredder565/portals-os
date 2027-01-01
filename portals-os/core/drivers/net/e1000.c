/*
 * e1000.c - Intel 8254x (e1000) and 82574L (e1000e) gigabit Ethernet.
 *
 * Tested: 82540EM (QEMU -device e1000; VirtualBox's default card) and
 * 82574L (QEMU -device e1000e). Both use the same legacy descriptor format
 * here: 128 receive buffers of 2 KB and 64 send slots, MAC address from the
 * receive-address registers (loaded from the EEPROM at reset; we read the
 * EEPROM ourselves only if they are empty).
 *
 * Multicast: the stack's groups (IPv6 all-nodes, solicited-node) go into the
 * 4096-bit multicast table array (MTA; hash = bits 47:36 of the address,
 * RCTL.MO = 0); "all multicast" sets RCTL.MPE.
 *
 * Interrupts: MSI on the 82574L; the 82540EM has only legacy INTx (shared,
 * level-triggered: reading ICR acknowledges it and says whether it was us).
 *
 * Not covered: I217/I218/I219 ("e1000e" in Linux, most Intel desktop and
 * laptop chipsets since 2013). They are PCH-integrated: the PHY sits behind
 * an SMBus/MDIO bridge, needs the ULP (ultra low power) exit dance, firmware
 * semaphores shared with the Intel ME (SWFLAG/EXTCNF_CTRL), the MAC address
 * comes from the shared flash (NVM) through a different path, and some
 * steppings need workarounds (K1, PLL). The descriptor rings are the same,
 * so this file is the starting point, but it needs real hardware to test.
 */
#include "netdrv.h"

#define NRX   128
#define NTX   64
#define BUFSZ 2048

#define CTRL   0x0000
#define STATUS 0x0008
#define EERD   0x0014
#define ICR    0x00C0
#define IMS    0x00D0
#define IMC    0x00D8
#define RCTL   0x0100
#define TCTL   0x0400
#define TIPG   0x0410
#define RDBAL  0x2800
#define RDBAH  0x2804
#define RDLEN  0x2808
#define RDH    0x2810
#define RDT    0x2818
#define TDBAL  0x3800
#define TDBAH  0x3804
#define TDLEN  0x3808
#define TDH    0x3810
#define TDT    0x3818
#define MTA    0x5200
#define RAL0   0x5400
#define RAH0   0x5404

typedef struct { u64 addr; u16 len, csum; u8 status, errors; u16 special; } __attribute__((packed)) rx_desc;
typedef struct { u64 addr; u16 len; u8 cso, cmd, status, css; u16 special; } __attribute__((packed)) tx_desc;

typedef struct {
    volatile u8 *regs;
    int is_82574;
    volatile rx_desc *rx; volatile tx_desc *tx;
    u8 *rxbuf, *txbuf; u64 rxbuf_phys, txbuf_phys;
    u32 rx_next, tx_next;
    u64 rx_phys, tx_phys;
} e1000;

static u32 rd(e1000 *e, u32 r) { return ng_rd32(e->regs + r); }
static void wr(e1000 *e, u32 r, u32 v) { ng_wr32(e->regs + r, v); }

static u16 eeprom_read(e1000 *e, u8 addr)
{
    /* 8254x: address in bits 8+, done is bit 4; 82574: address in bits 2+, done is bit 1 */
    u32 shift = e->is_82574 ? 2 : 8, done = e->is_82574 ? 2 : 0x10;
    wr(e, EERD, 1 | (u32)addr << shift);
    for (int i = 0; i < 10000; i++) {
        u32 v = rd(e, EERD);
        if (v & done) return (u16)(v >> 16);
        udelay(5);
    }
    return 0xFFFF;
}

static void e1000_poll(netif *nif)
{
    e1000 *e = nif->drv;
    for (int n = 0; n < NRX && (e->rx[e->rx_next].status & 1); n++) {   /* DD: descriptor done */
        volatile rx_desc *d = &e->rx[e->rx_next];
        if ((d->status & 2) && !d->errors)                                  /* EOP, no errors */
            net_input(nif, e->rxbuf + (u64)e->rx_next * BUFSZ, d->len);
        else nif->rx_dropped++;
        d->status = 0;
        wr(e, RDT, e->rx_next);                                             /* give it back */
        e->rx_next = (e->rx_next + 1) % NRX;
    }
}

static int e1000_tx(netif *nif, const void *frame, int len)
{
    e1000 *e = nif->drv;
    volatile tx_desc *d = &e->tx[e->tx_next];
    if (!(d->status & 1) || len > BUFSZ) return -1;                         /* still sending */
    memcpy(e->txbuf + (u64)e->tx_next * BUFSZ, frame, (size_t)len);
    d->len = (u16)len;
    d->cmd = 0x01 | 0x02 | 0x08;                                            /* EOP, insert FCS, report status */
    d->status = 0;
    e->tx_next = (e->tx_next + 1) % NTX;
    mb();
    wr(e, TDT, e->tx_next);
    return 0;
}

static void e1000_set_rx_filter(netif *nif)
{
    e1000 *e = nif->drv;
    u32 mta[128] = { 0 };
    for (int i = 0; i < nif->mcast_count; i++) {
        u32 h = ((u32)nif->mcast[i][5] << 4 | nif->mcast[i][4] >> 4) & 0xFFF;
        mta[h >> 5] |= 1u << (h & 31);
    }
    for (int i = 0; i < 128; i++) wr(e, MTA + 4 * i, mta[i]);
    u32 rctl = rd(e, RCTL);
    wr(e, RCTL, nif->allmulti ? rctl | (1u << 4) : rctl & ~(1u << 4));      /* MPE: multicast promiscuous */
}

static void e1000_irq(int vector, void *ctx)
{
    e1000 *e = ((netif *)ctx)->drv;
    if (rd(e, ICR)) netdrv_irq(vector, ctx);                                /* reading clears the causes */
}

static void e1000_reset(e1000 *e)
{
    wr(e, IMC, 0xFFFFFFFF);
    wr(e, CTRL, rd(e, CTRL) | (1u << 26));                                  /* reset */
    udelay(10000);
    for (int i = 0; i < 1000 && (rd(e, CTRL) & (1u << 26)); i++) udelay(100);
    wr(e, IMC, 0xFFFFFFFF);
    (void)rd(e, ICR);
    wr(e, CTRL, (rd(e, CTRL) | (1u << 6) | (1u << 5)) & ~((1u << 3) | (1u << 31)));   /* link up, auto speed; no PHY reset */
}

/* Empty rings, receiver and transmitter on. */
static void e1000_rings(e1000 *e)
{
    for (int i = 0; i < 128; i++) wr(e, MTA + 4 * i, 0);
    for (int i = 0; i < NRX; i++) { e->rx[i].addr = e->rxbuf_phys + (u64)i * BUFSZ; e->rx[i].status = 0; }
    for (int i = 0; i < NTX; i++) { e->tx[i].addr = e->txbuf_phys + (u64)i * BUFSZ; e->tx[i].status = 1; }   /* free */
    e->rx_next = e->tx_next = 0;
    wr(e, RDBAL, (u32)e->rx_phys); wr(e, RDBAH, (u32)(e->rx_phys >> 32));
    wr(e, RDLEN, NRX * sizeof(rx_desc));
    wr(e, RDH, 0); wr(e, RDT, NRX - 1);
    wr(e, RCTL, (1u << 1) | (1u << 15) | (1u << 26));                       /* enable, broadcast, strip CRC; 2 KB buffers */
    wr(e, TDBAL, (u32)e->tx_phys); wr(e, TDBAH, (u32)(e->tx_phys >> 32));
    wr(e, TDLEN, NTX * sizeof(tx_desc));
    wr(e, TDH, 0); wr(e, TDT, 0);
    wr(e, TIPG, 10 | 8 << 10 | 6 << 20);
    wr(e, TCTL, (1u << 1) | (1u << 3) | (0x0F << 4) | (0x40 << 12));        /* enable, pad short frames, collision settings */
}
static void e1000_irq_on(e1000 *e) { wr(e, IMS, (1u << 7) | (1u << 4) | (1u << 6) | (1u << 2)); }   /* RX timer, RX min threshold, overrun, link */

static void e1000_pm_stop(netif *nif)
{
    e1000 *e = nif->drv;
    wr(e, IMC, 0xFFFFFFFF);
    wr(e, RCTL, 0); wr(e, TCTL, 0);
    (void)rd(e, ICR);
}
static int e1000_pm_start(netif *nif)
{
    e1000 *e = nif->drv;
    e1000_reset(e);
    wr(e, RAL0, (u32)nif->mac[0] | (u32)nif->mac[1] << 8 | (u32)nif->mac[2] << 16 | (u32)nif->mac[3] << 24);
    wr(e, RAH0, (u32)nif->mac[4] | (u32)nif->mac[5] << 8 | (1u << 31));
    e1000_rings(e);
    if (nif->flags & NETIF_IRQ) e1000_irq_on(e);
    return 0;
}

int e1000_start(pci_dev_t *pci)
{
    if (!pci->bar[0] || (pci->bar_flags[0] & PCI_BAR_IO)) return -1;
    e1000 *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->is_82574 = pci->device_id == 0x10D3;
    pci_enable(pci, 1);
    e->regs = pci_map_regs(pci, 0);
    if (!e->regs) return -1;

    e1000_reset(e);

    netif *nif = netdrv_new_if(e->is_82574 ? "e1000e (82574L)" : "e1000 (82540EM)", e);
    if (!nif) return -1;
    u32 ral = rd(e, RAL0), rah = rd(e, RAH0);
    if (rah & (1u << 31)) {
        for (int i = 0; i < 4; i++) nif->mac[i] = (u8)(ral >> (8 * i));
        nif->mac[4] = (u8)rah; nif->mac[5] = (u8)(rah >> 8);
    } else {
        for (int i = 0; i < 3; i++) { u16 w = eeprom_read(e, (u8)i); nif->mac[2 * i] = (u8)w; nif->mac[2 * i + 1] = (u8)(w >> 8); }
        wr(e, RAL0, (u32)nif->mac[0] | (u32)nif->mac[1] << 8 | (u32)nif->mac[2] << 16 | (u32)nif->mac[3] << 24);
        wr(e, RAH0, (u32)nif->mac[4] | (u32)nif->mac[5] << 8 | (1u << 31));
    }

    e->rx = ng_dma_alloc(NRX * sizeof(rx_desc), &e->rx_phys);
    e->tx = ng_dma_alloc(NTX * sizeof(tx_desc), &e->tx_phys);
    e->rxbuf = ng_dma_alloc((size_t)NRX * BUFSZ, &e->rxbuf_phys);
    e->txbuf = ng_dma_alloc((size_t)NTX * BUFSZ, &e->txbuf_phys);
    if (!e->rx || !e->tx || !e->rxbuf || !e->txbuf) return -1;
    e1000_rings(e);

    nif->tx = e1000_tx;
    nif->poll = e1000_poll;
    nif->set_rx_filter = e1000_set_rx_filter;
    if (ng_irq_pci(pci, e1000_irq, nif, 0)) {                               /* MSI or INTx; never MSI-X here */
        nif->flags |= NETIF_IRQ;
        e1000_irq_on(e);
    }
    kprintf("[net] %s: link %s\n", nif->name, (rd(e, STATUS) & 2) ? "up" : "down (yet)");
    pci->driver_data = nif;
    netdrv_pm(nif, pci, e1000_pm_stop, e1000_pm_start);
    netdrv_register(nif);
    return 0;
}
