/*
 * kglue.c - kglue.h on top of core/src/kapi.h (KAPI v1).
 */
#include "kglue.h"

/* ---- time ---------------------------------------------------------------- */
u64  ng_now_ms(void) { return tick_ms(); }
void ng_wait(void) { sleep_ms(1); }
u32  ng_random(void)
{
    static u64 x = 0x9E3779B97F4A7C15ull;
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    x += ((u64)hi << 32 | lo) | 1;                       /* timing noise, stirred (xorshift) */
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (u32)(x >> 16);
}

u32 ng_time2000(void)
{
    u64 s = filetime_now() / 10000000ull;                /* seconds since 1601 */
    return s > 12591158400ull ? (u32)(s - 12591158400ull) : 0;
}

/* ---- recursive lock ------------------------------------------------------ */
static spinlock_t lock = SPINLOCK_INIT;
static volatile u32 owner;                               /* thread id + 1 of the holder */
static int depth;

u64 ng_lock(void)
{
    u64 f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    u32 me = current_tid() + 1;
    if (owner == me) { depth++; return f; }             /* interrupts are off: nobody else is "me" here */
    spin_lock(&lock);
    owner = me;
    depth = 1;
    return f;
}

void ng_unlock(u64 f)
{
    if (--depth == 0) { owner = 0; spin_unlock(&lock); }
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

/* ---- the network thread -------------------------------------------------- */
static kevent_t wake_ev;
static void (*thread_fn)(void);
static int thread_up;

static void net_thread(void *arg)
{
    (void)arg;
    for (;;) {
        kevent_wait(&wake_ev, 10);
        thread_fn();
    }
}

int ng_thread_start(void (*fn)(void))
{
    kevent_init(&wake_ev, 0, 0);
    thread_fn = fn;
    thread_up = kthread_create("net", net_thread, NULL) > 0;
    return thread_up ? 0 : -1;
}

void ng_wake(void) { if (thread_up) kevent_set(&wake_ev); }

/* ---- strings ------------------------------------------------------------- */
const char *ng_strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return s;
    return c ? NULL : s;
}

const char *ng_strstr(const char *h, const char *n)
{
    size_t k = strlen(n);
    for (; *h; h++) if (!strncmp(h, n, k)) return h;
    return k ? NULL : h;
}

unsigned long long ng_strtoul(const char *s, const char **end, int base)
{
    unsigned long long v = 0;
    while (*s == ' ') s++;
    if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    for (;; s++) {
        int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 :
                (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : 99;
        if (d >= base) break;
        v = v * (unsigned)base + (unsigned)d;
    }
    if (end) *end = s;
    return v;
}

int ng_stricmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a, y = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y || !x) return x - y;
    }
}

/* ---- DMA ------------------------------------------------------------------ */
void *ng_dma_alloc(size_t bytes, u64 *phys)
{
    u64 a = page_alloc((bytes + PAGE_SIZE - 1) / PAGE_SIZE);     /* below 4 GB, kernel pointer = physical */
    if (phys) *phys = a ? virt_to_phys((void *)a) : 0;
    return (void *)a;
}

/* ---- interrupts: MSI-X entry 0, else MSI/INTx through the kernel --------- */
static u32 lapic_id(void)
{
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1B));   /* IA32_APIC_BASE */
    if (lo & (1u << 10)) { __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x802)); return lo; }   /* x2APIC */
    volatile u32 *id = map_mmio(((u64)hi << 32 | lo) & ~0xFFFull, 4096);
    return id ? id[0x20 / 4] >> 24 : 0;
}

int ng_irq_pci(pci_dev_t *d, irq_handler_t h, void *ctx, int allow_msix)
{
    int cap = allow_msix ? pci_find_cap(d, 0x11) : 0;
    if (cap) {
        u32 tbl = pci_read32(d, (u16)(cap + 4));
        int bir = tbl & 7;
        u8 *base = (d->bar[bir] && !(d->bar_flags[bir] & PCI_BAR_IO)) ? pci_map_bar(d, bir) : NULL;
        int v = base ? irq_alloc_vector() : -1;
        if (v >= 0 && irq_register(v, h, ctx) == 0) {
            volatile u32 *e = (volatile u32 *)(base + (tbl & ~7u));
            e[0] = 0xFEE00000u | (lapic_id() & 0xFF) << 12;   /* entry 0: this CPU, fixed delivery */
            e[1] = 0;
            e[2] = (u32)v;
            e[3] = 0;                                            /* unmasked */
            pci_write16(d, (u16)(cap + 2), (u16)((pci_read16(d, (u16)(cap + 2)) & ~0x4000) | 0x8000));
            pci_write16(d, 0x04, pci_read16(d, 0x04) | 0x400);   /* INTx off */
            return 2;
        }
    }
    return irq_register_pci(d, h, ctx) >= 0 ? 1 : 0;
}

