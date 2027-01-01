/*
 * kapi.h - the Portals Core kernel interface for drivers, file systems and
 *          the GUI (KAPI version 1).
 *
 * ===========================================================================
 *  THE CONTRACT (short version) - read this first
 * ===========================================================================
 *  Who uses it: kernel-side code that is not part of core/src: everything in
 *  core/drivers/..., core/fs/... and the kernel half of core/win32/... (all
 *  that is compiled into BOOTX64.EFI). Include only "kapi.h" (build.sh passes
 *  -Isrc, so #include "kapi.h" works from any folder).
 *
 *  Build: build.sh compiles into the kernel every .c file found (recursively)
 *  under core/drivers/, core/fs/ and core/win32/NAME/kernel/ with the
 *  kernel's flags (freestanding C11, Microsoft x64 ABI, SSE allowed, no red
 *  zone). User-mode Win32 DLL code (user32/gdi32 halves that run in ring 3)
 *  goes under core/win32/NAME/user/ and is compiled into the user library
 *  portals.dll (see "USER-MODE DLLS" at the end of this file).
 *
 *  Execution model:
 *   - One address space per process; the kernel is mapped in all of them.
 *     Kernel memory below 4 GB is identity mapped (virtual == physical) and
 *     supervisor-only; ALL physical memory is also mapped at DMAP_BASE
 *     (phys_to_virt). Device memory must be mapped with map_mmio().
 *   - The kernel is not preempted: a thread in kernel code is switched out
 *     only when it blocks (kevent_wait, sleep_ms, ...) or returns to user
 *     mode. Interrupts stay on while kernel code runs. BUT the machine has
 *     several CPUs (SMP): other CPUs run kernel code at the same time, so
 *     any data shared between threads, or with an interrupt handler, needs a
 *     spinlock (spin_lock_irqsave when an interrupt handler also takes it).
 *     Never block while holding a spinlock.
 *   - Interrupt handlers run with interrupts off, on the interrupted thread's
 *     kernel stack (device interrupts are delivered to CPU 0): keep them
 *     short, never block, no big kmalloc. Wake threads with kevent_set().
 *     The kernel sends the EOI.
 *   - Blocking calls (kevent_wait, sleep_ms, blockdev I/O that waits for an
 *     interrupt) are allowed only in thread context (driver init/probe,
 *     kernel threads, system calls), never in interrupt handlers.
 *
 *  Stability promise: names, argument lists and struct fields marked
 *  "stable" below do not change in KAPI v1. New functions may be added.
 *  A folder under drivers/, fs/ or win32/NAME/{kernel,user}/ that does not
 *  compile is left out of the build with a warning (STRICT_EXTERNAL=1 makes
 *  build.sh fail instead), so the core always boots.
 *
 *  Boot order (main.c): cpu, memory, ACPI, timer, scheduler, other CPUs,
 *  PCI scan, PS/2 keyboard; then, in the first kernel thread (so drivers may
 *  block): every driver's init(), probe() for each PCI device (the first
 *  driver that returns 0 owns the device), fs_automount() over all block
 *  devices, \PORTALS\STARTUP.TXT and the shell.
 * ===========================================================================
 */
#ifndef PORTALS_KAPI_H
#define PORTALS_KAPI_H

#define KAPI_VERSION 1

/* ---- basic types (stable) ------------------------------------------------ */
typedef unsigned long long size_t;
typedef long long          ssize_t;
typedef unsigned long long uintptr_t;
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed char        s8;
typedef short              s16;
typedef int                s32;
typedef long long          s64;
typedef unsigned short     wchar;           /* Windows WCHAR is 16 bits */
#ifndef NULL
#define NULL ((void *)0)
#endif
#define WINAPI __attribute__((ms_abi))      /* every function uses the Microsoft x64 ABI anyway */
#define PAGE_SIZE 4096ull
#define KWAIT_INFINITE (~0ull)

/* ---- logging (stable) ---------------------------------------------------- */
/* kprintf: printf to the screen console and COM1 (%d %u %x %llx %s %ls %p ...).
 * klog("ahci", "port %d: %s\n", ...) prints "[ahci] port 0: ...". Safe from
 * thread context; avoid in interrupt handlers (slow). */
int  kprintf(const char *fmt, ...);
void klog(const char *subsystem, const char *fmt, ...);
void panic(const char *fmt, ...) __attribute__((noreturn));

/* ---- memory (stable) ----------------------------------------------------- */
/* Physical pages: contiguous, 4 KB aligned, zeroed, below 4 GB (so usable by
 * 32-bit DMA engines and directly addressable: the kernel pointer is the
 * physical address). Returns 0 if out of memory. */
u64   page_alloc(size_t pages);
void  page_free(u64 phys, size_t pages);
/* Kernel heap: 16-byte aligned; kzalloc zeroes. Physically contiguous only
 * inside one 4 KB page - use page_alloc for DMA buffers. */
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void  kfree(void *p);
/* Physical <-> kernel virtual. phys_to_virt works for every RAM address (it
 * uses the direct map at DMAP_BASE); virt_to_phys works for any kernel
 * pointer (heap, page_alloc, globals, map_mmio results). */
#define DMAP_BASE 0xFFFF800000000000ull
void *phys_to_virt(u64 phys);
u64   virt_to_phys(const void *virt);
/* Map device memory (PCI BARs, ...): uncached (map_mmio) or write-combining
 * (map_mmio_wc, for framebuffers). Any physical address, any size; the
 * result keeps the low 12 bits of phys. Mappings are permanent in v1.
 * Returns NULL if out of memory. */
void *map_mmio(u64 phys, size_t size);
void *map_mmio_wc(u64 phys, size_t size);

/* ---- port I/O and MMIO helpers (stable) ---------------------------------- */
static inline void outb(u16 port, u8 v)  { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outw(u16 port, u16 v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port)); }
static inline void outl(u16 port, u32 v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port)); }
static inline u8  inb(u16 port) { u8 v;  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u16 inw(u16 port) { u16 v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u32 inl(u16 port) { u32 v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u32  mmio_read32(volatile void *a)         { return *(volatile u32 *)a; }
static inline void mmio_write32(volatile void *a, u32 v) { *(volatile u32 *)a = v; }
static inline u64  mmio_read64(volatile void *a)         { return *(volatile u64 *)a; }
static inline void mmio_write64(volatile void *a, u64 v) { *(volatile u64 *)a = v; }
static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }
static inline void mb(void) { __asm__ volatile("mfence" ::: "memory"); }

/* ---- locks (stable) ------------------------------------------------------ */
typedef struct { volatile u32 locked; u32 cpu; } spinlock_t;
#define SPINLOCK_INIT { 0, 0 }
void spin_lock(spinlock_t *l);
void spin_unlock(spinlock_t *l);
/* The PS/2 controller has one data port for the keyboard and the mouse: whoever reads it holds this, with interrupts
 * off. Handlers only try; the one that sets a device up calls kbd_irq() afterwards for what they left. */
int  i8042_try(void);
void i8042_release(void);
void kbd_irq(void);

u64  spin_lock_irqsave(spinlock_t *l);              /* interrupts off + lock */
void spin_unlock_irqrestore(spinlock_t *l, u64 flags);

/* ---- time (stable) ------------------------------------------------------- */
u64  tick_ms(void);                 /* milliseconds since the timer started (1000 Hz) */
void sleep_ms(u64 ms);              /* blocks this thread; other threads run */
void udelay(u64 us);                /* busy wait; fine in interrupt handlers for a few us */
u64  filetime_now(void);            /* wall clock, 100 ns units since 1601 (Windows FILETIME) */

/* ---- wait / event primitive (stable) ------------------------------------- */
/* A kevent is the kernel's basic wait object (the same object backs Win32
 * events). Auto-reset: one waiter is released and the event resets.
 * Manual-reset: stays signalled until kevent_reset; releases everyone.
 * kevent_set may be called from interrupt handlers.
 * kevent_wait returns 0 when signalled, 1 on timeout, -1 if the thread is
 * being terminated (return to the caller quickly). */
struct kwaiter;
typedef struct kevent {
    int type;                       /* internal: object type */
    int refs;                       /* internal */
    struct kwaiter *waiters;        /* internal */
    int signaled;
    int manual_reset;
} kevent_t;
void kevent_init(kevent_t *e, int manual_reset, int signaled);
void kevent_set(kevent_t *e);
void kevent_reset(kevent_t *e);
int  kevent_wait(kevent_t *e, u64 timeout_ms);

/* Kernel threads: run fn(arg) in its own thread (kernel stack 16 KB).
 * Returns a thread id > 0, or -1. A kernel thread ends when fn returns. */
int  kthread_create(const char *name, void (*fn)(void *arg), void *arg);
void kthread_yield(void);

/* ---- PCI (stable) -------------------------------------------------------- */
/* The kernel enumerates all PCI functions at boot (ECAM from the ACPI MCFG
 * table, legacy ports 0xCF8/0xCFC if there is none) and sizes the BARs. */
#define PCI_BAR_IO       1          /* bar_flags[i] */
#define PCI_BAR_64       2
#define PCI_BAR_PREFETCH 4
typedef struct pci_dev {
    u16 segment; u8 bus, dev, fn;
    u16 vendor_id, device_id;
    u8  class_code, subclass, prog_if, revision;
    u8  header_type;                /* 0 = device, 1 = bridge */
    u8  irq_line, irq_pin;          /* firmware's legacy INTx routing (pin 0 = none) */
    u64 bar[6];                     /* physical address (memory) or port (I/O); 0 if unused */
    u64 bar_size[6];
    u8  bar_flags[6];
    struct driver *driver;          /* the driver that owns it, or NULL */
    void *driver_data;              /* for that driver */
} pci_dev_t;
int        pci_count(void);
pci_dev_t *pci_get(int index);                                   /* 0 .. pci_count()-1 */
pci_dev_t *pci_find(u16 vendor, u16 device, pci_dev_t *after);   /* 0xFFFF = any; after = NULL to start */
pci_dev_t *pci_find_class(u8 class_code, u8 subclass, int prog_if, pci_dev_t *after);   /* prog_if -1 = any */
u8   pci_read8(pci_dev_t *d, u16 off);
u16  pci_read16(pci_dev_t *d, u16 off);
u32  pci_read32(pci_dev_t *d, u16 off);
void pci_write8(pci_dev_t *d, u16 off, u8 v);
void pci_write16(pci_dev_t *d, u16 off, u16 v);
void pci_write32(pci_dev_t *d, u16 off, u32 v);
void pci_enable(pci_dev_t *d, int bus_master);      /* wake it (and its bridges), turn on memory + I/O decoding (+ DMA) */
int  pci_find_cap(pci_dev_t *d, u8 cap_id);          /* config offset of a capability, 0 if none */
void *pci_map_bar(pci_dev_t *d, int bar);            /* map_mmio of a memory BAR; NULL for I/O BARs */
void *pci_map_regs(pci_dev_t *d, int bar);           /* the same for registers, after pci_enable; NULL if the device does not answer */
int  pci_answers(pci_dev_t *d, volatile void *regs); /* 0 (and a log line) if its first register reads as all ones */

/* ---- interrupts (stable) ------------------------------------------------- */
/* Handlers run with interrupts off; the kernel sends the local APIC EOI
 * afterwards. Several handlers may share a vector (legacy level-triggered
 * lines): each must check whether its device interrupted. */
typedef void (*irq_handler_t)(int vector, void *ctx);
int irq_alloc_vector(void);                                       /* a free vector for MSI; -1 if none */
int irq_register(int vector, irq_handler_t h, void *ctx);         /* 0 ok */
int irq_register_isa(int isa_irq, irq_handler_t h, void *ctx);    /* routes the I/O APIC (ACPI overrides applied); returns the vector or -1 */
int irq_register_gsi(u32 gsi, int level, int active_low, irq_handler_t h, void *ctx);   /* returns the vector or -1 */
/* For PCI devices: MSI if the device has it, else its legacy INTx line
 * (level-triggered, active low, firmware's irq_line). Returns the vector or -1. */
int irq_register_pci(pci_dev_t *d, irq_handler_t h, void *ctx);
int pci_enable_msi(pci_dev_t *d, int vector);                     /* 0 ok, -1 no MSI capability */

/* ---- drivers (stable) ---------------------------------------------------- */
/* Declare a driver anywhere in kernel code:
 *     static driver_t ahci_driver = { "ahci", ahci_init, ahci_probe };
 *     KAPI_DRIVER(ahci_driver);
 * The linker collects every KAPI_DRIVER into one table (section .kdrv). At
 * boot the kernel calls init() of each driver (may be NULL; return value
 * only logged), then for every PCI function without a driver it calls each
 * driver's probe() (may be NULL); the first that returns 0 owns the device
 * (dev->driver is set). Non-PCI drivers (PS/2, ...) do their work in init. */
typedef struct driver {
    const char *name;
    int (*init)(void);
    int (*probe)(pci_dev_t *dev);
} driver_t;

/* KAPI v1.4: suspend to RAM (src/suspend.c). In S3 a device loses its state,
 * as after a reset; its driver registers how it gets it back. PCI
 * configuration space (BARs, command, MSI/MSI-X with their tables) is
 * restored for everybody before resume(). A driver that owns a PCI device
 * and registers nothing keeps the machine from sleeping. All in thread
 * context, 0 = ok; any may be NULL. "Frozen": no other thread runs, and none
 * is inside a driver except where it waits. */
typedef struct pm_dev {
    const char *name;
    pci_dev_t *pci;                 /* NULL: not a PCI device */
    int  order;                     /* PM_*: resumed in this order, suspended the other way round */
    const char *(*blocked)(void *ctx);  /* why it cannot sleep now, or NULL */
    int  (*quiesce)(void *ctx);     /* threads run: finish, take nothing new */
    int  (*suspend)(void *ctx);     /* frozen: stop DMA and interrupts */
    int  (*resume)(void *ctx);      /* frozen: program the device again */
    void (*thaw)(void *ctx);        /* threads run again (also after a refusal) */
    void *ctx;
    int  stage;                     /* suspend.c's */
    struct pm_dev *next;
} pm_dev_t;
#define PM_STORAGE 10
#define PM_DISPLAY 20
#define PM_INPUT   30
#define PM_USB     40
#define PM_AUDIO   50
#define PM_NET     60
#define PM_FILES   15               /* the file systems: quiesced after the USB sticks went, before the disks */
void pm_register(pm_dev_t *p);      /* p stays */
#define KAPI_DRIVER(d) \
    __attribute__((used, section(".kdrv$m"))) static driver_t *const kapi_drv_##d = &(d)

/* ---- block devices (stable) ---------------------------------------------- */
/* A disk driver fills a blockdev_t (kmalloc'd or static, never freed) and
 * registers it. read/write run in thread context and may block; buffers are
 * kernel memory (any alignment; drivers bounce if they need to). Return 0
 * on success, a negative number on error. */
typedef struct blockdev {
    char name[16];                  /* "ahci0", "nvme0", "ram0" ... */
    u64  sectors;                   /* number of sectors */
    u32  sector_size;               /* bytes, usually 512 */
    int  readonly;
    int (*read)(struct blockdev *bd, u64 lba, u32 count, void *buf);
    int (*write)(struct blockdev *bd, u64 lba, u32 count, const void *buf);
    void *priv;                     /* driver data */
} blockdev_t;
int         blockdev_register(blockdev_t *bd);    /* returns its index */
/* KAPI v1.1 (hot-plug, drivers/usb): the device behind bd is gone (USB stick
 * pulled out). Its drive letter (if mounted) is removed at once and the
 * index is reused by a later blockdev_register. The driver keeps bd
 * allocated and fails its read/write from now on. Thread context. */
#define KAPI_BLOCKDEV_REMOVE 1
void        blockdev_remove(blockdev_t *bd);
int         blockdev_count(void);
blockdev_t *blockdev_get(int index);
blockdev_t *blockdev_find(const char *name);

/* ---- file systems (stable) ----------------------------------------------- */
/* A file system driver registers a filesystem_t. fs_automount() (at boot,
 * and again whenever a block device is registered later) calls mount() of
 * every file system for every block device not yet mounted; mount() looks at
 * the device (it may parse the partition table itself: start_lba is 0 for a
 * whole disk) and returns 0 and its private state if it recognises it.
 * The volume then gets the next free drive letter starting at C:. Paths
 * given to the other callbacks are relative to the volume root, with '\'
 * separators and no drive letter, e.g. "PORTALS\APPS\hello.exe".
 * Callbacks run in thread context and may block. Negative = error. */
#define FS_O_READ   1
#define FS_O_WRITE  2
#define FS_O_CREATE 4
#define FS_O_TRUNC  8
typedef struct fs_dirent { char name[256]; u64 size; u32 attributes; u64 mtime; } fs_dirent_t;   /* attributes: Windows FILE_ATTRIBUTE_* */
typedef int (*fs_dirent_fn)(const fs_dirent_t *e, void *ctx);   /* return non-zero to stop */
typedef struct filesystem {
    const char *name;                                             /* "fat32" */
    int   (*mount)(blockdev_t *bd, u64 start_lba, void **vol);
    int   (*open)(void *vol, const char *path, int flags, void **file);
    s64   (*read)(void *file, u64 offset, void *buf, u64 n);
    s64   (*write)(void *file, u64 offset, const void *buf, u64 n);
    u64   (*size)(void *file);
    void  (*close)(void *file);
    int   (*readdir)(void *vol, const char *path, fs_dirent_fn fn, void *ctx);
} filesystem_t;
int  fs_register(const filesystem_t *fs);
void fs_automount(void);
/* Mounted volumes, for the kernel's future file API and the shell. */
typedef struct volume { char letter; const filesystem_t *fs; void *vol; blockdev_t *bd; } volume_t;
volume_t *fs_volume(char letter);                                 /* NULL if not mounted */

/* ---- framebuffer and input events, for the GUI (stable) ------------------ */
typedef struct fb_info {
    void *base;                     /* kernel virtual address of pixel (0,0) */
    u64  phys;                      /* physical address */
    u32  width, height, stride;     /* stride in pixels; 32 bits per pixel */
    u32  rshift, gshift, bshift;    /* bit positions of red, green, blue */
} fb_info_t;
const fb_info_t *fb_get(void);      /* NULL if the machine has no linear framebuffer */
/* The text console draws on the framebuffer until a GUI takes it over;
 * after con_release_screen(1) console text goes only to COM1 (and to the
 * console buffer); con_release_screen(0) gives the screen back (redraws). */
void con_release_screen(int release);

/* Input events. Keyboard and mouse drivers push events (also from
 * interrupt handlers); the GUI pulls them. The queue holds 256 events;
 * when it is full the oldest are dropped. Keyboard drivers push the keys of
 * a US keyboard; input_push applies the user's layout (win32/nls/kernel/
 * kbd.c) and also feeds the text console. */
#define INPUT_KEY   1
#define INPUT_MOUSE 2
#define KMOD_SHIFT 1
#define KMOD_CTRL  2
#define KMOD_ALT   4
#define KMOD_CAPS  8
#define KMOD_INJECTED 0x80              /* made by a program (SendInput), not by a device: never reaches a secure desktop */
typedef struct input_event {
    u8  type;                       /* INPUT_KEY or INPUT_MOUSE */
    u8  pressed;                    /* key: 1 down, 0 up; mouse: flags (INPUT_MOUSE_ABSOLUTE) */
    u8  buttons;                    /* mouse: bit 0 left, 1 right, 2 middle (current state) */
    u8  mods;                       /* KMOD_* at the time of the event */
    u16 vk;                         /* key: Windows virtual-key code (VK_RETURN = 0x0D, 'A' = 0x41 ...) */
    u16 scancode;                   /* key: set 1 make code, 0xE0xx for extended keys */
    u32 ch;                         /* key: Unicode character it types, 0 if none */
    s32 dx, dy, dz;                 /* key: dx = a second character (an accent and a letter it does not fit), or 0; mouse: movement (dy > 0 = down), wheel (> 0 = away from the user) */
    u64 time_ms;                    /* tick_ms() when it happened */
} input_event_t;
/* KAPI v1.1: absolute pointers (USB tablet, VM integration): a mouse event
 * with pressed & INPUT_MOUSE_ABSOLUTE carries the pointer position in dx, dy
 * as 0..65535 across the whole screen (like Windows MOUSEEVENTF_ABSOLUTE);
 * the consumer scales it to its screen size. buttons and dz as usual. */
#define INPUT_MOUSE_ABSOLUTE 1
/* KAPI v1.3 (touchpads, drivers/input/ptp.c): more flags in `pressed` of a
 * mouse event that only scrolls. INPUT_MOUSE_HIRES: dz is in Windows
 * WHEEL_DELTA units (120 = one notch) instead of notches, for smooth
 * scrolling. INPUT_MOUSE_HWHEEL: dz scrolls horizontally (WM_MOUSEHWHEEL;
 * > 0 = to the right). */
#define INPUT_MOUSE_HIRES  2
#define INPUT_MOUSE_HWHEEL 4
void input_push(const input_event_t *ev);
/* KAPI v1.1 (keyboard drivers other than PS/2, e.g. USB): a typed character
 * for the text console (also from interrupt handlers; 3 = Ctrl+C; input_push
 * does it for keys), and whether a GUI owns the screen (then keys go only to input_push). */
void con_input_push(u8 c);
int  con_screen_released(void);
int  input_poll(input_event_t *ev);                   /* 1 if an event was taken, 0 if none */
int  input_wait(input_event_t *ev, u64 timeout_ms);   /* blocks; 1 = got one, 0 = timeout */

/* ---- hooks for the GUI (proposed for KAPI v1.1) --------------------------- */
/* Called in the ending thread, before its address space goes (thread context). */
#define KAPI_THREAD_EXIT_HOOK 1
typedef void (*kapi_thread_exit_fn)(u32 tid, u32 pid, int last_in_process);
int  kapi_on_thread_exit(kapi_thread_exit_fn fn);
/* A shell command implemented by a kernel module; fn runs in the shell's thread. */
#define KAPI_SHELL_COMMANDS 1
int  kapi_shell_command(const char *name, const char *help, void (*fn)(const char *args));
/* Start a program from \PORTALS\APPS ("name args"); returns its pid, 0 on failure. */
#define KAPI_PROCESS_START 1
u32  kapi_process_start(const char *cmdline);
/* Power off (shutdown = 1) or restart; returns only if both failed. */
void kapi_power(int shutdown);

/* ---- displays (proposed for KAPI v1.2; drivers in core/drivers/gpu/) ----- */
/* A display driver (virtio-gpu, Bochs/QEMU std VGA, VMware SVGA II, ...)
 * fills a display_t (never freed) and registers it. The kernel always has
 * at least the firmware's GOP framebuffer as display "gop0" (no mode
 * changes). display_primary() is the screen the desktop uses: the adapter
 * that scans out the firmware's framebuffer if a driver owns it, else the
 * first registered driver, else gop0. Only one client drives a display at
 * a time (the GUI while the desktop is on, the text console otherwise); the
 * operations run in thread context, may poll the device but never block on
 * another thread, so they can be called under a spinlock.
 *  - get_modes: the modes the adapter + monitor can show (EDID modes are
 *    flagged; DMODE_PREFERRED = the monitor's preferred mode).
 *  - set_mode: change resolution (refresh 0 = any). On success d->mode and
 *    d->fb describe the new framebuffer (pitch = fb.stride pixels, format =
 *    the shifts; 32 bits per pixel). The old framebuffer is gone.
 *  - present: the rectangles of fb that changed ("damage"). NULL when the
 *    adapter scans fb out directly (DCAP_PRESENT not set).
 *  - cursor_image / cursor_move: hardware cursor plane (DCAP_CURSOR): a
 *    straight (not premultiplied) ARGB image up to 64x64; argb NULL hides it.
 *  - read_edid: the monitor's EDID (DCAP_EDID).
 * The text console draws into fb_get() (the firmware's mode, or the first
 * driver's mode if there was no firmware framebuffer): before giving the
 * screen back (con_release_screen(0)) a client that changed the mode of a
 * boot_display sets fb_get()'s width x height again.
 * Events (display_event, from drivers; listeners run in thread context):
 * DISPLAY_EV_HOTPLUG (connected/modes changed), DISPLAY_EV_FRAME (a present
 * reached the screen: frame_done is set too; with DCAP_VSYNC it is the
 * device's own completion, otherwise it is signalled when present returns). */
#define KAPI_DISPLAY 1
typedef struct display_mode { u16 width, height, refresh, flags; } display_mode_t;   /* refresh in Hz */
#define DMODE_PREFERRED 1
#define DMODE_EDID      2
#define DMODE_CURRENT   4
typedef struct display_rect { int x, y, w, h; } display_rect_t;
#define DCAP_MODESET 0x01           /* set_mode can change the resolution */
#define DCAP_PRESENT 0x02           /* present() must be called after drawing */
#define DCAP_CURSOR  0x04           /* hardware cursor */
#define DCAP_VSYNC   0x08           /* frame-done comes from the device */
#define DCAP_HOTPLUG 0x10           /* outputs can come and go (DISPLAY_EV_HOTPLUG) */
#define DCAP_EDID    0x20           /* read_edid works */
#define DCAP_FB_RAM  0x40           /* fb is ordinary cached RAM (reading it is fast) */
#define DISPLAY_EV_HOTPLUG 1
#define DISPLAY_EV_FRAME   2
#define DISPLAY_EV_MODE    3        /* the mode changed (sent by the registry after set_mode via display_set_mode) */
typedef struct display {
    char name[16];                  /* "virtio-gpu0", "bochs0", "vmsvga0", "gop0" */
    const char *desc;               /* "QEMU virtio-gpu (2D)" */
    u32  caps;                      /* DCAP_* */
    int  connected;                 /* a monitor is attached to the output */
    display_mode_t mode;            /* current mode (width 0: not set yet) */
    fb_info_t fb;                   /* current framebuffer */
    u32  max_width, max_height;     /* largest mode */
    u64  vram_size;                 /* bytes usable for framebuffers (0 = system RAM) */
    int  boot_display;              /* it shows the firmware's framebuffer (the console's) */
    kevent_t frame_done;            /* auto-reset, set after each present that reached the screen */
    u64  frames, present_pixels;    /* statistics: presents and pixels sent */
    int  (*get_modes)(struct display *d, display_mode_t *out, int max);
    int  (*set_mode)(struct display *d, u32 width, u32 height, u32 refresh);
    void (*present)(struct display *d, const display_rect_t *r, int n);
    int  (*cursor_image)(struct display *d, const u32 *argb, int w, int h, int hotx, int hoty);
    void (*cursor_move)(struct display *d, int x, int y);
    int  (*read_edid)(struct display *d, u8 *buf, int len);
    void *priv;                     /* driver data */
    /* KAPI v1.2 addition (KAPI_DISPLAY_BACKLIGHT): optional, NULL if the
     * output has no backlight control (desktop monitors, VMs). Laptop panel
     * brightness: level 0..100 sets it (0 = dimmest, never fully dark), a
     * negative level only asks; returns the level now (0..100) or -1. Thread
     * context; polls registers only. Shell command: brightness [N]. */
    int  (*set_backlight)(struct display *d, int level);
} display_t;
#define KAPI_DISPLAY_BACKLIGHT 1
int        display_register(display_t *d);           /* returns its index */
int        display_count(void);
display_t *display_get(int index);
display_t *display_primary(void);                    /* NULL only without any screen */
int        display_set_mode(display_t *d, u32 w, u32 h, u32 refresh);   /* set_mode + DISPLAY_EV_MODE */
void       display_event(display_t *d, int ev);      /* drivers: tell the listeners */
int        display_listen(void (*fn)(display_t *d, int ev));            /* up to 8 listeners */

/* ---- system call extension (stable) -------------------------------------- */
/* Kernel halves of user-mode DLLs (win32k-style: user32/gdi32) add system
 * calls with numbers 0x1000..0x1FFF (0..0xFFF belong to the core). Ranges
 * in use: 0x1000.. user32/gdi32 (win32/gui), 0x1800..0x18FF sockets
 * (net/sock_sys.h), 0x1900..0x19FF the Win32 file API (fs/win32/files_abi.h:
 * CreateFile, ReadFile, FindFirstFile, current directory, drives ...),
 * 0x1A00..0x1A3F the registry (src/cm_abi.h: Nt*Key for ntdll/advapi32),
 * 0x1B00..0x1BFF security, message ports (LPC) and the event log (src/se_abi.h),
 * 0x1C00..0x1CFF sound (win32/winmm/wave_abi.h: waveOut/waveIn streams,
 * Beep, MessageBeep, master volume; drivers/audio), 0x1D00..0x1D0F power
 * (drivers/acpi/power_sys.c: battery and AC status, standby), 0x1E00..0x1E0F
 * the console host, 0x1E10 network adapters (iphlpapi), 0x1E40 3D on the
 * graphics card (win32/gpu3d/gpu3d_abi.h: GPU3D_SYS (op, a, b, c) - info, open,
 * close, buffers, submit, wait; kernel half drivers/gpu/intel/intel_gt.c), 0x1E60 game
 * controllers and raw input (win32/xinput/gamepad_abi.h; drivers/input/gamepad_sys.c),
 * 0x1E70 setup (drivers/setup/setup_abi.h), 0x1840 sockets as
 * handles (net/sockobj.h), 0x1F00..0x1F1F asynchronous I/O, pipes, jobs and
 * CreateProcess (src/kio_abi.h). The
 * handler gets up to 6 arguments (the user stub uses the Windows convention:
 * mov r10, rcx; mov eax, NR; syscall) and its return value goes to RAX.
 * It runs in the calling thread with interrupts on, may block, and must
 * check every user pointer with user_ok() or (better) use copy_from_user /
 * copy_to_user - another thread of the program may free that memory at any
 * time. Handles of the calling process: see core.h (handle_add/handle_get). */
typedef u64 (*ksyscall_fn)(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6);
int ksyscall_register(u32 nr, ksyscall_fn fn);        /* 0 ok, -1 taken or out of range */
int user_ok(const void *uaddr, size_t len, int write);    /* 1 if the current process may access it */
int kapi_caller_is_elevated(void);                    /* se.c: 1 = an administrator with the full token (or the kernel) */
int copy_from_user(void *dst, const void *usrc, size_t n);  /* 0 ok, -1 bad address */
int copy_to_user(void *udst, const void *src, size_t n);
u32 current_pid(void);
u32 current_tid(void);

/* ---- strings (the kernel's own small libc) -------------------------------- */
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *d, const char *s);
char  *strncpy(char *d, const char *s, size_t n);
int    fmt_snprintf(char *buf, size_t size, const char *fmt, ...);

/*
 * ===========================================================================
 *  USER-MODE DLLS (for the GUI agent)
 * ===========================================================================
 *  Programs run in ring 3. Their Win32 imports resolve against the user
 *  library portals.dll (built by build.sh from core/src/user/ plus every .c
 *  file under core/win32/NAME/user/), which each process gets mapped at
 *  0x7FF000000000. A user-mode DLL implementation registers its export
 *  table with
 *      static const export_t user32_exports[] = { { "MessageBoxA", (void *)MessageBoxA }, ..., { 0, 0 } };
 *      USER_DLL(user32, "user32.dll", user32_exports);
 *  (declared in core/src/user/user.h, which user-mode code includes instead
 *  of kapi.h). Functions must be WINAPI (Microsoft ABI, the default on this
 *  compiler). Privileged work goes through system calls 0x1000..0x1FFF:
 *  declare a stub with  USER_SYSCALL(NtUserFoo, 0x1001)  (user.h) and
 *  register the kernel half with ksyscall_register(0x1001, fn).
 * ===========================================================================
 */
#endif
