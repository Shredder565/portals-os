/*
 * rtl8139.c - Realtek RTL8139 (QEMU -device rtl8139; old PCs). Polled.
 *
 * Multicast: the stack's groups go into the 64-bit hash filter MAR0-7
 * (bit = top 6 bits of the big-endian Ethernet CRC of the address).
 *
 * Receives into one 8 KB ring (+1.5 KB slack: with WRAP set the card may
 * write a frame past the end); sends through its 4 fixed send slots.
 * The card takes 32-bit DMA addresses only: kapi's page_alloc gives memory
 * below 4 GB.
 */
#include "netdrv.h"

#define RXSZ 8192
#define TXSZ 2048

typedef struct {
    u16 io;
    u8 *rx; u64 rx_phys;
    u8 *tx; u64 tx_phys;
    u32 rx_off, tx_next;
} rtl;

static void rtl_poll(netif *nif)
{
    rtl *r = nif->drv;
    for (int n = 0; n < 64 && !(inb(r->io + 0x37) & 1); n++) {     /* CR.BUFE: ring empty */
        u8 *p = r->rx + r->rx_off;
        u16 status = (u16)(p[0] | p[1] << 8), len = (u16)(p[2] | p[3] << 8);
        if (!(status & 1) || len < 64 || len > 1522) {             /* bad: reset the receiver */
            outb(r->io + 0x37, 0x04);
            outb(r->io + 0x37, 0x0C);
            r->rx_off = 0;
            outl(r->io + 0x30, (u32)r->rx_phys);
            return;
        }
        net_input(nif, p + 4, len - 4);                            /* without the CRC */
        r->rx_off = (r->rx_off + len + 4 + 3) & ~3u;
        r->rx_off %= RXSZ;
        outw(r->io + 0x38, (u16)(r->rx_off - 16));                 /* CAPR */
    }
}

static int rtl_tx(netif *nif, const void *frame, int len)
{
    rtl *r = nif->drv;
    u32 i = r->tx_next;
    u32 tsd = inl(r->io + 0x10 + 4 * i);
    if (!(tsd & (1u << 13)) || len > TXSZ) return -1;             /* OWN clear: still sending */
    memcpy(r->tx + i * TXSZ, frame, (size_t)len);
    outl(r->io + 0x20 + 4 * i, (u32)(r->tx_phys + i * TXSZ));
    outl(r->io + 0x10 + 4 * i, (u32)len);                          /* starts the send */
    r->tx_next = (i + 1) % 4;
    return 0;
}

static u32 ether_crc(const u8 *p, int len)              /* as Linux ether_crc */
{
    u32 crc = 0xFFFFFFFF;
    while (len--) {
        u8 b = *p++;
        for (int k = 0; k < 8; k++, b >>= 1) crc = (crc << 1) ^ (((crc >> 31) ^ (b & 1)) ? 0x04C11DB7u : 0);
    }
    return crc;
}

static void rtl_set_rx_filter(netif *nif)
{
    rtl *r = nif->drv;
    u8 mar[8] = { 0 };
    for (int i = 0; i < nif->mcast_count; i++) {
        u32 bit = ether_crc(nif->mcast[i], 6) >> 26;
        mar[bit >> 3] |= (u8)(1 << (bit & 7));
    }
    for (int i = 0; i < 8; i++) outb((u16)(r->io + 0x08 + i), nif->allmulti ? 0xFF : mar[i]);
}

static void rtl_irq(int vector, void *ctx)
{
    rtl *r = ((netif *)ctx)->drv;
    u16 isr = inw(r->io + 0x3E);
    if (!isr) return;                                              /* shared line: not us */
    outw(r->io + 0x3E, isr);                                       /* acknowledge */
    netdrv_irq(vector, ctx);
}

static void rtl_hw_start(rtl *r)
{
    r->rx_off = r->tx_next = 0;
    outb(r->io + 0x52, 0);                                         /* CONFIG1: power on */
    outb(r->io + 0x37, 0x10);                                      /* reset */
    for (int i = 0; i < 100000 && (inb(r->io + 0x37) & 0x10); i++) udelay(1);
    outl(r->io + 0x30, (u32)r->rx_phys);
    outw(r->io + 0x3C, 0);                                         /* interrupts: off until registered */
    outl(r->io + 0x44, 0x0E | (1u << 7));                          /* broadcast, multicast (MAR filter), our MAC; WRAP */
    for (int i = 0; i < 8; i++) outb((u16)(r->io + 0x08 + i), 0);   /* no multicast group until the stack says */
    outl(r->io + 0x40, 0x03000700);                                /* TCR: standard IFG, max DMA burst */
    outb(r->io + 0x37, 0x0C);                                      /* receiver + transmitter on */
}
static void rtl_irq_on(rtl *r) { outw(r->io + 0x3C, 0x0001 | 0x0010); }   /* receive OK, receive overflow */

static void rtl_pm_stop(netif *nif) { rtl *r = nif->drv; outw(r->io + 0x3C, 0); outb(r->io + 0x37, 0); }
static int rtl_pm_start(netif *nif)
{
    rtl *r = nif->drv;
    rtl_hw_start(r);
    if (nif->flags & NETIF_IRQ) rtl_irq_on(r);
    return 0;
}

int rtl8139_start(pci_dev_t *pci)
{
    if (!(pci->bar_flags[0] & PCI_BAR_IO)) return -1;
    rtl *r = kzalloc(sizeof *r);
    if (!r) return -1;
    r->io = (u16)pci->bar[0];
    pci_enable(pci, 1);
    r->rx = ng_dma_alloc(RXSZ + 16 + 1536, &r->rx_phys);
    r->tx = ng_dma_alloc(4 * TXSZ, &r->tx_phys);
    if (!r->rx || !r->tx || (r->rx_phys >> 32) || (r->tx_phys >> 32)) return -1;
    rtl_hw_start(r);

    netif *nif = netdrv_new_if("rtl8139", r);
    if (!nif) return -1;
    for (int i = 0; i < 6; i++) nif->mac[i] = inb(r->io + i);
    nif->tx = rtl_tx;
    nif->poll = rtl_poll;
    nif->set_rx_filter = rtl_set_rx_filter;
    if (ng_irq_pci(pci, rtl_irq, nif, 0)) {
        nif->flags |= NETIF_IRQ;
        rtl_irq_on(r);
    }
    pci->driver_data = nif;
    netdrv_pm(nif, pci, rtl_pm_stop, rtl_pm_start);
    netdrv_register(nif);
    return 0;
}
