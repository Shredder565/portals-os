/* fake_vm.c - RAM for the tests of intel_gt.c that can be mapped a second time, like the kernel maps a buffer's pages into a
 * process: one shared memory object; "physical" addresses are where it is mapped. Counts pages, poisons freed ones. */
#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#define PAGES (1u << 18)                 /* 1 GB, only touched pages cost anything */
static int fd = -1; static unsigned char *base; static unsigned char used[PAGES]; static unsigned hint, count;
static void init(void)
{
    if (base) return;
    fd = memfd_create("gt-ram", 0);
    if (fd < 0 || ftruncate(fd, (off_t)PAGES * 4096)) { perror("memfd"); exit(3); }
    base = mmap((void *)0x100000000000ull, (size_t)PAGES * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { perror("mmap"); exit(3); }
}
unsigned long long vm_page_alloc(unsigned long long n)
{
    init();
    for (int pass = 0; pass < 2; pass++) {
        unsigned run = 0;
        for (unsigned i = pass ? 0 : hint; i < PAGES; i++) {
            run = used[i] ? 0 : run + 1;
            if (run == n) { unsigned f = i + 1 - (unsigned)n; memset(used + f, 1, n); hint = i + 1; count += (unsigned)n; memset(base + (size_t)f * 4096, 0, (size_t)n * 4096); return (unsigned long long)(size_t)(base + (size_t)f * 4096); }
        }
    }
    return 0;
}
int vm_owns(unsigned long long a) { return base && a >= (size_t)base && a < (size_t)base + (size_t)PAGES * 4096; }
void vm_page_free(unsigned long long a, unsigned long long n)
{
    unsigned f = (unsigned)((a - (size_t)base) / 4096);
    for (unsigned i = 0; i < n; i++) { if (!used[f + i]) { printf("double free of page %u\n", f + i); abort(); } used[f + i] = 0; memset(base + (size_t)(f + i) * 4096, 0xDD, 4096); }
    count -= (unsigned)n;
}
unsigned vm_pages_used(void) { return count; }
int vm_page_free_now(unsigned long long a) { return !used[(a - (size_t)base) / 4096]; }
unsigned long long vm_reserve(unsigned long long n) { void *p = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); return p == MAP_FAILED ? 0 : (unsigned long long)(size_t)p; }
int vm_view(unsigned long long va, unsigned long long phys) { return mmap((void *)(size_t)va, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (off_t)(phys - (size_t)base)) == MAP_FAILED ? -1 : 0; }
void vm_unreserve(unsigned long long va, unsigned long long n) { munmap((void *)(size_t)va, n); }
