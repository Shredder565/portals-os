/*
 * core.h - shared declarations for Portals Core.
 */
#ifndef PORTALS_CORE_H
#define PORTALS_CORE_H

#include "efi.h"

typedef unsigned long long size_t;
typedef long long          ssize_t;
typedef unsigned long long uintptr_t;
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef unsigned short     wchar;           /* Windows WCHAR is 16 bits */
typedef __builtin_va_list  va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)
#define NULL ((void *)0)

/* Every function a Windows program can call uses the Microsoft x64 ABI. */
#define WINAPI __attribute__((ms_abi))

#define PORTALS_VERSION  "0.2.0"
#define PORTALS_MILESTONE 2
#define MAX_APP_SIZE     (2u * 1024 * 1024)    /* size rule for programs */
#define PAGE_SIZE        4096ull

/* ---- what boot.c collects from the firmware before ExitBootServices ---- */
typedef struct {
    u8    *mmap;                       /* UEFI memory map (copy kept in loader memory) */
    size_t mmap_size, desc_size;
    u64    fb_base;                    /* GOP framebuffer; 0 if there is none */
    u64    fb_size;
    u32    fb_width, fb_height, fb_stride;     /* stride in pixels */
    u32    fb_rshift, fb_gshift, fb_bshift;    /* bit positions of red/green/blue */
    u64    rsdp;                       /* ACPI root pointer; 0 if not found */
    EFI_RUNTIME_SERVICES *rt;          /* still usable after ExitBootServices */
    char   fw_vendor[64];
    u32    fw_revision;
    u64    boot_filetime;              /* wall clock at boot, 100 ns units since 1601 */
    u64    image_base, image_size;     /* where the firmware loaded us */
} bootinfo_t;
extern bootinfo_t boot;

/* ---- console.c: serial port, framebuffer console, keyboard queue ---- */
void serial_init(void);
void serial_poll(void);                      /* timer interrupt: move received bytes to the input queue */
void fb_init(void);
void con_write(const char *s, size_t n);
void con_puts(const char *s);
void con_clear(void);
void con_set_attr(u8 attr);                  /* Windows console colours: low 4 bits text, high 4 background */
u8   con_get_attr(void);
void con_get_size(int *cols, int *rows, int *x, int *y);
void con_input_push(u8 c);                   /* called from interrupt handlers */
int  con_readkey(void);                      /* blocks until a key; returns the character */
int  con_readline(char *buf, int size);      /* returns the length */
int  kprintf(const char *fmt, ...);
extern const unsigned char font8x16[95][16];

/* ---- cpu.c: GDT, TSS, IDT, interrupts and CPU exceptions ---- */
typedef struct {                             /* what arch.S saves on an interrupt */
    u64 r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error, rip, cs, rflags, rsp, ss;
} intr_frame;
void cpu_init(void);
void panic(const char *fmt, ...) __attribute__((noreturn));
static inline void outb(u16 port, u8 v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outw(u16 port, u16 v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outl(u16 port, u32 v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port)); }
static inline u8  inb(u16 port) { u8 v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u16 inw(u16 port) { u16 v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u32 inl(u16 port) { u32 v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u64 rdmsr(u32 msr) { u32 lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr)); return ((u64)hi << 32) | lo; }
static inline void wrmsr(u32 msr, u64 v) { __asm__ volatile("wrmsr" : : "c"(msr), "a"((u32)v), "d"((u32)(v >> 32))); }
static inline void cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline u64 irq_save(void) { u64 f; __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory"); return f; }
static inline void irq_restore(u64 f) { if (f & 0x200) sti(); }

/* ---- mm.c: physical pages, page tables, kernel heap ---- */
void  mm_init(void);                         /* page allocator + own page tables */
void  mm_release_boot_memory(void);          /* give firmware boot memory to the allocator */
u64   page_alloc(size_t pages);              /* contiguous, zeroed; 0 if out of memory */
void  page_free(u64 addr, size_t pages);
#define VM_PRESENT 1
#define VM_WRITE   2
#define VM_EXEC    4
#define VM_DEFAULT (VM_PRESENT | VM_WRITE | VM_EXEC)
void  vm_protect(u64 addr, size_t size, int flags);   /* change page rights (4 KB granularity) */
int   vm_query(u64 addr);                    /* VM_* flags of one page */
void *kmalloc(size_t size);                  /* 16-byte aligned */
void  kfree(void *p);
size_t mm_free_pages(void);
size_t mm_total_pages(void);

/* ---- acpi.c: tables, power off and restart ---- */
void acpi_init(void);
extern u64 acpi_lapic_base, acpi_ioapic_base;
extern u32 acpi_ioapic_gsi_base;
extern u16 acpi_pm_timer_port;
extern int acpi_pm_timer_32bit, acpi_has_8042;
u32  acpi_isa_irq(u32 irq, int *active_low, int *level);   /* ISA IRQ -> global system interrupt */
void acpi_poweroff(void);                    /* returns only if it failed */
void acpi_reboot(void);                      /* returns only if it failed */

/* ---- timer.c: legacy PIC off, local APIC timer, I/O APIC ---- */
void timer_init(void);
void ioapic_route(u32 isa_irq, u8 vector);
void lapic_eoi(void);
void timer_tick(void);
extern volatile u64 g_ticks;                 /* milliseconds since the timer started */
extern u64 g_tsc_hz;
u64  rdtsc_(void);
u64  tick_ms(void);
void sleep_ms(u64 ms);
void udelay(u64 us);
u64  filetime_now(void);                     /* 100 ns units since 1601 */
#define VEC_TIMER    0x30
#define VEC_KEYBOARD 0x31
#define VEC_SPURIOUS 0x3F

/* ---- keyboard.c: PS/2 keyboard (i8042) ---- */
void kbd_init(void);
void kbd_irq(void);
void kbd_poll(void);
extern int kbd_use_irq;

/* ---- fmt.c: printf engine shared by the core and the C runtime ---- */
typedef void (*fmt_out_fn)(void *ctx, char c);
int fmt_vformat(fmt_out_fn out, void *ctx, const char *fmt, va_list ap);
int fmt_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int fmt_snprintf(char *buf, size_t size, const char *fmt, ...);
extern int fmt_exp_digits;

/* ---- libc.c: string and memory helpers (also exported to programs) ---- */
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
int    stricmp_(const char *a, const char *b);
char  *strcpy(char *d, const char *s);
char  *strncpy(char *d, const char *s, size_t n);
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

/* ---- ramdisk.c: files copied from the boot volume before ExitBootServices ---- */
typedef struct { char name[64]; u64 size; u8 *data; } rd_file;   /* data is NULL if too big */
int   ramdisk_load(EFI_HANDLE image, EFI_BOOT_SERVICES *bs);   /* before ExitBootServices */
const rd_file *fs_find(const char *path);     /* e.g. "\PORTALS\APPS\hello.exe" */
typedef void (*fs_dir_fn)(const char *name, u64 size, void *ctx);
int   fs_list_dir(const char *path, fs_dir_fn fn, void *ctx);
size_t ramdisk_count(void), ramdisk_bytes(void);

/* ---- arch.S ---- */
typedef struct { u64 regs[32]; } jmp_buf_t;
int  WINAPI core_setjmp(jmp_buf_t *jb);
void WINAPI core_longjmp(jmp_buf_t *jb, int val) __attribute__((noreturn));
u64  WINAPI call_on_stack(void *fn, void *arg, void *stack_top);
void WINAPI gdt_load(void *gdtr, u64 code_sel, u64 data_sel);
extern char isr_stub_table[];                /* 64 interrupt entry stubs, 16 bytes apart */
void exc_recover(void);                      /* where a faulting program resumes (arch.S) */

/* ---- kernel32.c ---- */
void k32_reset(void);
void crt_reset(void);
int  k32_read_stdin(char *buf, int n);

/* ---- process.c: the running Windows program ---- */
typedef struct mem_block {               /* header in front of every heap block */
    struct mem_block *next, *prev;
    size_t size;                         /* bytes the program asked for */
    void  *raw;                          /* what kmalloc returned */
} mem_block;

typedef struct vregion {                 /* one VirtualAlloc region */
    struct vregion *next;
    u64 base;
    size_t pages;
} vregion;

#define MAX_ONEXIT 64
typedef void (WINAPI *onexit_fn)(void);

typedef struct process {
    char   name[64];                     /* e.g. "hello.exe" */
    char   path[128];                    /* e.g. "\PORTALS\APPS\hello.exe" */
    char   cmdline[512];                 /* full command line, Windows style */
    wchar  cmdlineW[512];
    int    argc;
    char  *argv[32];
    wchar *wargv[32];
    char   argbuf[512];
    wchar  wargbuf[512];
    u8    *image;  size_t image_pages;
    u8    *stack;  size_t stack_pages;       /* the lowest page is a guard page */
    void  *tls_block;
    u8    *teb, *peb;                    /* fake Windows thread/process blocks */
    u8    *stubs;                        /* trampolines for missing imports */
    size_t stub_pages;
    mem_block heap;                      /* list head of live heap blocks */
    vregion  *vregions;
    onexit_fn onexit[MAX_ONEXIT];
    int    n_onexit;
    int    exiting;
    int    running;                      /* CPU exceptions now end this program */
    jmp_buf_t exit_jmp;
    int    exit_code;
    u32    last_error;
    int    errno_;
    char   outbuf[256];                  /* line buffer for stdout */
    int    outlen;
} process;

extern process *cur;

void *proc_alloc(size_t size);           /* 16-byte aligned, tracked */
void  proc_free(void *p);
void *proc_realloc(void *p, size_t size);
size_t proc_size(void *p);
int   proc_owns(void *p);
void  proc_flush_stdout(void);
void  proc_write(int fd, const char *s, size_t n);
void  proc_exit(int code) __attribute__((noreturn));
int   run_program(const char *cmdline);  /* returns exit code, or -1 */

/* ---- builtin DLL tables (kernel32.c, msvcrt.c) ---- */
typedef struct { const char *name; void *addr; } export_t;
typedef struct { const char *name; const export_t *exports; } dll_t;
extern const export_t kernel32_exports[];
extern const export_t msvcrt_exports[];
extern const export_t ntdll_exports[];
const dll_t *find_dll(const char *name);
void *find_export(const dll_t *dll, const char *name);

void  exc_program_fault(intr_frame *f);  /* cpu.c: a CPU exception inside the program */

/* ---- main.c ---- */
void sys_reset(int shutdown) __attribute__((noreturn));
void kmain(void);
void print_banner(void);

#endif
