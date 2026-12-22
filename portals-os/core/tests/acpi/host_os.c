/* host_os.c - see host.h */
#include "host.h"

u64 host_ms;
int host_quiet, host_log_lines, host_global_locks;
char host_last_log[256];
u64  (*host_io_read)(u32 port, int width);
void (*host_io_write)(u32 port, int width, u64 v);
u8   host_pci[4][32][8][256];

/* ---- kapi ---- */
void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
void  kfree(void *p) { free(p); }
int fmt_vsnprintf(char *buf, size_t size, const char *fmt, __builtin_va_list ap) { return vsnprintf(buf, size, fmt, ap); }
int fmt_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int r = vsnprintf(buf, size, fmt, ap);
    __builtin_va_end(ap);
    return r;
}
int kprintf(const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int r = host_quiet ? 0 : vprintf(fmt, ap);
    __builtin_va_end(ap);
    return r;
}
void klog(const char *sub, const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    vsnprintf(host_last_log, sizeof host_last_log, fmt, ap);
    __builtin_va_end(ap);
    host_log_lines++;
    if (!host_quiet) printf("[%s] %s", sub, host_last_log);
}
u64  tick_ms(void) { return host_ms; }
void sleep_ms(u64 ms) { host_ms += ms; }
void udelay(u64 us) { host_ms += (us + 999) / 1000; }

/* ---- memory: sparse pages ---- */
typedef struct page { u64 pfn; struct page *next; u8 d[4096]; } page;
static page *pages[256];
static u8 *mem_at(u64 phys)
{
    u64 pfn = phys >> 12;
    page *p;
    for (p = pages[pfn & 255]; p; p = p->next) if (p->pfn == pfn) return p->d + (phys & 4095);
    p = calloc(1, sizeof *p);
    p->pfn = pfn; p->next = pages[pfn & 255]; pages[pfn & 255] = p;
    return p->d + (phys & 4095);
}
void host_mem_put(u64 phys, const void *data, u32 len) { for (u32 i = 0; i < len; i++) *mem_at(phys + i) = ((const u8 *)data)[i]; }
void host_mem_get(u64 phys, void *data, u32 len) { for (u32 i = 0; i < len; i++) ((u8 *)data)[i] = *mem_at(phys + i); }

/* ---- aml_os ---- */
u64 aml_os_mem_read(u64 phys, int width) { u64 v = 0; host_mem_get(phys, &v, (u32)width / 8); return v; }
void aml_os_mem_write(u64 phys, int width, u64 v) { host_mem_put(phys, &v, (u32)width / 8); }
u64 aml_os_io_read(u32 port, int width) { return host_io_read ? host_io_read(port, width) : (width == 64 ? ~0ull : (1ull << width) - 1); }
void aml_os_io_write(u32 port, int width, u64 v) { if (host_io_write) host_io_write(port, width, v); }
u64 aml_os_pci_read(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width)
{
    (void)seg;
    u64 v = 0;
    if (bus >= 4 || dev >= 32 || fn >= 8 || off + width / 8 > 256) return ~0ull;
    memcpy(&v, &host_pci[bus][dev][fn][off], (size_t)width / 8);
    return v;
}
void aml_os_pci_write(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width, u64 v)
{
    (void)seg;
    if (bus >= 4 || dev >= 32 || fn >= 8 || off + width / 8 > 256) return;
    memcpy(&host_pci[bus][dev][fn][off], &v, (size_t)width / 8);
}
void aml_os_sleep(u32 ms) { host_ms += ms; }
void aml_os_stall(u32 us) { static u64 frac; frac += us; host_ms += frac / 1000; frac %= 1000; }
u64  aml_os_ms(void) { static u32 calls; if ((++calls & 3) == 0) host_ms += 20; return host_ms; }   /* time passes while AML spins */
u64  aml_os_timer100ns(void) { return host_ms * 10000; }
void aml_os_log(const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    vsnprintf(host_last_log, sizeof host_last_log, fmt, ap);
    __builtin_va_end(ap);
    host_log_lines++;
    if (!host_quiet) printf("%s", host_last_log);
}
void aml_os_lock(void) { }
void aml_os_unlock(void) { }
int  aml_os_global_lock(int acquire) { host_global_locks += acquire ? 1 : -1; return 0; }
static const u8 *tables[32];
static int ntables;
void host_add_table(const void *t) { if (ntables < 32) tables[ntables++] = t; }
const void *aml_os_find_table(const char sig[4], const char *oem, const char *oem_table)
{
    for (int i = 0; i < ntables; i++) {
        const u8 *t = tables[i];
        if (memcmp(t, sig, 4)) continue;
        if (oem && *oem && strncmp((const char *)t + 10, oem, strlen(oem) < 6 ? strlen(oem) : 6)) continue;
        if (oem_table && *oem_table && strncmp((const char *)t + 16, oem_table, strlen(oem_table) < 8 ? strlen(oem_table) : 8)) continue;
        return t;
    }
    return NULL;
}
u64 aml_os_call(u64 (*fn)(void *arg), void *arg) { return fn(arg); }

u8 *host_load_file(const char *path, u32 *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    u8 *b = malloc(4 << 20);
    *len = (u32)fread(b, 1, 4 << 20, f);
    fclose(f);
    return b;
}

/* ---- locks, events and time for the drivers above the interpreter (acpi_ev.c, ec.c) ---- */
void spin_lock(spinlock_t *l) { l->locked++; }
void spin_unlock(spinlock_t *l) { l->locked--; }
u64  spin_lock_irqsave(spinlock_t *l) { l->locked++; return 0; }
void spin_unlock_irqrestore(spinlock_t *l, u64 f) { (void)f; l->locked--; }
void kevent_init(kevent_t *e, int manual, int signaled) { e->manual_reset = manual; e->signaled = signaled; }
void kevent_set(kevent_t *e) { e->signaled = 1; }
void kevent_reset(kevent_t *e) { e->signaled = 0; }
int  kevent_wait(kevent_t *e, u64 ms) { (void)ms; if (!e->manual_reset) e->signaled = 0; return 0; }
