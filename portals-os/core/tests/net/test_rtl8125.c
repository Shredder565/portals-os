/*
 * test_rtl8125.c - drivers/net/rtl8125.c against a model of the chip: every register access goes through chip_read/chip_write, which
 * also complain about what the real chip ignores or chokes on (configuration without the unlock, rings while it runs, ...).
 */
#include "../../net/net.h"
#include <assert.h>

typedef struct { u64 bar[6], bar_size[6]; int bar_flags[6]; void *driver_data; } pci_dev_t;
typedef void (*irq_handler_t)(int, void *);
#define PCI_BAR_IO 1
#define mb() __sync_synchronize()
#define udelay(n) ((void)(n), (void)chip_tick())
static void *kzalloc(size_t n) { return calloc(1, n); }

static u8 regs[0x10000], ocp[0x10000][2], phy[0x10000][2];
static u32 ocp_sel, phy_sel;
static u64 txb, rxb;
static int txi, rxi, violations, resets, aneg, started;
static irq_handler_t handler; static void *hctx;
static u8 sent[8][2048]; static int sent_len[8], nsent;
static u32 R32(u32 o) { u32 v; memcpy(&v, regs + o, 4); return v; }
static void W32(u32 o, u32 v) { memcpy(regs + o, &v, 4); }
static u16 cell(u8 (*m)[2], u32 a) { return (u16)(m[a & 0xFFFF][0] | m[a & 0xFFFF][1] << 8); }
static void bad(const char *s, u32 o) { printf("FAIL rtl8125 model: %s (register %x)\n", s, o); violations++; }
static void chip_tick(void)
{
    if (regs[0x37] & 0x10) { regs[0x37] = 0; resets++; regs[0xD3] |= 0x30 | 0x02; W32(0x38, 0); txi = rxi = 0; started = 0; }
}
static u32 chip_read(u32 o, int n)
{
    chip_tick();
    if (o == 0xB0) return cell(ocp, ocp_sel);
    if (o == 0xB8) return phy_sel & 1u << 31 ? cell(phy, phy_sel >> 15 & 0xFFFF) : 1u << 31 | cell(phy, phy_sel >> 15 & 0xFFFF);
    u32 v = 0; memcpy(&v, regs + o, (size_t)n); return v;
}
typedef struct { u32 o1, o2; u64 a; } D;
static void chip_irq(u32 why) { W32(0x3C, R32(0x3C) | why); if (R32(0x3C) & R32(0x38) && handler) handler(0x40, hctx); }
static void chip_write(u32 o, u32 v, int n)
{
    int locked = (regs[0x50] & 0xC0) != 0xC0, run = regs[0x37] & 0x0C;
    if (((o < 8) || (o >= 0x52 && o <= 0x56) || (o >= 0x34 && o < 0x35)) && locked) { bad("written while locked", o); return; }
    if (((o >= 0x20 && o < 0x28) || (o >= 0xE4 && o < 0xEC) || o == 0xDA) && run) bad("ring changed while running", o);
    if (o == 0x3C) { W32(o, R32(o) & ~v); return; }
    if (o == 0xB0) {
        if (v & 1u << 31) { u32 a = v >> 15 & 0xFFFE; ocp[a][0] = (u8)v; ocp[a][1] = (u8)(v >> 8); }
        else ocp_sel = v >> 15;
        return;
    }
    if (o == 0xB8) {
        phy_sel = v;
        if (v & 1u << 31) { u32 a = v >> 15 & 0xFFFE; phy[a][0] = (u8)v; phy[a][1] = (u8)(v >> 8); if (a == 0xA400 && v & 0x200) { aneg++; phy[a][1] &= ~2; } phy_sel &= ~(1u << 31); }
        return;
    }
    if (o == 0x90) {
        if (!(run & 4)) { bad("doorbell while off", o); return; }
        for (D *d; (d = (D *)(uintptr_t)txb + txi)->o1 >> 31;) {
            int l = d->o1 & 0x3FFF;
            if ((d->o1 >> 28 & 3) != 3) bad("frame in pieces", o);
            if (l < 60) bad("short frame", (u32)l);
            if (nsent < 8) { memcpy(sent[nsent], (void *)(uintptr_t)d->a, (size_t)l); sent_len[nsent] = l; }
            nsent++;
            txi = d->o1 >> 30 & 1 ? 0 : txi + 1;
            d->o1 &= 0x7FFFFFFF;
        }
        chip_irq(4);
        return;
    }
    memcpy(regs + o, &v, (size_t)n);
    if (o == 0x37 && v & 0x0C && !(v & 0x80) && !run) {
        memcpy(&txb, regs + 0x20, 8); memcpy(&rxb, regs + 0xE4, 8);
        if (txb & 255 || rxb & 255 || !txb || !rxb) bad("ring not on 256 bytes", o);
        if (R32(0xF0) & 1u << 19) bad("started with the gate closed", o);
        if (regs[0xD3] & 0x80) bad("started out of band", o);
        if (cell(ocp, 0xEB58) & 1) bad("new descriptor format left on", o);
        started++;
    }
}
static int chip_receive(const u8 *f, int len, u32 extra)
{
    D *d = (D *)(uintptr_t)rxb + rxi;
    if (!(regs[0x37] & 8) || (R32(0x44) & 0x0A) != 0x0A || !(d->o1 >> 31)) return 0;
    assert((d->o1 & 0x3FFF) >= (u32)len + 4);
    memcpy((void *)(uintptr_t)d->a, f, (size_t)len);
    int eor = d->o1 >> 30 & 1;
    d->o1 = (u32)eor << 30 | 3u << 28 | extra | (u32)(len + 4);
    rxi = eor ? 0 : rxi + 1;
    chip_irq(1);
    return 1;
}

#define OFF(p) ((u32)((volatile u8 *)(p) - regs))
static u8 ng_rd8(volatile void *p) { return (u8)chip_read(OFF(p), 1); }
static u16 ng_rd16(volatile void *p) { return (u16)chip_read(OFF(p), 2); }
static u32 ng_rd32(volatile void *p) { return chip_read(OFF(p), 4); }
static void ng_wr8(volatile void *p, u8 v) { chip_write(OFF(p), v, 1); }
static void ng_wr16(volatile void *p, u16 v) { chip_write(OFF(p), v, 2); }
static void ng_wr32(volatile void *p, u32 v) { chip_write(OFF(p), v, 4); }
static void *ng_dma_alloc(size_t n, u64 *phys) { void *m = aligned_alloc(4096, (n + 4095) & ~(size_t)4095); memset(m, 0, n); *phys = (u64)(uintptr_t)m; return m; }
static int ng_irq_pci(pci_dev_t *d, irq_handler_t h, void *c, int x) { (void)d; (void)x; handler = h; hctx = c; return 1; }
static void pci_enable(pci_dev_t *d, int b) { (void)d; (void)b; }
static void *pci_map_regs(pci_dev_t *d, int b) { (void)d; assert(b == 2); return regs; }

#include "../../drivers/net/rtl8125.c"

static netif *the_if; static int woken;
static void (*pm_stop)(netif *); static int (*pm_start)(netif *);
netif *netdrv_new_if(const char *driver, void *drv) { netif *n = calloc(1, sizeof *n); strcpy(n->name, "eth0"); n->driver = driver; n->drv = drv; n->mtu = 1500; return n; }
void netdrv_register(netif *n) { the_if = n; net_add_if(n); }
void netdrv_pm(netif *n, pci_dev_t *p, void (*a)(netif *), int (*b)(netif *)) { (void)n; (void)p; pm_stop = a; pm_start = b; }
void netdrv_irq(int v, void *c) { (void)v; (void)c; woken++; }

static int fails;
static void ck(int ok, const char *s) { printf("%s rtl8125 %s\n", ok ? "PASS" : "FAIL", s); fails += !ok; }

static void run(u32 ver, const char *name)
{
    memset(regs, 0, sizeof regs); memset(ocp, 0, sizeof ocp); memset(phy, 0, sizeof phy);
    nsent = resets = aneg = started = woken = violations = 0;
    W32(0x40, ver << 20); regs[0xD3] = 0x80 | 0x32; regs[0x37] = 0x0C; W32(0xF0, 0);
    ocp[0xEB58][0] = 1; ocp[0xE092][0] = 4; regs[0x53] = 0x80; regs[0x56] = 1;
    memcpy(regs + 0x19E0, "\x00\xE0\x4C\x12\x34\x56", 6);
    phy[0xA400][1] = 0x18;                                       /* switched off by the firmware */
    pci_dev_t pd = { .bar = { 0xE000, 0, 0xF0000000 }, .bar_size = { 256, 0, 0x10000 }, .bar_flags = { PCI_BAR_IO } };
    char t[120];
    int rc = rtl8125_start(&pd);
    snprintf(t, sizeof t, "%s: starts, version, MAC address", name);
    ck(!rc && !strcmp(the_if->driver, name) && !memcmp(the_if->mac, "\x00\xE0\x4C\x12\x34\x56", 6) && !memcmp(regs, the_if->mac, 6) && started == 1, t);
    if (rc) return;
    ck(aneg == 1 && cell(phy, 0xA400) == 0x1000 && cell(phy, 0xA5D4) & 0x80 && cell(phy, 0xA412) & 0x200, "the PHY is on and offers 2.5 Gbit/s");
    ck((ver == 0x64A ? !(regs[0x34]) : !(regs[0x53] & 0x80)) && !(regs[0x56] & 1) && !(cell(ocp, 0xE092) & 0xFF), "link power saving off");

    /* the cable comes: the stack asks for an address */
    regs[0x6C] = 2; nsent = 0;
    the_if->poll(the_if);
    ck(nsent >= 1 && sent[0][12] == 8 && sent[0][23] == 17 && sent_len[0] >= 300, "cable connected: DHCP goes out");

    /* more frames than either ring has places */
    u8 f[1514]; memset(f, 0xA5, sizeof f); memcpy(f, the_if->mac, 6); f[12] = 0x88; f[13] = 0xB5;
    int ok = 1; nsent = 0;
    for (int i = 0; i < 300 && ok; i++) { memcpy(f + 20, &i, 4); ok = !the_if->tx(the_if, f, i % 2 ? 1514 : 42); }
    ck(ok && nsent == 300, "300 frames out, the short ones filled up");
    u32 before = the_if->rx_packets; ok = 1; woken = 0;
    for (int i = 0; i < 700 && ok; i++) { ok = chip_receive(f, i % 2 ? 1514 : 60, 0); if (i % 50 == 49) the_if->poll(the_if); }
    ck(ok && the_if->rx_packets - before == 700 && woken == 700 && !(R32(0x3C) & R32(0x38)), "700 frames in, one interrupt each, all acknowledged");
    before = the_if->rx_packets;
    chip_receive(f, 600, 1u << 21); the_if->poll(the_if);
    ck(the_if->rx_packets == before, "a damaged frame is dropped");
    int n = 0; while (chip_receive(f, 60, 0)) n++;
    the_if->poll(the_if);
    ck(n == 256 && chip_receive(f, 60, 0), "a full ring recovers");
    the_if->poll(the_if);
    /* an interrupt of somebody else; the card pulled */
    woken = 0; W32(0x3C, 0); handler(0x40, hctx); ck(!woken, "others' interrupts are left alone");

    pm_stop(the_if); int off = !(regs[0x37] & 0x0C);
    memset(regs + 0x20, 0, 8); memset(regs + 0xE4, 0, 8);
    nsent = 0; ok = off && !pm_start(the_if) && !the_if->tx(the_if, f, 100) && nsent == 1 && chip_receive(f, 100, 0) && R32(0x38);
    ck(ok, "works again after sleep");
    ck(!violations, "the chip's rules are kept");
}

int main(void)
{
    net_init();
    run(0x641, "rtl8125b"); run(0x609, "rtl8125a"); run(0x688, "rtl8125"); run(0x64A, "rtl8126a");
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
