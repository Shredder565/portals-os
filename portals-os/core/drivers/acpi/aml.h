/*
 * aml.h - the Portals ACPI Machine Language interpreter (drivers/acpi/).
 *
 * Our own interpreter (no ACPICA): it loads the DSDT and the SSDTs into a
 * namespace, runs the tables' top-level code, and evaluates control methods
 * on demand. It executes the byte code directly (no parse tree): methods are
 * kept as byte ranges and run when called; skipped branches are stepped over
 * with their PkgLength.
 *
 * Users: drivers/acpi (events, EC, power devices), drivers/i2c and
 * drivers/input (I2C HID on ACPI-enumerated controllers). Every public
 * function takes the interpreter lock (one AML thread at a time, like the
 * Windows ACPI driver's serialisation) and, in the kernel, runs the
 * interpreter on its own large stack. Never call these from an interrupt
 * handler, or from inside an address space handler (it holds the lock).
 *
 * The same files build on the host for tests (tests/acpi/run.sh): the
 * operating-system services the interpreter needs are the aml_os_* functions
 * below (kernel: acpi_os.c; host: tests/acpi/host_os.c).
 */
#ifndef PORTALS_AML_H
#define PORTALS_AML_H
#include "kapi.h"

/* Cross-folder users (drivers/i2c, drivers/input, drivers/usb) declare these
 * weak, so a folder that does not compile cannot break the link. */
#ifdef AML_IMPL
#define AML_API
#else
#define AML_API __attribute__((weak))
#endif

typedef struct aml_node aml_node;
typedef struct aml_obj aml_obj;

/* object types: the ACPI ObjectType() numbers */
enum {
    AML_UNINIT = 0, AML_INT = 1, AML_STR = 2, AML_BUF = 3, AML_PKG = 4, AML_FIELD = 5, AML_DEVICE = 6,
    AML_EVENT = 7, AML_METHOD = 8, AML_MUTEX = 9, AML_REGION = 10, AML_POWERRES = 11, AML_PROCESSOR = 12,
    AML_THERMAL = 13, AML_BUFFIELD = 14, AML_DDB = 15, AML_DEBUG = 16,
    AML_REF = 20,                    /* internal: a reference (RefOf, Index, a name in a package) */
    AML_SCOPE = 21,                  /* internal: \_SB, \_GPE ... (no object of their own) */
    AML_ALIAS = 22,                  /* internal: Alias() */
};

/* address spaces (OperationRegion) */
#define AML_SPACE_MEM    0
#define AML_SPACE_IO     1
#define AML_SPACE_PCI    2
#define AML_SPACE_EC     3
#define AML_SPACE_SMBUS  4
#define AML_SPACE_CMOS   5
#define AML_SPACE_PCIBAR 6
#define AML_SPACE_IPMI   7
#define AML_SPACE_GPIO   8
#define AML_SPACE_GSBUS  9
#define AML_SPACE_PCC    10

typedef struct aml_value {           /* a plain copy of a simple result for C callers */
    int type;                        /* AML_INT, AML_STR, AML_BUF, AML_PKG (others: just the type) */
    u64 ival;
    u32 len;                         /* string length / buffer length / package count */
    const u8 *data;                  /* string (NUL-terminated) or buffer bytes, valid while the object lives */
} aml_value;

/* ---- the interpreter ---------------------------------------------------------- */
AML_API int  aml_init(void);                                       /* empty namespace with the predefined objects */
AML_API int  aml_load_table(const void *table, const char *what);   /* DSDT or SSDT (with its header); 0 ok */
AML_API aml_node *aml_root(void);
/* Find a node: absolute ("\\_SB.PCI0") or relative to scope (no search rules). */
AML_API aml_node *aml_find(aml_node *scope, const char *path);
/* Evaluate scope.path (path NULL or "": scope itself). Methods are called with
 * the arguments (owned by the caller), anything else returns its value
 * (fields are read). *result (may be NULL) gets a reference: aml_unref it.
 * Returns 0, or -1 (not found / error in the method). */
AML_API int  aml_eval(aml_node *scope, const char *path, aml_obj **args, int nargs, aml_obj **result);
AML_API int  aml_eval_int(aml_node *scope, const char *path, u64 *out);   /* integer result */
AML_API int  aml_exists(aml_node *scope, const char *path);
/* objects */
AML_API aml_obj *aml_new_int(u64 v);
AML_API aml_obj *aml_new_str(const char *s);
AML_API aml_obj *aml_new_buf(const void *data, u32 len);
AML_API aml_obj *aml_new_pkg(u32 n);
AML_API void aml_pkg_set(aml_obj *pkg, u32 i, aml_obj *elem);     /* takes the reference */
AML_API void aml_unref(aml_obj *o);
AML_API void aml_get(aml_obj *o, aml_value *v);                    /* describe an object (no reference taken) */
AML_API aml_obj *aml_pkg_elem(aml_obj *pkg, u32 i);                /* borrowed; names resolved to their value's object */
AML_API aml_node *aml_pkg_elem_node(aml_obj *pkg, u32 i);          /* a package element that names an object */
AML_API int  aml_pkg_int(aml_obj *pkg, u32 i, u64 *v);             /* 0 ok */
/* namespace */
AML_API const char *aml_name(aml_node *n);                         /* the 4-character segment ("_SB_") */
AML_API int  aml_path(aml_node *n, char *buf, int size);           /* "\\_SB_.PCI0.LPCB" */
AML_API aml_node *aml_parent(aml_node *n);
AML_API aml_node *aml_child(aml_node *n, aml_node *after);         /* children in order; after NULL = first */
AML_API int  aml_type(aml_node *n);
/* Depth-first walk below start: fn returns 0 continue, 1 skip children, -1 stop. */
AML_API void aml_walk(aml_node *start, int (*fn)(aml_node *n, int depth, void *ctx), void *ctx);
/* Device identification: _HID or one of _CID equals id ("PNP0C0A", "ACPI0003";
 * EISA ids are compared in their text form). */
AML_API int  aml_match_id(aml_node *dev, const char *id);
AML_API int  aml_hid(aml_node *dev, char *buf, int size);          /* _HID as text */
AML_API u32  aml_sta(aml_node *dev);                               /* _STA (0x0F without one) */
/* _DSM: uuid as the 16 bytes of the ToUUID buffer */
AML_API int  aml_dsm(aml_node *dev, const u8 uuid[16], u64 rev, u64 func, aml_obj *arg, aml_obj **result);
void aml_uuid(const char *text, u8 out[16]);                        /* "3cdff6f7-4267-4555-ad05-b30a3d8938de" */

/* Address space handlers (EC, ...). Installing one runs _REG(space, 1) of every
 * device with a region of that space. width in bits (8..64). Return 0 ok. */
typedef int (*aml_region_fn)(void *ctx, aml_node *region, int write, u64 addr, int width, u64 *value);
AML_API int  aml_install_region_handler(int space, aml_region_fn fn, void *ctx);
/* Run _REG(space, 1) for the default spaces (memory, I/O, PCI) - after loading. */
AML_API void aml_reg_defaults(void);
/* Notify() from AML: every call goes to this one callback (acpi.c queues them
 * for its worker thread; never call the interpreter from it). */
AML_API void aml_set_notify_callback(void (*fn)(aml_node *n, u32 value, void *ctx), void *ctx);
/* \_SB._INI, then _STA/_INI of every device (ACPI order). Returns devices initialised. */
AML_API int  aml_init_devices(void);

/* statistics, debugging */
typedef struct aml_stats {
    u32 nodes, methods, devices, tables, objects_live;
    u32 load_errors, eval_errors, loop_timeouts, unknown_ops;
    u64 ops;                         /* opcodes executed */
} aml_stats_t;
AML_API void aml_get_stats(aml_stats_t *s);
extern int aml_debug;                /* 1: Debug object stores and errors; 2: also every method call */
AML_API int aml_last_error(char *buf, int size);

/* ---- resources (_CRS / _PRS buffers) ----------------------------------------------- */
enum { AML_RES_IRQ = 1, AML_RES_IO, AML_RES_MEM, AML_RES_ADDR, AML_RES_GPIO, AML_RES_I2C, AML_RES_DMA,
       AML_RES_SPI, AML_RES_UART, AML_RES_REG, AML_RES_VENDOR };
typedef struct aml_res {
    int type;
    u64 base, len;                   /* IO/MEM/ADDR: range (min, length); IRQ: base = first IRQ */
    u32 irqs[8]; int nirq;           /* IRQ / Extended IRQ / GPIO pins */
    u8  level, active_low, shared, wake;   /* IRQ, GPIO interrupt */
    u8  addr_type;                   /* ADDR: 0 memory, 1 I/O, 2 bus number */
    u8  gpio_int;                    /* GPIO: 1 = GpioInt, 0 = GpioIo */
    u16 i2c_addr; u32 i2c_speed; u8 i2c_10bit;   /* I2C serial bus */
    char source[64];                 /* resource source (controller path) for GPIO/I2C/ExtIRQ */
} aml_res;
/* Parse a resource template; returns the number of entries (up to max). */
AML_API int aml_parse_res(const u8 *buf, u32 len, aml_res *out, int max);
/* Evaluate dev._CRS and parse it. */
AML_API int aml_crs(aml_node *dev, aml_res *out, int max);

/* ---- operating-system services the interpreter needs ---------------------------------- */
u64  aml_os_mem_read(u64 phys, int width);
void aml_os_mem_write(u64 phys, int width, u64 v);
u64  aml_os_io_read(u32 port, int width);
void aml_os_io_write(u32 port, int width, u64 v);
u64  aml_os_pci_read(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width);
void aml_os_pci_write(u16 seg, u8 bus, u8 dev, u8 fn, u16 off, int width, u64 v);
void aml_os_sleep(u32 ms);
void aml_os_stall(u32 us);
u64  aml_os_ms(void);                /* milliseconds since start */
u64  aml_os_timer100ns(void);        /* the Timer opcode */
void aml_os_log(const char *fmt, ...);
void aml_os_lock(void);              /* interpreter lock */
void aml_os_unlock(void);
int  aml_os_global_lock(int acquire);   /* the FACS global lock: 0 ok */
const void *aml_os_find_table(const char sig[4], const char *oem, const char *oem_table);   /* LoadTable/DataRegion */
/* run fn(arg) on the interpreter's own stack (kernel) or directly (host) */
u64  aml_os_call(u64 (*fn)(void *arg), void *arg);

#endif
