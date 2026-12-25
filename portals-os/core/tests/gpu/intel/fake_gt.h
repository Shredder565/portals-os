/* fake_gt.h - the Gen9 render engine behind fake_hw.c's registers, and the kernel services intel_gt.c uses. */
#ifndef FAKE_GT_H
#define FAKE_GT_H
#include "fake_hw.h"
typedef struct fake_gt_opts {
    int no_forcewake, no_reset, dead_engine;  /* does not wake up; GDRST never clears; takes contexts but runs nothing */
    int batch_us;                             /* how long a batch takes (0: 150 us) */
} fake_gt_opts;
extern fake_gt_opts gt_opts;
extern u64 gt_reads, gt_writes, gt_batches, gt_dropped, gt_resets, gt_scratch_hits, gt_regs_awake_errors;
extern int gt_last_us;
void fake_gt_power_on(void);
int  fake_gt_running(void);                   /* a request is executing */
u8  *fake_gt_walk(u64 pml4, u64 va, int write);      /* the 4-level page walk: the byte, NULL = not present */
u32  fake_gt_reg(u32 reg);
u32  fake_gt_rd(u32 reg);
extern int  (*gt_sim)(u64 pml4, u64 batch);          /* runs a 3D batch: 0 ok, -1 a fault or a hang */
/* processes */
extern u32 fake_pid;
long long fake_gpu3d(int op, u64 a, u64 b, u64 c);   /* the system call, as fake_pid */
void fake_process_exit(u32 pid);
u64  fake_share_make(u32 pid, u32 bytes, u64 *phys); /* a shared window surface: its user address */
void fake_share_free(u64 uva);
/* fake_vm.c */
unsigned long long vm_page_alloc(unsigned long long n); void vm_page_free(unsigned long long a, unsigned long long n); int vm_owns(unsigned long long a);
unsigned vm_pages_used(void); int vm_page_free_now(unsigned long long a);
unsigned long long vm_reserve(unsigned long long n); int vm_view(unsigned long long va, unsigned long long phys); void vm_unreserve(unsigned long long va, unsigned long long n);
#endif
