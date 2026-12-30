/*
 * core.h - internal declarations of Portals Core (the kernel).
 * The interface for drivers is kapi.h; this file adds what only the core uses.
 */
#ifndef PORTALS_CORE_H
#define PORTALS_CORE_H

#include "kapi.h"
#include "efi.h"

typedef __builtin_va_list  va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)

#define PORTALS_VERSION  "0.3.0"
#define PORTALS_MILESTONE 3
#define RAMDISK_MAX_FILE (2u * 1024 * 1024)    /* bigger files are not copied into the RAM disk at boot (ramdisk.c) */
#define MAX_CPUS         16

/* ---- what boot.c collects from the firmware before ExitBootServices ---- */
typedef struct {
    u8    *mmap;                       /* UEFI memory map (copy kept in loader memory) */
    size_t mmap_size, desc_size;
    void  *fb_virt;                    /* where the kernel reaches it once it has its own page tables (mm_init); NULL before */
    u64    fb_base;                    /* GOP framebuffer; 0 if there is none */
    u64    fb_size;
    u32    fb_width, fb_height, fb_stride;     /* stride in pixels */
    u32    fb_rshift, fb_gshift, fb_bshift;    /* bit positions of red/green/blue */
    u64    rsdp;                       /* ACPI root pointer; 0 if not found */
    int    live;                       /* started from a CD or a live ISO: C: is made in memory (drivers/setup/live.c) */
    int    from_usb;                   /* started from a USB disk: C: comes when USB has found it */
    EFI_RUNTIME_SERVICES *rt;          /* still usable after ExitBootServices */
    char   fw_vendor[64];
    u32    fw_revision;
    u64    boot_filetime;              /* wall clock at boot, 100 ns units since 1601 */
    u64    image_base, image_size;     /* where the firmware loaded us */
    u64    kuser_phys;                 /* physical 0x7FFE0000 reserved for KUSER_SHARED_DATA (0 = not free) */
} bootinfo_t;
extern bootinfo_t boot;

/* ---- console.c ---- */
void serial_init(void);
void serial_poll(void);
void fb_init(void);
void con_write(const char *s, size_t n);
void con_puts(const char *s);
void con_clear(void);
void con_set_attr(u8 attr);
u8   con_get_attr(void);
void con_get_size(int *cols, int *rows, int *x, int *y);
int  con_screen_released(void);              /* a GUI owns the screen (kapi.h con_release_screen) */
extern u32 con_raw;                          /* how the foreground program reads the console */
#define CON_RAW_KEYS   1                     /* it reads single keys: no line editing or echo */
#define CON_RAW_CTRL_C 2                     /* Ctrl+C is a key like the others */
int  con_read_raw(u8 *out, int max, int peek);
void con_input_push(u8 c);                   /* from interrupt handlers */
int  con_readkey(void);                      /* blocks; -1 if the thread is being terminated */
int  con_readline(char *buf, int size);      /* returns the length, -1 if terminated */
extern kevent_t con_ctrl_c;                  /* set when Ctrl+C is typed */
extern kevent_t con_in_ready;                /* signalled while typed input waits */
extern const unsigned char font8x16[95][16];

/* ---- cpu.c ---- */
typedef struct {                             /* what arch.S saves on an interrupt or system call */
    u64 r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error, rip, cs, rflags, rsp, ss;
} intr_frame;
#define VEC_SYSCALL 0x100                    /* frame->vector of a system call */
#define VEC_SYSCALL_CTX 0x101                /* ... whose registers were all set (SetThreadContext) */
#define USER_CS 0x2B
#define USER_SS 0x23
#define USER_CS32 0x1B                       /* 32-bit programs */
#define USER_FS32 0x43
#define VEC_WOW 0x2E                         /* INT 0x2E: a system call of 32-bit code (wow.c) */

struct thread;
typedef struct percpu {                      /* GS base in kernel mode */
    struct percpu *self;                     /* 0x00 */
    u64 user_rsp;                            /* 0x08 scratch for the syscall entry */
    u64 kstack_top;                          /* 0x10 current thread's kernel stack top */
    struct thread *current;                  /* 0x18 */
    u32 id, apic_id;                         /* 0x20 */
    u64 kernel_cr3;                          /* 0x28 the page tables of the running process, the kernel's view */
    u64 user_cr3;                            /* 0x30 those its 32-bit code runs in; 0 = the same (arch.S) */
    int fs32;                                /* FS is a 32-bit thread's TEB */
    struct thread *idle;
    volatile u64 tlb_done;                   /* the newest TLB request it answered (smp.c) */
    struct thread *prev_dead;                /* a thread that exited; freed after the switch */
    int need_resched;
    u8 *tss;
    u64 ticks;
    int online;
    u64 idle_ticks;                          /* ticks spent in the idle thread (GetSystemTimes, task managers) */
} percpu_t;
extern percpu_t cpus[MAX_CPUS];
extern int n_cpus;
static inline percpu_t *this_cpu(void) { percpu_t *p; __asm__ volatile("mov %%gs:0, %0" : "=r"(p)); return p; }

void cpu_init(void);
void cpu_init_ap(int id);
void cpu_high(void);
void cpu_user32(u32 teb32);
extern u64 entry_delta, entry_cr3;           /* arch.S .entry: how far KENTRY_BASE is from where it was loaded */
extern char entry_text_start[], entry_text_end[], frame_iretq[];
#define KENTRY_BASE 0xFFFFD00000000000ull
void cpu_set_rsp0(u64 top);
const char *cpu_exception_name(int v);
static inline u64 rdmsr(u32 msr) { u32 lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr)); return ((u64)hi << 32) | lo; }
static inline void wrmsr(u32 msr, u64 v) { __asm__ volatile("wrmsr" : : "c"(msr), "a"((u32)v), "d"((u32)(v >> 32))); }
static inline void cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline u64 irq_save(void) { u64 f; __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory"); return f; }
static inline void irq_restore(u64 f) { if (f & 0x200) sti(); }
#define MSR_FS_BASE        0xC0000100
#define MSR_GS_BASE        0xC0000101
#define MSR_KERNEL_GS_BASE 0xC0000102

/* ---- mm.c ---- */
void  mm_init(void);
void  mm_release_boot_memory(void);
u64   page_alloc_any(size_t pages);          /* anywhere in RAM (use phys_to_virt); zeroed */
#define VM_PRESENT 1
#define VM_WRITE   2
#define VM_EXEC    4
#define VM_DEFAULT (VM_PRESENT | VM_WRITE | VM_EXEC)
void  vm_protect(u64 addr, size_t size, int flags);   /* kernel identity map rights */
size_t mm_free_pages(void);
extern u8 *kuser_page;                       /* KUSER_SHARED_DATA (user 0x7FFE0000, read-only there) */
void  kuser_init(void);                      /* kuser.c: fill it (after SMP start) */
void  kuser_tick(void);                      /* kuser.c: the clocks, every timer tick on CPU 0 */
void  cm_boot(void);                         /* cm.c: load the registry hives (disks mounted) */
void  cm_shutdown(void);                     /* cm.c: write changed hives (before the disks sync) */
void  se_boot(void);                         /* se.c: accounts, the logon session, services.exe (after cm_boot) */
size_t mm_total_pages(void);
extern u64 *kernel_pml4;
extern u64 user_min;                         /* lowest user address (above the identity map) */
#define USER_TOP 0x00007FFFFFFF0000ull
/* 32-bit processes (mm.c): their address a is the kernel's WOW_BASE + a. Every user address in the kernel, also of such a
 * process, is of the second kind, so nothing but the entry code and wow.c needs to know. */
#define WOW_BASE 0x0000100000000000ull
#define WOW_END  (WOW_BASE + (4ull << 30))
void *kstack_alloc(size_t pages, u64 *top); /* kernel stack with a guard page below */
void  kstack_free(void *base, size_t pages);

struct process;
/* user address spaces */
typedef struct vad {                         /* one VirtualAlloc / image / stack region */
    struct vad *next;
    u64 base, size;
    u32 type;                                /* MEM_IMAGE / MEM_PRIVATE */
    u32 alloc_prot;
    int closing;                             /* being released: gone for everyone, but its addresses are not free yet */
} vad_t;
u64 *as_create(int wow, u64 **user_pml4);    /* new PML4 sharing the kernel half; wow: and the view 32-bit code runs in */
int   as_map_kuser(struct process *p);       /* KUSER_SHARED_DATA in a 32-bit process */
void  as_destroy(struct process *p);
void  as_switch(u64 *pml4);
u64   uvm_alloc(struct process *p, u64 addr, u64 size, u32 type, u32 prot, u32 memtype);  /* returns base or 0 */
u64   uaddr(struct process *p, u64 a);           /* of a 32-bit process: what a means for the kernel */
int   uvm_free(struct process *p, u64 addr, u64 size, u32 type);
int   uvm_protect(struct process *p, u64 addr, u64 size, u32 prot, u32 *old);
int   uvm_query(struct process *p, u64 addr, void *mbi);
int   uvm_fault(struct process *p, u64 addr, u64 err, int *why);   /* 1 = handled; 0: *why = UVM_F_* */
#define UVM_F_ACCESS 0                       /* not allowed, or nothing there */
#define UVM_F_GUARD  1                       /* a guard page was touched (it is a normal page now) */
#define UVM_F_IO     2                       /* the page's file could not be read */
#define UVM_F_MEMORY 3                       /* no memory left for the page */
u64   uvm_commit_limit(void);                /* pages programs may commit in all */
u64   uvm_commit_avail(void);                /* ... and how many more now */
int   uvm_owner_range(struct process *p, u64 addr, u64 *base, u64 *size);
#define MEM_COMMIT  0x1000
#define MEM_RESERVE 0x2000
#define MEM_DECOMMIT 0x4000
#define MEM_RELEASE 0x8000
#define MEM_PRIVATE 0x20000
#define MEM_IMAGE   0x1000000
#define MEM_STACK_  0x20001                  /* uvm_alloc: MEM_PRIVATE, charged page by page when it is touched */
int strncpy_from_user(char *dst, const char *usrc, size_t max);

/* ---- acpi.c ---- */
void acpi_init(void);
extern u64 acpi_lapic_base, acpi_ioapic_base, acpi_mcfg_base;
extern u32 acpi_ioapic_gsi_base;
extern u8  acpi_mcfg_bus_start, acpi_mcfg_bus_end;
extern u16 acpi_pm_timer_port;
extern int acpi_pm_timer_32bit, acpi_has_8042;
extern u32 acpi_cpu_apic_ids[MAX_CPUS];
extern int acpi_n_cpus;
u32  acpi_isa_irq(u32 irq, int *active_low, int *level);
void acpi_poweroff(void);
void acpi_reboot(void);

/* ---- timer.c ---- */
void timer_init(void);
void timer_init_ap(void);
void ioapic_route(u32 isa_irq, u8 vector);
void ioapic_route_gsi(u32 gsi, u8 vector, int level, int active_low);
void lapic_eoi(void);
u32  lapic_id(void);
void lapic_send_ipi(u32 apic_id, u32 icr_low);
void timer_tick(void);
extern volatile u64 g_ticks;
extern u64 g_tsc_hz;
extern int timer_running;
u64  rdtsc_(void);
void tsc_shift(s64 by);                       /* this CPU's time-stamp counter, moved */
#define VEC_TIMER    0x30
#define VEC_KEYBOARD 0x31
#define VEC_RESCHED  0x32
#define VEC_SPURIOUS 0xFF
#define VEC_DYN_FIRST 0x40                   /* irq_alloc_vector range */
#define VEC_DYN_LAST  0xEF

/* ---- irq.c / pci.c / devices.c ---- */
void irq_dispatch(int vector);
int  irq_has_handler(int vector);
void pci_init(void);
void drivers_init(void);
void input_key_event(u16 scancode, u16 vk, u32 ch, int pressed, u8 mods);

/* ---- keyboard.c ---- */
void kbd_init(void);
void kbd_irq(void);
void kbd_poll(void);
extern int kbd_use_irq;

/* ---- suspend.c (S3), and its parts in cpu.c, timer.c, smp.c, sched.c, mm.c ---- */
int  s3_blocked(char *buf, size_t size);
int  s3_run(int (*prepare)(void), void (*enter)(void), void (*woke)(int slept), void (*awake)(int slept), char *buf, size_t size);
u32  s3_wake_vector(void);                   /* physical, below 1 MB, 16-bit code */
void cpu_match_boot(void);
u64  rtc_seconds(void);
u8   cmos_read(u8 r);
void cmos_write(u8 r, u8 v);
void mm_load_pat(void);
void timer_suspend(void);                    /* interrupts off */
void timer_resume(void);
extern int low_memory_ok;                    /* smp.c: 0x8000 is ours */
void smp_park(void);                         /* the other CPUs stop until ... */
void smp_unpark(void);                       /* ... they start as after a reset */
int  sched_freeze(void);                     /* only the calling thread runs, on CPU 0; -1: a CPU is stuck */
void sched_thaw(void);
void sched_restart_ap(void) __attribute__((noreturn));
void serial_init(void);

/* ---- fmt.c / libc.c ---- */
typedef void (*fmt_out_fn)(void *ctx, char c);
int fmt_vformat(fmt_out_fn out, void *ctx, const char *fmt, va_list ap);
int fmt_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
extern int fmt_exp_digits;
int    stricmp_(const char *a, const char *b);
char  *strcat(char *d, const char *s);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *h, const char *n);
size_t wcslen(const wchar *s);
int    tolower_(int c);
long   strtol(const char *s, char **end, int base);
unsigned long long strtoull(const char *s, char **end, int base);
size_t utf8_to_utf16(const char *s, size_t n, wchar *out, size_t outmax);
size_t utf16_to_utf8(const wchar *s, size_t n, char *out, size_t outmax);

/* ---- ramdisk.c ---- */
typedef struct { char name[64]; u64 size; u8 *data; } rd_file;
int   ramdisk_load(EFI_HANDLE image, EFI_BOOT_SERVICES *bs);
const rd_file *fs_find(const char *path);
typedef void (*fs_dir_fn)(const char *name, u64 size, void *ctx);
int   fs_list_dir(const char *path, fs_dir_fn fn, void *ctx);
size_t ramdisk_count(void), ramdisk_bytes(void);
void con_fb_moved(void);                             /* console.c: boot.fb_virt is set */
const rd_file *ramdisk_get(size_t i);                /* NULL after the last */

/* ---- arch.S ---- */
u64  WINAPI call_on_stack(void *fn, void *arg, void *stack_top);
void WINAPI gdt_load(void *gdtr, u64 code_sel, u64 data_sel);
void WINAPI switch_context(u64 *save_rsp, u64 new_rsp, u8 *save_fpu, u8 *load_fpu);
void thread_entry_stub(void);                /* first "return" of a new thread */
void syscall_entry(void);
void syscall32_entry(void);
extern char isr_stub_table[];                /* 256 interrupt entry stubs, 16 bytes apart */
extern char ap_trampoline_start[], ap_trampoline_end[];

/* ---- sched.c: threads, scheduler, waiting ---- */
#define T_READY   1
#define T_RUNNING 2
#define T_BLOCKED 3
#define T_DEAD    4
#define T_SUSPENDED 5

/* the dispatcher object header (shared with kevent_t in kapi.h) */
#define OBJ_EVENT     1
#define OBJ_MUTEX     2
#define OBJ_SEMAPHORE 3
#define OBJ_PROCESS   4
#define OBJ_THREAD    5
#define OBJ_EXT       6                      /* objects of other kernel parts (files...): see kobj_ext */
#define OBJ_TIMER     7                      /* waitable timers (kio.c) */
#define OBJ_PORT      8                      /* I/O completion ports (kio.c): signalled while packets wait */
typedef struct kwaiter {
    struct kwaiter *next, **pprev;
    struct thread *thread;
} kwaiter;
typedef struct kobj {
    int type;
    int refs;
    kwaiter *waiters;
    int signaled;
} kobj;
typedef struct kmutex { kobj h; struct thread *owner; u32 count; int abandoned; struct kmutex *next_owned; } kmutex;
/* An object another part of the kernel puts into handle tables (fs/win32:
 * open files). obj_init(&o->h, OBJ_EXT) and set destroy, which runs (in
 * thread context, may block) when the last reference goes. */
struct kport;
struct io_ops;
typedef struct kobj_ext {
    kobj h;
    void (*destroy)(struct kobj_ext *o);
    /* reading and writing through handles (kio.c); obj_init clears these */
    const struct io_ops *io;                 /* NULL: ReadFile/WriteFile do not work on it */
    int   async;                             /* opened with FILE_FLAG_OVERLAPPED */
    struct kport *port; u64 port_key;        /* its completion port (CreateIoCompletionPort) */
    u32   port_modes;                        /* FILE_SKIP_* (SetFileCompletionNotificationModes) */
} kobj_ext;
/* A lock for code that may block while it holds it (file I/O, page faults); first come, first
 * served. Thread context only; not recursive. */
typedef struct klock { struct thread *owner; kwaiter *first, *last; } klock_t;
void klock(klock_t *l);
void kunlock(klock_t *l);
/* A queued user-mode APC (QueueUserAPC, completion routines, timers): runs when the thread waits alertably. */
typedef struct kapc { struct kapc *next; u64 fn, arg[3]; } kapc_t;
typedef struct ksem   { kobj h; s32 count, max; } ksem;

typedef struct thread {
    kobj   h;                                /* waitable: signalled when it ends */
    u32    tid;
    char   name[24];
    u8     wow_raw;                          /* Wow64DisableWow64FsRedirection (wow.c) */
    struct process *proc;                    /* NULL for kernel threads */
    int    state;
    int    prio;                             /* 0..31, normal 8 */
    int    quantum;
    int    suspend;                          /* suspend count */
    int    net_nowait;                       /* socket calls of this thread do not wait now (drivers/net/sockobj.c) */
    u64    ksp;                              /* saved kernel stack pointer */
    u8    *kstack; size_t kstack_pages; u64 kstack_top;
    u8    *fpu;                              /* saved FPU/SSE/AVX state: fpu_size bytes, 64-aligned (cpu.c) */
    void  *fpu_mem;
    u64    teb;                              /* user GS base */
    u64    stack_base, stack_size;           /* user stack region */
    u64    wake_time;                        /* 0 = no timeout */
    int    wait_result;
    int    terminating;                      /* TerminateThread/Process asked to end */
    int    as_left;                          /* it is ending and done with its process's address space: never load it again */
    u32    exit_code;
    int    cpu;                              /* last CPU it ran on */
    struct thread *next_run;                 /* run queue link */
    struct thread *next_all;                 /* all threads list */
    struct thread *next_in_proc;
    u64    futex_addr;                       /* WaitOnAddress */
    struct thread *next_futex;
    intr_frame *uframe;                      /* user registers while in the kernel (always at the top of kstack) */
    u8    *ufx;                              /* the user's FXSAVE image of an interrupted thread, NULL in a system call */
    int    at_boundary;                      /* it is suspended on its way back to user mode: its context can be read and set */
    int    alerted, alert_wait;              /* NtAlertThreadByThreadId */
    u64    start_ms, end_ms;
    int    alertable;                        /* waiting so that an APC ends the wait */
    kapc_t *apcs;                            /* queued user APCs, oldest first (sched_lock) */
    kmutex *mutexes;                         /* mutexes it owns (sched_lock) */
    int    in_exception;                     /* nested fault guard */
    u64    fault_vector, fault_rip, fault_addr; u32 fault_code;
    void (*kfn)(void *);                     /* kernel thread body */
    void  *karg;
    u64    user_start, user_arg, user_rdx, user_rsp;   /* user thread start */
    u64    cpu_ms;                           /* time used (ticks) */
    struct token *imp_token;                 /* impersonation token (se.c), NULL = the process token */
    u8    *create_sd; u32 create_sdlen;      /* se.c: the descriptor (lpSecurityAttributes) for the object this thread creates next */
} thread_t;

void   sched_init(void);
void   sched_start_ap(void);
thread_t *current_thread(void);
void   schedule(void);                       /* call with interrupts off */
void   sched_ready(thread_t *t);             /* make runnable (interrupts off) */
void   sched_tick(intr_frame *f);
void   sched_exit_current(void) __attribute__((noreturn));
thread_t *thread_alloc(const char *name, struct process *p);
void   thread_start_user(thread_t *t, u64 rip, u64 rsp, u64 rcx, u64 rdx);
void   thread_load_user(thread_t *t);
void   thread_free(thread_t *t);
void   thread_terminate(thread_t *t, u32 code);
void   user_return_work(intr_frame *f);      /* before returning to ring 3 */
extern thread_t *all_threads;
extern spinlock_t sched_lock;

/* waiting on dispatcher objects (object.c) */
#define WAIT_OBJECT_0  0
#define WAIT_ABANDONED 0x80
#define WAIT_TIMEOUT   0x102
#define WAIT_FAILED    0xFFFFFFFF
#define WAIT_KILLED    0x101                 /* internal: thread is being terminated */
#define WAIT_APC       0xC0                  /* WAIT_IO_COMPLETION: a queued APC ended an alertable wait */
int  thread_queue_apc(struct thread *t, u64 fn, u64 a, u64 b, u64 c);   /* 0, -1: it is ending or no memory */
int  thread_take_apc(u64 out[4]);            /* the calling thread's next APC: 1, or 0 if none */
void kmutex_own(kmutex *m);                  /* a new mutex that begins owned by the calling thread */
void mutex_unown(kmutex *m);                 /* off its owner's list (sched_lock held) */
u32  kwait_multiple(kobj **objs, int n, int wait_all, u64 timeout_ms);
void kobj_signal(kobj *o);                   /* wake waiters after a state change (irqs off) */
void kobj_ref(kobj *o);
void kobj_unref(kobj *o);
void obj_init(kobj *o, int type);
/* wow.c: what is different for 32-bit programs besides the registers */
void   wow_redirect(char *path, size_t max);           /* C:\PORTALS\SYSTEM -> SYSWOW64, if a 32-bit program asks */
#define WOW_ENV_ROOM 512                               /* wchars wow_env() may add */
size_t wow_env(wchar *env, size_t len, int to32);      /* the environment of a program of the other kind than its creator: new length */
void futex_wait(u64 addr, u64 timeout_ms, int *result);
int  futex_wake(struct process *p, u64 addr, int all);
int  kmutex_release(kmutex *m);
int  ksem_release(ksem *s, s32 n, s32 *prev);
void wake_timeouts(void);

/* ---- process.c ---- */
#define HANDLES_PER_CHUNK 256
#define HANDLE_CHUNKS     256                /* 65536 handles per process at most */
typedef struct hent { kobj *o; u32 access; u32 flags; } hent;    /* flags: HANDLE_FLAG_* */
#define HF_INHERIT 1
#define HF_PROTECT 2                         /* HANDLE_FLAG_PROTECT_FROM_CLOSE */
typedef struct process {
    kobj   h;                                /* waitable: signalled when it ends */
    u32    pid;
    char   name[64];
    char   path[260];                        /* full path of the .exe, e.g. C:\PORTALS\APPS\hello.exe */
    u64   *pml4;
    int    wow;                              /* a 32-bit program (wow.c) */
    u64   *pml4_user;                        /* ... the page tables its code runs in */
    u64    va_min, va_max;                   /* where its memory may be */
    vad_t *vads;
    struct image_view *images;               /* mapped programs and DLLs (image.c) */
    u64    image_base, image_size, entry;
    u64    ulib_base;                        /* portals.dll */
    u64    peb;
    u64    user_thread_start, user_exc_dispatch, user_exc_return;   /* set by portals.dll at startup */
    hent  *hchunk[HANDLE_CHUNKS];            /* the handle table, allocated in pieces */
    u32    n_handles, hfree;                 /* open handles; no free entry below hfree */
    struct job_core *job; struct process *job_next;   /* its job (kio.c) */
    thread_t *threads;
    int    n_threads;
    int    leaving;                          /* threads off the list that still clean up in this address space (process_thread_exited) */
    struct thread *last_waits;               /* the last thread, waiting for leaving == 0 (sched_lock) */
    int    exiting;
    u32    exit_code;
    struct process *next;
    struct process *parent;
    u32    parent_pid;                       /* the process that created it (0: the kernel) */
    u64    start_ms, end_ms, cpu_ms;         /* cpu_ms: of the threads that ended */
    int    foreground;
    u64    stack_reserve;                    /* of threads that do not say (the program's SizeOfStackReserve) */
    u64    user_ctrl_event;                  /* portals.dll's console control dispatcher (SetConsoleCtrlHandler), 0 */
    spinlock_t lock;
    char   cwd[260];                         /* current directory (fs/win32), inherited by children */
    struct token *token;                     /* primary access token (se.c) */
    u8    *sd; u32 sdlen;                    /* security descriptor of the process object */
} process_t;
extern process_t *all_procs;
process_t *current_process(void);
/* Create a process from a command line ("name args"); env is a UTF-16 block
 * (NULL = default). Returns the process with one reference held by the
 * caller, or NULL (*err = Windows error). */
process_t *process_create(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err);
/* The same with a primary token (NULL: a copy of the creator's; the kernel shell's for kernel threads).
 * The token reference is taken over. *err = 740 if the program asks for an administrator and the token is not elevated. */
struct token;
process_t *process_create_ex(const char *cmdline, const wchar *env, int suspended, thread_t **main_thread, u32 *err, struct token *tok);
/* Everything CreateProcess can say. Strings are kernel copies; NULL / 0 where there is none. */
typedef struct proc_args {
    const char *cmdline;                     /* UTF-8; the program is its first word unless app is set */
    const char *app;                         /* the program's path */
    const wchar *wcmd; size_t wcmd_len;      /* the command line as given (else cmdline is converted) */
    const wchar *env; size_t env_len;        /* UTF-16 block, units with both final zeros */
    const char *cwd;
    int    suspended, inherit;               /* CREATE_SUSPENDED, bInheritHandles */
    int    use_std;                          /* std[] is set (STARTF_USESTDHANDLES) */
    u64    std[3];
    const u64 *hlist; u32 n_hlist;           /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST: only these are inherited */
    const u8 *crt; u32 crt_len;              /* STARTUPINFO.lpReserved2: the C runtime's open files */
    u32    si_flags, show, create_flags;
    const wchar *title; size_t title_len;
    struct token *tok;
    process_t *creator;                      /* whose handles are inherited (NULL: none) */
    struct job_core *job;                    /* start in this job (a reference is not taken over) */
} proc_args;
process_t *process_create_full(const proc_args *a, thread_t **main_thread, u32 *err);
void process_terminate(process_t *p, u32 code);
int  process_ctrl_event(process_t *p, u32 event);   /* Ctrl+C...: 1 = its handlers run in a new thread, 0 = it was ended */
void process_thread_exited(thread_t *t);
process_t *process_by_pid(u32 pid);
u64  handle_add(process_t *p, kobj *o);      /* 0 if the table is full; full access */
u64  handle_add_access(process_t *p, kobj *o, u32 access);   /* with the access the open was granted */
u32  handle_access(process_t *p, u64 h);     /* granted access of a handle (all for pseudo handles) */
kobj *handle_get(process_t *p, u64 h, int type);   /* type 0 = any; adds no reference */
int  handle_close(process_t *p, u64 h);
int  handle_flags(process_t *p, u64 h, u32 mask, u32 set, u32 *old);   /* 0, or -1: no such handle */
int  handle_dup_at(process_t *dst, u64 h, kobj *o, u32 access, u32 flags);   /* the same value in another process: 0 or -1 */
void handles_close_all(process_t *p);
void process_list(void);                     /* shell "ps" */
/* A snapshot of the processes for task managers (toolhelp, NtQuerySystemInformation(SystemProcessInformation),
 * GetProcessMemoryInfo): SYS_PROC_INFO op 5. Sizes in pages. Returns the number of processes (maybe > max). */
/* (kproc_info is in ntdefs.h: portals.dll reads the same structure) */
struct kproc_info;
int  process_snapshot(struct kproc_info *out, int max);
void uvm_usage(struct process *p, u64 *ws_pages, u64 *commit_pages);   /* mm.c (p->lock taken inside) */
/* called after a process was created: (creator's pid or 0 for the kernel, new pid); one hook (the console host) */
extern void (*process_created_hook)(u32 creator_pid, u32 pid);

/* ---- wow.c: 32-bit programs ---- */
#define TEB32_OFF 0x2000                     /* a 32-bit thread has both TEBs: thread_t.teb is the 64-bit one, this far behind it the other */
struct EXCEPTION_RECORD_;
void wow_syscall(intr_frame *f);
void wow_exception(intr_frame *f, struct EXCEPTION_RECORD_ *rec, u8 *fx) ;
u64  wow_stack_args(process_t *p, u64 sp, u64 a, u64 b);

/* ---- syscall.c ---- */
u64  syscall_call(u32 nr, const u64 a[6]);
void syscall_init(void);
void exception_from_user(intr_frame *f, u64 cr2, u8 *fx);
extern const u8 ulib_image[];
extern const u8 ulib_image_end[];

/* ---- kio.c, pipe.c, job.c: what a process and a thread leave behind ---- */
void kio_thread_exit(thread_t *t, int last);
void job_process_exit(process_t *p, u32 code);
int  job_add_process(struct job_core *j, process_t *p);
void kio_tick(void);                         /* timer interrupt, CPU 0: waitable timers */

/* ---- cpu.c: extended state ---- */
extern u32 xsave_mask;                       /* XCR0 (x87, SSE, AVX, AVX-512), 0 = no XSAVE: FXSAVE */
extern u32 fpu_size;                         /* bytes switch_context saves */
extern u32 xstate_off[8], xstate_len[8];     /* where each component is (standard format) */
void fpu_init_state(u8 *area);

/* ---- main.c ---- */
void sys_reset(int shutdown) __attribute__((noreturn));
void kmain(void);
void print_banner(void);

/* the GPT partition we booted from (boot.c fills it; storage makes it C:) */
extern u8  storage_boot_guid[16];
extern int storage_boot_guid_valid;
extern int storage_root_wanted;              /* installed: \EFI\PortalsCore\CORE.CFG named the partition */

/* ---- efirt.c: UEFI variables ---- */
int  efirt_ready(void);                      /* 1: the firmware's runtime services can be called */
u64  efi_var_get(const char *name, const u8 guid[16], void *buf, u32 *size, u32 *attr);   /* EFI status, 0 = ok */
u64  efi_var_set(const char *name, const u8 guid[16], const void *buf, u32 size, u32 attr);

#endif
