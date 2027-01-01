/*
 * ahci.c - SATA disks behind an AHCI controller (most PCs, VirtualBox,
 * QEMU q35). One command slot per port: the command list header points at
 * a command table holding the H2D register FIS and one PRD entry for a
 * 64 KB bounce buffer. Completion by MSI (we sleep on an event), or polled.
 */
#include "blk.h"

/* HBA registers */
#define CAP   0x00
#define GHC   0x04
#define PI    0x0C
#define CAP2  0x24
#define BOHC  0x28
#define GHC_AE (1u << 31)
#define GHC_HR 1u
/* port registers (port p at 0x100 + p * 0x80) */
#define P_CLB  0x00
#define P_FB   0x08
#define P_IS   0x10
#define P_IE   0x14
#define P_CMD  0x18
#define P_TFD  0x20
#define P_SIG  0x24
#define P_SSTS 0x28
#define P_SCTL 0x2C
#define P_SERR 0x30
#define P_CI   0x38
#define CMD_ST  (1u << 0)
#define CMD_FRE (1u << 4)
#define CMD_FR  (1u << 14)
#define CMD_CR  (1u << 15)
#define IS_TFES (1u << 30)
#define IE_BITS (1u | 1u << 27 | 1u << 28 | 1u << 29 | IS_TFES)   /* D2H FIS, errors */
#define GHC_IE  2u

#define BOUNCE 65536

typedef struct {
    blkdev blk;
    volatile u8 *port;
    u32 *cl;                     /* command list (slot 0 used) */
    u8  *table;                  /* command table for slot 0 */
    u8  *bounce;
    u64 table_phys, bounce_phys;
    volatile u32 irq_is;         /* port interrupt status the handler saw */
    kevent_t ev;
    int irq;                     /* vector, -1 = polled */
    u64 mem_phys;                /* command list, FIS area */
} aport;

typedef struct { volatile u8 *hba; aport *port[32]; int irq; pm_dev_t pm; } actrl;

static int ata_cmd(aport *a, u8 cmd, u64 lba, u32 count, u32 bytes, int write)
{
    volatile u8 *p = a->port;
    if (!sg_wait(!(reg_r32(p, P_TFD) & 0x88), SG_TIMEOUT)) return -1;    /* BSY or DRQ */
    u8 *fis = a->table;
    memset(fis, 0, 0x80 + 16);
    fis[0] = 0x27;                                   /* register FIS, host to device */
    fis[1] = 0x80;                                   /* this is a command */
    fis[2] = cmd;
    fis[4] = (u8)lba; fis[5] = (u8)(lba >> 8); fis[6] = (u8)(lba >> 16);
    fis[7] = 0x40;                                   /* LBA mode */
    fis[8] = (u8)(lba >> 24); fis[9] = (u8)(lba >> 32); fis[10] = (u8)(lba >> 40);
    fis[12] = (u8)count; fis[13] = (u8)(count >> 8);
    u32 *prd = (u32 *)(a->table + 0x80);
    prd[0] = (u32)a->bounce_phys; prd[1] = (u32)(a->bounce_phys >> 32);
    prd[3] = bytes ? bytes - 1 : 0;
    a->cl[0] = 5 | (write ? 1u << 6 : 0) | (bytes ? 1u << 16 : 0);   /* FIS length 5 dwords, PRDs */
    a->cl[1] = 0;
    a->cl[2] = (u32)a->table_phys; a->cl[3] = (u32)(a->table_phys >> 32);
    reg_w32(p, P_IS, 0xFFFFFFFF);
    a->irq_is = 0;
    mb();
    reg_w32(p, P_CI, 1);
#define FAILED_ ((reg_r32(p, P_IS) | a->irq_is) & IS_TFES)
    int ok = sg_wait_irq(&a->ev, a->irq, !(reg_r32(p, P_CI) & 1) || FAILED_, SG_TIMEOUT);
    if (!ok || FAILED_ || (reg_r32(p, P_TFD) & 1)) {
        sg_log("[storage] %s: ATA command %02x failed (TFD %x)\n", a->blk.name, cmd, reg_r32(p, P_TFD));
        return -1;
    }
    return 0;
}

static int ah_read(blkdev *d, u64 lba, u32 count, void *buf)
{
    aport *a = d->priv;
    u32 ss = d->sector_size, max = BOUNCE / ss;
    while (count) {
        u32 n = count < max ? count : max;
        if (ata_cmd(a, 0x25, lba, n, n * ss, 0)) return -1;          /* READ DMA EXT */
        memcpy(buf, a->bounce, n * ss);
        buf = (u8 *)buf + n * ss; lba += n; count -= n;
    }
    return 0;
}

static int ah_write(blkdev *d, u64 lba, u32 count, const void *buf)
{
    aport *a = d->priv;
    u32 ss = d->sector_size, max = BOUNCE / ss;
    while (count) {
        u32 n = count < max ? count : max;
        memcpy(a->bounce, buf, n * ss);
        if (ata_cmd(a, 0x35, lba, n, n * ss, 1)) return -1;          /* WRITE DMA EXT */
        buf = (const u8 *)buf + n * ss; lba += n; count -= n;
    }
    return 0;
}

static int ah_flush(blkdev *d) { return ata_cmd(d->priv, 0xEA, 0, 0, 0, 0); }   /* FLUSH CACHE EXT */

static void port_stop(volatile u8 *p)
{
    reg_w32(p, P_CMD, reg_r32(p, P_CMD) & ~CMD_ST);
    sg_wait(!(reg_r32(p, P_CMD) & CMD_CR), 500);
    reg_w32(p, P_CMD, reg_r32(p, P_CMD) & ~CMD_FRE);
    sg_wait(!(reg_r32(p, P_CMD) & CMD_FR), 500);
}

static int unit;

/* MSI: find the ports that interrupted, note and clear their status. */
static void ah_irq(int vector, void *ctx)
{
    (void)vector;
    actrl *c = ctx;
    u32 is = reg_r32(c->hba, 0x08);
    for (int n = 0; n < 32; n++) {
        if (!(is & (1u << n))) continue;
        volatile u8 *p = c->hba + 0x100 + n * 0x80;
        u32 pis = reg_r32(p, P_IS);
        reg_w32(p, P_IS, pis);
        aport *a = c->port[n];
        if (a) { a->irq_is |= pis; kevent_set(&a->ev); }
    }
    reg_w32(c->hba, 0x08, is);
    storage_irqs++;
}

/* Give a stopped port its memory and start receiving; waits for the device's
 * first register FIS (the signature). */
static void port_start(aport *a)
{
    volatile u8 *p = a->port;
    port_stop(p);
    reg_w64(p, P_CLB, a->mem_phys);
    reg_w64(p, P_FB, a->mem_phys + 1024);
    reg_w32(p, P_SERR, 0xFFFFFFFF);
    reg_w32(p, P_IS, 0xFFFFFFFF);
    reg_w32(p, P_IE, a->irq >= 0 ? IE_BITS : 0);
    /* With FIS receive on, the device's first register FIS arrives and
     * sets the signature (and clears BSY). */
    reg_w32(p, P_CMD, reg_r32(p, P_CMD) | CMD_FRE);
    if (!sg_wait(!(reg_r32(p, P_TFD) & 0x88) && reg_r32(p, P_SIG) != 0xFFFFFFFF, 500)) {
        reg_w32(p, P_SCTL, (reg_r32(p, P_SCTL) & ~0xFu) | 1);     /* no FIS yet: COMRESET the link */
        sleep_ms(2);
        reg_w32(p, P_SCTL, reg_r32(p, P_SCTL) & ~0xFu);
        sg_wait(!(reg_r32(p, P_TFD) & 0x88) && reg_r32(p, P_SIG) != 0xFFFFFFFF, 1000);
        reg_w32(p, P_SERR, 0xFFFFFFFF);
    }
}

/* Take the controller from the firmware and reset it: AHCI mode, interrupts off. */
static int hba_reset(volatile u8 *hba)
{
    if (reg_r32(hba, CAP2) & 1) {                               /* take it over from the firmware */
        reg_w32(hba, BOHC, reg_r32(hba, BOHC) | 2);
        sg_wait(!(reg_r32(hba, BOHC) & 1), 1000);
    }
    reg_w32(hba, GHC, GHC_AE);
    reg_w32(hba, GHC, GHC_AE | GHC_HR);                         /* HBA reset */
    if (!sg_wait(!(reg_r32(hba, GHC) & GHC_HR), 1000)) { sg_log("[storage] AHCI: reset failed\n"); return -1; }
    reg_w32(hba, GHC, GHC_AE);                                  /* AHCI mode, interrupts off for now */
    return 0;
}

/* S3 (kapi.h): the VFS holds the disks still, so no command is on its way. */
static int ah_pm_suspend(void *ctx)
{
    actrl *c = ctx;
    for (int n = 0; n < 32; n++) {
        aport *a = c->port[n];
        if (!a) continue;
        if (ah_flush(&a->blk)) return -1;
        ata_cmd(a, 0xE0, 0, 0, 0, 0);                           /* STANDBY IMMEDIATE: heads parked (SSDs ignore it) */
    }
    reg_w32(c->hba, GHC, GHC_AE);                               /* interrupts off */
    for (int n = 0; n < 32; n++) if (c->port[n]) port_stop(c->port[n]->port);
    return 0;
}
static int ah_pm_resume(void *ctx)
{
    actrl *c = ctx;
    int bad = 0;
    if (hba_reset(c->hba)) return -1;
    for (int n = 0; n < 32; n++) if (c->port[n]) reg_w32(c->port[n]->port, P_CMD, reg_r32(c->port[n]->port, P_CMD) | 6);   /* spin up, power on */
    if (c->irq >= 0) reg_w32(c->hba, GHC, GHC_AE | GHC_IE);
    for (int n = 0; n < 32; n++) {
        aport *a = c->port[n];
        if (!a) continue;
        volatile u8 *p = a->port;
        sg_wait((reg_r32(p, P_SSTS) & 0xF) == 3, 10000);          /* a disk may take seconds to spin up */
        port_start(a);
        sg_wait(!(reg_r32(p, P_TFD) & 0x88), 10000);
        reg_w32(p, P_CMD, reg_r32(p, P_CMD) | CMD_ST);
        if (reg_r32(p, P_SIG) != 0x00000101 || ata_cmd(a, 0xEC, 0, 0, 512, 0)) { sg_log("[storage] %s: no answer after waking\n", a->blk.name); bad = 1; }
    }
    return bad ? -1 : 0;
}

static void port_init(actrl *ctl, volatile u8 *hba, int n, int irq)
{
    volatile u8 *p = hba + 0x100 + n * 0x80;
    if ((reg_r32(p, P_SSTS) & 0xF) != 3) return;                 /* no device / no link */
    aport *a = sg_malloc(sizeof *a);
    if (!a) return;
    u64 mem_phys;
    u8 *mem = sg_dma_alloc(4096, &mem_phys);                     /* CL 1 KB | FIS 256 B | table */
    a->bounce = sg_dma_alloc(BOUNCE, &a->bounce_phys);
    if (!mem || !a->bounce) return;
    a->port = p;
    a->cl = (u32 *)mem;
    a->table = mem + 2048; a->table_phys = mem_phys + 2048;
    a->mem_phys = mem_phys;
    a->irq = irq;
    kevent_init(&a->ev, 0, 0);
    ctl->port[n] = a;
    port_start(a);
    if (reg_r32(p, P_SIG) != 0x00000101) { ctl->port[n] = NULL; reg_w32(p, P_IE, 0); port_stop(p); return; }   /* not a SATA disk (e.g. ATAPI) */
    reg_w32(p, P_CMD, reg_r32(p, P_CMD) | CMD_ST);

    fmt_snprintf(a->blk.name, sizeof a->blk.name, "ahci%d", unit);
    if (ata_cmd(a, 0xEC, 0, 0, 512, 0)) { ctl->port[n] = NULL; reg_w32(p, P_IE, 0); return; }   /* IDENTIFY DEVICE */
    u16 *id = (u16 *)a->bounce;
    u64 sectors = id[100] | (u64)id[101] << 16 | (u64)id[102] << 32 | (u64)id[103] << 48;
    if (!(id[83] & (1 << 10)) || !sectors) { sg_log("[storage] %s: no LBA48, skipped\n", a->blk.name); ctl->port[n] = NULL; return; }
    u32 ss = 512;
    if ((id[106] & 0xC000) == 0x4000 && (id[106] & (1 << 12))) ss = (id[117] | (u32)id[118] << 16) * 2;
    char model[41];
    for (int i = 0; i < 20; i++) { model[2 * i] = (char)(id[27 + i] >> 8); model[2 * i + 1] = (char)id[27 + i]; }
    model[40] = 0;
    for (int i = 39; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    unit++;
    memcpy(a->blk.model, model, 41);
    for (int i = 0, k = 0; i < 20; i++) { char ch = (char)(i & 1 ? id[10 + i / 2] : id[10 + i / 2] >> 8); if (ch > ' ' && ch < 127) a->blk.serial[k++] = ch; }
    a->blk.sector_size = ss;
    a->blk.sectors = sectors;
    a->blk.read = ah_read; a->blk.write = ah_write; a->blk.flush = ah_flush;
    a->blk.priv = a;
    sg_log("[storage] AHCI port %d: \"%s\", %s\n", n, model, irq >= 0 ? "MSI" : "polled");
    blk_register(&a->blk);
}

static int ahci_probe(pci_dev_t *pd)
{
    if (pd->class_code != 1 || pd->subclass != 6 || pd->prog_if != 1) return -1;
    u64 abar = pd->bar[5];
    if (!abar || (pd->bar_flags[5] & PCI_BAR_IO)) return -1;
    pci_enable(pd, 1);
    pci_write16(pd, 4, pci_read16(pd, 4) | 0x400);           /* legacy INTx off: MSI or polling */
    volatile u8 *hba = map_mmio(abar, 0x1100);
    if (!hba || !pci_answers(pd, hba)) return -1;
    if (hba_reset(hba)) return -1;
    actrl *ctl = sg_malloc(sizeof *ctl);
    if (!ctl) return -1;
    ctl->hba = hba;
    int irq = ctl->irq = sg_irq_setup(pd, ah_irq, ctl);
    ctl->pm = (pm_dev_t){ .name = "ahci", .pci = pd, .order = PM_STORAGE, .suspend = ah_pm_suspend, .resume = ah_pm_resume, .ctx = ctl };
    pm_register(&ctl->pm);
    if (irq >= 0) reg_w32(hba, GHC, GHC_AE | GHC_IE);
    u32 pi = reg_r32(hba, PI);
    sg_log("[storage] AHCI at %02x:%02x.%x, %d ports\n", pd->bus, pd->dev, pd->fn, (reg_r32(hba, CAP) & 31) + 1);
    /* Spin up and power on every port; the links come back up after the
     * reset: give them 500 ms in all. */
    for (int n = 0; n < 32; n++)
        if (pi & (1u << n)) reg_w32(hba + 0x100 + n * 0x80, P_CMD, reg_r32(hba + 0x100 + n * 0x80, P_CMD) | 6);
    u64 until = tick_ms() + 500;
    for (int n = 0; n < 32; n++) {
        if (!(pi & (1u << n))) continue;
        volatile u8 *p = hba + 0x100 + n * 0x80;
        while ((reg_r32(p, P_SSTS) & 0xF) != 3 && tick_ms() < until) cpu_relax();
        port_init(ctl, hba, n, irq);
    }
    return 0;
}

static driver_t ahci_driver = { "ahci", NULL, ahci_probe };
KAPI_DRIVER(ahci_driver);
