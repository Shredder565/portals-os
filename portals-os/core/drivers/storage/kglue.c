/*
 * kglue.c - the few things the storage code needs that kapi.h does not
 * offer (yet). See kglue.h.
 */
#include "kglue.h"

u8 sg_pci_cap(pci_dev_t *d, u8 id, u8 after)
{
    if (!(pci_read16(d, 6) & 0x10)) return 0;               /* no capability list */
    u8 p = pci_read8(d, after ? after + 1 : 0x34);
    for (int n = 0; p && n < 48; n++) {
        if (pci_read8(d, p) == id) return p;
        p = pci_read8(d, p + 1);
    }
    return 0;
}

void *sg_dma_alloc(u64 size, u64 *phys)
{
    u64 p = page_alloc((size + PAGE_SIZE - 1) / PAGE_SIZE);  /* below 4 GB: pointer == physical */
    if (phys) *phys = p;
    return (void *)p;
}

volatile u64 storage_irqs;

/* MSI-X: point every table entry at one vector on this CPU. */
static int msix(pci_dev_t *d, u8 cap, int vec)
{
    u16 ctrl = pci_read16(d, cap + 2);
    u32 tab = pci_read32(d, cap + 4), n = (ctrl & 0x7FFu) + 1;
    int bir = tab & 7;
    if (!d->bar[bir] || (d->bar_flags[bir] & PCI_BAR_IO)) return -1;
    volatile u8 *t = map_mmio(d->bar[bir] + (tab & ~7u), n * 16);
    if (!t) return -1;
    u32 a, b, c, dd;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(dd) : "a"(1), "c"(0));
    for (u32 i = 0; i < n; i++) {
        reg_w32(t, i * 16 + 0, 0xFEE00000u | (b >> 24) << 12);      /* this CPU's local APIC */
        reg_w32(t, i * 16 + 4, 0);
        reg_w32(t, i * 16 + 8, (u32)vec);                          /* edge, fixed delivery */
        reg_w32(t, i * 16 + 12, 0);                                /* unmasked */
    }
    pci_write16(d, cap + 2, (u16)((ctrl | 0x8000) & ~0x4000));      /* enable, no function mask */
    return 0;
}

int sg_irq_setup(pci_dev_t *d, irq_handler_t h, void *ctx)
{
    u8 x = sg_pci_cap(d, 0x11, 0), m = sg_pci_cap(d, 0x05, 0);
    if (!x && !m) return -1;
    int vec = irq_alloc_vector();
    if (vec < 0 || irq_register(vec, h, ctx)) return -1;
    if (x ? msix(d, x, vec) : pci_enable_msi(d, vec)) return -1;
    return vec;
}

/* Core's boot code fills these from the loaded image's device path (the
 * GPT partition GUID of the hard-drive node) before ExitBootServices. */
extern u8  storage_boot_guid[16];   /* defined in src/devices.c */
extern int storage_boot_guid_valid;

int sg_boot_part_guid(u8 guid[16])
{
    if (storage_boot_guid_valid) memcpy(guid, storage_boot_guid, 16);
    return storage_boot_guid_valid;
}

/* ---- sg_lock: a recursive sleeping lock (kglue.h) ------------------------------ */
static void sg_lock_setup(sg_lock_t *l)
{
    u32 z = 0;
    if (__atomic_compare_exchange_n(&l->state, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 4; i++) kevent_init(&l->ev[i], 0, 0);      /* auto-reset, not signalled */
        __atomic_store_n(&l->state, 2, __ATOMIC_RELEASE);
    } else while (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 2) cpu_relax();
}

/* First come, first served: tickets. (Otherwise a program that writes all the
 * time takes the lock again right after letting it go, and those who waited -
 * awake by then, but not on a CPU yet - never get it.) The release wakes the one whose
 * turn it is: an event for every fourth ticket. With one event for all, it woke whoever
 * waited longest on that event, not the next in line, who then slept out its 10 ms: with
 * three programs or threads in the file system everything took a hundred times longer. */
void sg_lock(sg_lock_t *l)
{
    if (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 2) sg_lock_setup(l);
    u32 me = current_tid();
    if (!me) me = 0xFFFFFFFFu;                           /* no thread yet (boot) */
    if (l->owner == me) { l->depth++; return; }
    u32 mine = __atomic_fetch_add(&l->next, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&l->serving, __ATOMIC_SEQ_CST) != mine) {
        /* Sleep until a release (the 10 ms timeout covers a wake-up that
         * raced with us, or went to another one who waits). A thread being
         * terminated is not put to sleep (kevent_wait returns -1 at once): it
         * yields instead, since it may be closing its files. */
        kevent_t *ev = &l->ev[mine & 3];
        int r = kevent_wait(ev, 10);
        if (r < 0) { kthread_yield(); continue; }
        /* meant for another one of this quarter, who has not taken the lock yet: pass it on */
        u32 turn = __atomic_load_n(&l->serving, __ATOMIC_SEQ_CST);
        if (!r && turn != mine && !((turn ^ mine) & 3) && !__atomic_load_n(&l->owner, __ATOMIC_SEQ_CST)) { kevent_set(ev); kthread_yield(); }
    }
    l->owner = me;
    l->depth = 1;
}

void sg_unlock(sg_lock_t *l)
{
    if (--l->depth > 0) return;
    l->owner = 0;
    u32 now = __atomic_add_fetch(&l->serving, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&l->next, __ATOMIC_SEQ_CST) != now) kevent_set(&l->ev[now & 3]);
}
