/*
 * user.h - shared declarations of portals.dll, the user-mode library every
 * program gets (the Portals versions of ntdll, kernel32 and the C runtime).
 *
 * portals.dll runs in ring 3 inside each process. Privileged work goes to
 * the kernel through system calls (sys.S, numbers in ../ntdefs.h). User-mode
 * DLL code of other parts of Portals (core/win32/<x>/user/) includes this
 * file and registers its export table with USER_DLL (see ../kapi.h).
 *
 * These sources are compiled twice: for 64-bit programs (portals.dll, in the
 * kernel's file) and, with an i386 compiler, for 32-bit ones (portals32.dll).
 * What to keep in mind for that:
 *   - u64 is a number of 64 bits. What is as wide as a pointer - SIZE_T,
 *     ULONG_PTR, addresses in structures a program sees - is uptr;
 *   - handles have the type khandle (-1 is 64 bits of ones for the kernel, a
 *     pointer is not extended like that);
 *   - system calls take u64 and structures of fixed-size fields. A stub is
 *     called with KCALL(stub, args...), which widens each argument by its type;
 *   - the C runtime's functions are cdecl there and all others stdcall: files
 *     of the C runtime say #define CRT_SOURCE before they include this file;
 *   - offsets into the TEB, the PEB and the process parameters: the names below.
 * tests/wow64/abi.py compares every exported function and its structures with
 * the mingw-w64 headers for both compilers.
 */
#ifndef PORTALS_USER_H
#define PORTALS_USER_H

#define PORTALS_USER 1
#ifdef __i386__
typedef unsigned int       size_t;
typedef int                ssize_t;
typedef unsigned int       uintptr_t;
typedef unsigned int       uptr;            /* as wide as a pointer: SIZE_T, ULONG_PTR */
typedef int                sptr;
typedef struct khandle_   *khandle;
#define STDCALL __attribute__((stdcall))
#define CRTAPI  __attribute__((cdecl))
#define THISCALL __attribute__((thiscall))  /* member functions of C++ classes */
#define ON64(a, b) b                        /* a in the 64-bit portals.dll, b in the 32-bit one */
#else
typedef unsigned long long size_t;
typedef long long          ssize_t;
typedef unsigned long long uintptr_t;
typedef unsigned long long uptr;
typedef long long          sptr;
typedef void              *khandle;
#define STDCALL __attribute__((ms_abi))
#define CRTAPI  __attribute__((ms_abi))
#define THISCALL __attribute__((ms_abi))
#define ON64(a, b) a
#endif
/* padding that is there only because a pointer follows: PAD64(name) u32 in the 64-bit layout, nothing in the 32-bit one */
#ifdef __i386__
#define PAD64(n)
#else
#define PAD64(n) u32 n;
#endif
#ifdef __i386__
#define PACKED86 __attribute__((packed))    /* structures of shellapi.h, commdlg.h: packed for 32-bit programs only */
#else
#define PACKED86
#endif
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed char        s8;
typedef short              s16;
typedef int                s32;
typedef long long          s64;
typedef unsigned short     wchar;
typedef __builtin_va_list  va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)
#define va_copy(d, s)  __builtin_va_copy(d, s)
#define NULL ((void *)0)
#ifdef CRT_SOURCE
#define WINAPI CRTAPI
#else
#define WINAPI STDCALL
#endif
#define PORTALS_VERSION "0.3.0"
#define PAGE_SIZE 4096ull
/* The ANSI and OEM code pages: UTF-8, like Windows 11 with "Use Unicode
 * UTF-8 for worldwide language support" - the A functions (files.c), the
 * command line, the environment and the console all use UTF-8. Code
 * pages 1252 and 437 are available by number. */
#define PORTALS_ACP   65001
#define PORTALS_OEMCP 65001

#include "../ntdefs.h"

/* ---- system call stubs (sys.S) ---- */
#ifdef __i386__
u64 kcall(u32 nr, const u64 *args);         /* sys32.S: six arguments */
/* An argument as the kernel wants it: a handle sign-extended (-1 stays -1), an address with WOW_HIGH above it (not NULL, atoms and resource
 * numbers: below 64 KB nothing is ever mapped), numbers as they are. */
#define KA_(x, is_ptr, is_handle) ({ __auto_type x_ = (x); \
    _Static_assert(!__builtin_types_compatible_p(__typeof__(x_), khandle *) && !__builtin_types_compatible_p(__typeof__(x_), void **), "the kernel writes 64 bits there"); \
    (is_handle) ? (u64)(s64)(long)__builtin_choose_expr(is_ptr, x_, 0) : \
    (is_ptr) ? ((u32)__builtin_choose_expr(is_ptr, x_, 0) > 0xFFFF ? (u64)WOW_HIGH << 32 | (u32)__builtin_choose_expr(is_ptr, x_, 0) : (u32)__builtin_choose_expr(is_ptr, x_, 0)) : \
    (u64)__builtin_choose_expr(is_ptr, 0, x_); })
#define KA(x) KA_(x, __builtin_classify_type(x) == 5, __builtin_types_compatible_p(__typeof__(({ __auto_type y_ = (x); y_; })), khandle))
#define KCALL6_(nr, a, b, c, d, e, f, ...) kcall(nr, (const u64[6]){ KA(a), KA(b), KA(c), KA(d), KA(e), KA(f) })
#define KCALLNR(nr, ...) KCALL6_(nr, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define KCALL(stub, ...) KCALLNR(stub##_nr, ##__VA_ARGS__)
#define sys_exit_thread(code)  ({ KCALLNR(SYS_EXIT_THREAD, code); __builtin_unreachable(); })
#define sys_exit_process(code) ({ KCALLNR(SYS_EXIT_PROCESS, code); __builtin_unreachable(); })
#define sys_write(...)         KCALLNR(SYS_WRITE, __VA_ARGS__)
#define sys_readline(...)      (s64)KCALLNR(SYS_READLINE, __VA_ARGS__)
#define sys_console(...)       KCALLNR(SYS_CONSOLE, __VA_ARGS__)
#define sys_vm_alloc(...)      (u32)KCALLNR(SYS_VM_ALLOC, __VA_ARGS__)
#define sys_vm_free(...)       KCALLNR(SYS_VM_FREE, __VA_ARGS__)
#define sys_vm_protect(...)    KCALLNR(SYS_VM_PROTECT, __VA_ARGS__)
u64 sys_vm_query(u64 addr, void *mbi);      /* wow32.c: MEMORY_BASIC_INFORMATION in the 64-bit layout, with 32-bit addresses */
#define sys_time(...)          KCALLNR(SYS_TIME, __VA_ARGS__)
#define sys_sleep(...)         KCALLNR(SYS_SLEEP, __VA_ARGS__)
#define sys_create_event(...)  KCALLNR(SYS_CREATE_EVENT, __VA_ARGS__)
#define sys_event_op(...)      KCALLNR(SYS_EVENT_OP, __VA_ARGS__)
#define sys_create_mutex(...)  KCALLNR(SYS_CREATE_MUTEX, __VA_ARGS__)
#define sys_release_mutex(...) KCALLNR(SYS_RELEASE_MUTEX, __VA_ARGS__)
#define sys_create_sem(...)    KCALLNR(SYS_CREATE_SEM, __VA_ARGS__)
#define sys_release_sem(...)   KCALLNR(SYS_RELEASE_SEM, __VA_ARGS__)
#define sys_wait(...)          KCALLNR(SYS_WAIT, __VA_ARGS__)
#define sys_close(...)         KCALLNR(SYS_CLOSE, __VA_ARGS__)
#define sys_duplicate(...)     KCALLNR(SYS_DUPLICATE, __VA_ARGS__)
#define sys_create_thread(...) KCALLNR(SYS_CREATE_THREAD, __VA_ARGS__)
#define sys_create_process(...) KCALLNR(SYS_CREATE_PROCESS, __VA_ARGS__)
#define sys_exit_code(...)     KCALLNR(SYS_EXIT_CODE, __VA_ARGS__)
#define sys_terminate(...)     KCALLNR(SYS_TERMINATE, __VA_ARGS__)
#define sys_futex_wait(...)    KCALLNR(SYS_FUTEX_WAIT, __VA_ARGS__)
#define sys_futex_wake(...)    KCALLNR(SYS_FUTEX_WAKE, __VA_ARGS__)
#define sys_fatal(rec, ctx)    ({ KCALLNR(SYS_FATAL, rec, ctx); __builtin_unreachable(); })
#define sys_set_entries(...)   KCALLNR(SYS_SET_ENTRIES, __VA_ARGS__)
#define sys_debug(...)         KCALLNR(SYS_DEBUG, __VA_ARGS__)
#define sys_get_id(...)        KCALLNR(SYS_GET_ID, __VA_ARGS__)
#define sys_suspend(...)       KCALLNR(SYS_SUSPEND, __VA_ARGS__)
#define sys_priority(...)      KCALLNR(SYS_PRIORITY, __VA_ARGS__)
#define sys_proc_info(...)     KCALLNR(SYS_PROC_INFO, __VA_ARGS__)
u64 sys_map_image(const char *path, u64 *out2, u64 any_kind);
u64 create_thread(u64 start, u64 param, u64 stack, u64 flags, u32 *tid);
#define USER_SYSCALL(name, nr) enum { name##_nr = nr }
#else
#define KCALL(stub, ...) stub(__VA_ARGS__)
#define KA(x) ((u64)(x))
u64 sys_exit_thread(u64 code) __attribute__((noreturn));
u64 sys_exit_process(u64 code) __attribute__((noreturn));
u64 sys_write(u64 fd, const void *buf, u64 len);
s64 sys_readline(char *buf, u64 size);
u64 sys_console(u64 op, u64 arg, void *out);
u64 sys_vm_alloc(u64 addr, u64 size, u64 type, u64 prot);
u64 sys_vm_free(u64 addr, u64 size, u64 type);
u64 sys_vm_protect(u64 addr, u64 size, u64 prot, u32 *old);
u64 sys_vm_query(u64 addr, void *mbi);
u64 sys_time(u64 op);
u64 sys_sleep(u64 ms);
u64 sys_create_event(u64 manual, u64 initial);
u64 sys_event_op(u64 h, u64 op);
u64 sys_create_mutex(u64 owned);
u64 sys_release_mutex(u64 h);
u64 sys_create_sem(u64 initial, u64 max);
u64 sys_release_sem(u64 h, u64 n, s32 *prev);
u64 sys_wait(u64 n, const u64 *handles, u64 all, u64 timeout);
u64 sys_close(u64 h);
u64 sys_duplicate(u64 sproc, u64 h, u64 dproc, u64 *out, u64 options);
u64 sys_create_thread(u64 start, u64 param, u64 stack, u64 flags, u32 *tid);
u64 create_thread(u64 start, u64 param, u64 stack, u64 flags, u32 *tid);   /* for programs: the new thread lets it return first */
u64 sys_create_process(const char *cmd, const wchar *env, u64 flags, u64 *out4);
u64 sys_exit_code(u64 h, u32 *code);
u64 sys_terminate(u64 h, u64 code);
u64 sys_futex_wait(const volatile void *addr, u64 expected, u64 size, u64 timeout);
u64 sys_futex_wake(const volatile void *addr, u64 all);
u64 sys_fatal(EXCEPTION_RECORD_ *rec, CONTEXT_ *ctx) __attribute__((noreturn));
u64 sys_set_entries(u64 thread_start, u64 exc_dispatch, u64 exc_return);
u64 sys_debug(const char *s);
u64 sys_get_id(u64 h);
u64 sys_suspend(u64 h, u64 resume);
u64 sys_priority(u64 h, u64 set, s64 prio);
u64 sys_proc_info(u64 op, ...);              /* 5: (5, kproc_info *out, max); 6: (6, cpu) -> that CPU's idle ms */
u64 sys_map_image(const char *path, u64 *out2, u64 any_kind);

/* Other user-mode DLLs declare their own stubs: USER_SYSCALL(NtUserFoo, 0x1001)
 * then call  KCALL(NtUserFoo, a1, a2, ...) . */
#define USER_SYSCALL(name, nr) \
    __asm__(".text\n.globl " #name "\n" #name ":\n mov %rcx, %r10\n mov $" #nr ", %eax\n syscall\n ret\n"); \
    u64 name()
#endif

#define U(x) KA(x)                          /* for the fields of the kernel's structures */
/* A system call that writes a handle (always 64 bits) to U(&wide_), for a caller who has a HANDLE *: returns what it returns. */
#define OUT_HANDLE(out, call) ({ u64 wide_ = 0, r_ = (call); khandle *o_ = (out); if (!r_ && o_) *o_ = (khandle)wide_; r_; })

/* ---- the TEB of the running thread (GS:[0x30], in 32-bit programs FS:[0x18]) ---- */
#ifdef __i386__
static inline u8 *teb(void) { u8 *t; __asm__ volatile("movl %%fs:0x18, %0" : "=r"(t)); return t; }
#else
static inline u8 *teb(void) { u8 *t; __asm__ volatile("mov %%gs:0x30, %0" : "=r"(t)); return t; }
#endif
#define TEB_AT(t, a64, a32) ((t) + ON64(a64, a32))
#define TEB_STACK_BASE(t)  (*(uptr *)TEB_AT(t, 0x08, 0x04))
#define TEB_STACK_LIMIT(t) (*(uptr *)TEB_AT(t, 0x10, 0x08))
#define TEB_SELF(t)        (*(u8 **)TEB_AT(t, 0x30, 0x18))
#define TEB_PID(t)         (*(uptr *)TEB_AT(t, 0x40, 0x20))
#define TEB_TID(t)         (*(uptr *)TEB_AT(t, 0x48, 0x24))
#define TEB_LAST_ERROR(t)  (*(u32 *)TEB_AT(t, 0x68, 0x34))
#define TEB_DEALLOC(t)     (*(uptr *)TEB_AT(t, 0x1478, 0xE0C))
/* our own fields, where Windows has nothing (a page of its own behind the 32-bit TEB) */
#define TEB_ERRNO(t)       (*(int *)TEB_AT(t, 0x1900, 0x1000))
#define TEB_STRTOK(t)      (*(char **)TEB_AT(t, 0x1908, 0x1008))
#define TEB_TLS_ARRAY      ON64(0x1A00, 0x1100)
/* the PEB and the process parameters */
#define PEB_LDR_AT         ON64(0x18, 0x0C)
#define PEB_PARAMS(peb)    (*(u8 **)((peb) + ON64(0x20, 0x10)))
#define PEB_HEAP(peb)      (*(uptr *)((peb) + ON64(0x30, 0x18)))
#define PP_CWD             ON64(0x38, 0x24)       /* UNICODE_STRINGs */
#define PP_PATH            ON64(0x60, 0x38)
#define PP_CMDLINE         ON64(0x70, 0x40)
#define PP_TITLE           ON64(0xB0, 0x70)
#define PP_RUNTIME         ON64(0xE0, 0x88)
#define PP_ENV(pp)         (*(wchar **)((pp) + ON64(0x80, 0x48)))
#define PP_ENVSIZE(pp)     (*(uptr *)((pp) + ON64(0x3F0, 0x290)))
#define PP_FLAGS(pp)       (*(u32 *)((pp) + ON64(0xA4, 0x68)))
#define PP_SHOW(pp)        (*(u32 *)((pp) + ON64(0xA8, 0x6C)))
#define PP_LEN(pp, str)    (*(u16 *)((pp) + (str)))
#define PP_BUF(pp, str)    (*(wchar **)((pp) + (str) + sizeof(void *)))

/* ---- the process (one copy per process: portals.dll's data is private) ---- */
#define MAX_ONEXIT 64
typedef void (CRTAPI *onexit_fn)(void);
typedef struct process {
    char   name[64];                     /* e.g. "hello.exe" */
    char   path[520];                    /* e.g. "C:\PORTALS\APPS\hello.exe" */
    char  *cmdline;
    wchar *cmdlineW;
    int    argc;
    char **argv;
    wchar **wargv;
    char  *argbuf;
    wchar *wargbuf;
    u8    *image;  size_t image_size;
    u8    *peb;
    onexit_fn onexit[MAX_ONEXIT];
    int    n_onexit;
    int    exiting;
    u32    pid;
} process;
extern process *cur;

/* ---- runtime services (ntdll.c) ---- */
void *proc_alloc(size_t size);           /* the process heap, 16-byte aligned */
void  proc_free(void *p);
void *proc_realloc(void *p, size_t size);
size_t proc_size(void *p);
int   proc_owns(void *p);                /* does it look like a block of this heap? */
int   proc_resize(void *p, size_t size); /* in place: 1, or 0 */
/* The standard handles (fd 0, 1, 2) are in the process parameters, where CreateProcess put them. */
#define STD_HANDLE(fd) (*(volatile uptr *)(PEB_PARAMS(cur->peb) + ON64(0x20, 0x18) + sizeof(uptr) * (fd)))
#define std_handle(fd) STD_HANDLE(fd)
void  proc_flush_stdout(void);
void  proc_write(int fd, const char *s, size_t n);
void  proc_exit(int code) __attribute__((noreturn));
void  con_write(const char *s, size_t n);
void  con_puts(const char *s);
int   con_readline(char *buf, int size);
void  con_set_attr(u8 a);
u8    con_get_attr(void);
void  con_get_size(int *cols, int *rows, int *x, int *y);
void  con_clear(void);
int   kprintf(const char *fmt, ...);
u64   tick_ms(void);
u64   filetime_now(void);
u64   rdtsc_(void);
extern u64 g_tsc_hz;
int   k32_read_stdin(char *buf, int n);
u32   current_tid_u(void);

typedef struct { volatile u32 v; } ulock_t;     /* futex mutex */
void ulock(ulock_t *l);
void uunlock(ulock_t *l);

/* ---- fmt.c / libc.c (shared with the kernel) ---- */
typedef void (*fmt_out_fn)(void *ctx, char c);
int fmt_vformat(fmt_out_fn out, void *ctx, const char *fmt, va_list ap);
int fmt_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int fmt_snprintf(char *buf, size_t size, const char *fmt, ...);
extern int fmt_exp_digits;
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

/* ---- built-in DLL tables ---- */
/* the kernel writes handles as 64 bits: into a HANDLE array */
static inline int wide_list(int n, const u64 *w, khandle *out, int max) { for (int i = 0; i < n && i < max; i++) out[i] = (khandle)w[i]; return n; }
typedef struct { const char *name; void *addr; } export_t;
typedef struct { const char *name; const export_t *exports; } dll_t;
/* What a program gets for an entry. Functions that only say no serve for many names, whatever their arguments; a 32-bit
 * caller leaves it to them to take those off the stack: a stub of i386.c does. */
#ifdef __i386__
void *export_addr(const export_t *e);
#else
static inline void *export_addr(const export_t *e) { return e->addr; }
#endif
extern const export_t kernel32_exports[];
extern const export_t msvcrt_exports[];
extern const export_t ntdll_exports[];
const dll_t *find_dll(const char *name);
#ifndef WS2_ORDINALS_IMPL               /* a weak declaration must not reach the definition (mingw ld) */
const char *ws2_32_ordinal_name(u16 ordinal) __attribute__((weak));   /* core/net/ws2_32.c */
#endif
#ifndef BUILTIN_ORDINALS_IMPL
const char *builtin_ordinal_name(const char *dll, u16 ordinal) __attribute__((weak));   /* win32/ole32 (oleaut32 ordinals) */
#endif
void *find_export(const dll_t *dll, const char *name);
/* register another user-mode DLL: USER_DLL(user32, "user32.dll", user32_exports); */
#define USER_DLL(id, dllname, table) \
    static const dll_t id##_dll_ = { dllname, table }; \
    __attribute__((used, section(".udll$m"))) static const dll_t *const id##_dll_ptr = &id##_dll_

/* ---- resources (rsrc.c): the .rsrc section of a module (NULL = the program) ---- */
const void *rsrc_find(void *module, const wchar *type, const wchar *name, u16 lang, u32 *size);
int rsrc_load_string(void *module, u32 id, wchar *buf, int n);   /* LoadStringW */

/* ---- exceptions (ntdll.c) ---- */
void STDCALL RtlCaptureContext(CONTEXT_ *ctx);
void STDCALL RtlRestoreContext(CONTEXT_ *ctx, EXCEPTION_RECORD_ *rec) __attribute__((noreturn));
void STDCALL RaiseException(u32 code, u32 flags, u32 n, const uptr *args);
#endif
