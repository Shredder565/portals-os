/*
 * netdrv.c - the "net" KAPI driver: brings up the stack (init) and claims
 * the network cards we know (probe).
 */
#include "netdrv.h"
#include "../../net/sock_sys.h"

static const struct { u16 vendor, device; const char *name; int (*start)(pci_dev_t *); } ids[] = {
    { 0x1AF4, 0x1000, "virtio-net (transitional)", virtio_net_start },
    { 0x1AF4, 0x1041, "virtio-net", virtio_net_start },
    { 0x8086, 0x100E, "Intel 82540EM (e1000)", e1000_start },       /* QEMU -device e1000, VirtualBox */
    { 0x8086, 0x100F, "Intel 82545EM (e1000)", e1000_start },       /* VMware */
    { 0x8086, 0x10D3, "Intel 82574L (e1000e)", e1000_start },       /* QEMU -device e1000e */
    { 0x10EC, 0x8139, "Realtek RTL8139", rtl8139_start },
    { 0x10EC, 0x8168, "Realtek RTL8168/8111 (untested)", rtl8168_start },
    { 0x10EC, 0x8161, "Realtek RTL8168 (untested)", rtl8168_start },
    { 0x10EC, 0x8125, "Realtek RTL8125 (2.5 Gbit/s)", rtl8125_start },
    { 0x10EC, 0x3000, "Realtek RTL8125, Killer E3000 (2.5 Gbit/s)", rtl8125_start },
    { 0x10EC, 0x8126, "Realtek RTL8126 (5 Gbit/s)", rtl8125_start },
};

static int if_count;

netif *netdrv_new_if(const char *driver, void *drv)
{
    netif *n = kmalloc(sizeof *n);
    if (!n) return NULL;
    memset(n, 0, sizeof *n);
    fmt_snprintf(n->name, sizeof n->name, "eth%d", if_count++);
    n->driver = driver;
    n->drv = drv;
    n->mtu = 1500;
    return n;
}

void netdrv_register(netif *n)
{
    kprintf("[net] %s: %s, MAC %02x:%02x:%02x:%02x:%02x:%02x, %s\n", n->name, n->driver,
            n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5],
            n->flags & NETIF_IRQ ? "interrupts" : "polled");
    NET_LOCK();
    net_add_if(n);
    dhcp_start(n);
    NET_UNLOCK();
}

typedef struct { pm_dev_t pm; netif *nif; void (*stop)(netif *); int (*start)(netif *); } net_pm;
static int net_pm_suspend(void *ctx) { net_pm *p = ctx; NET_LOCK(); p->stop(p->nif); NET_UNLOCK(); return 0; }
static int net_pm_resume(void *ctx)
{
    net_pm *p = ctx;
    NET_LOCK();
    int r = p->start(p->nif);
    if (!r && p->nif->set_rx_filter) p->nif->set_rx_filter(p->nif);
    NET_UNLOCK();
    ng_wake();
    return r;
}
void netdrv_pm(netif *nif, pci_dev_t *pci, void (*stop)(netif *nif), int (*start)(netif *nif))
{
    net_pm *p = kzalloc(sizeof *p);
    if (!p) return;                                     /* (then S3 is refused: nobody registered for the card) */
    p->nif = nif; p->stop = stop; p->start = start;
    p->pm = (pm_dev_t){ .name = nif->name, .pci = pci, .order = PM_NET, .suspend = net_pm_suspend, .resume = net_pm_resume, .ctx = p };
    pm_register(&p->pm);
}

void netdrv_irq(int vector, void *ctx) { (void)vector; (void)ctx; ng_wake(); }

void sockobj_init(void);                                /* sockobj.c */
static int net_driver_init(void)
{
    net_init();
    sockobj_init();
    net_syscalls_register();                            /* ws2_32.dll talks to us through these */
    return 0;
}

static int net_driver_probe(pci_dev_t *d)
{
    for (unsigned k = 0; k < sizeof ids / sizeof ids[0]; k++) {
        if (d->vendor_id != ids[k].vendor || d->device_id != ids[k].device) continue;
        kprintf("[net] PCI %02x:%02x.%x: %s\n", d->bus, d->dev, d->fn, ids[k].name);
        net_init();                                     /* in case probe runs before init */
        if (ids[k].start(d) == 0) return 0;
        kprintf("[net] %s: could not start it\n", ids[k].name);
        return -1;
    }
    return -1;
}

static driver_t net_driver = { "net", net_driver_init, net_driver_probe };
KAPI_DRIVER(net_driver);
