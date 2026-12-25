/*
 * user.h - shared declarations of portals.dll, the user-mode library every
 * program gets (the Portals versions of ntdll, kernel32 and the C runtime).
 *
 * portals.dll runs in ring 3 inside each process. Privileged work goes to
 * the kernel through system calls (sys.S, numbers in ../ntdefs.h). User-mode
 * DLL code of other parts of Portals (core/win32/<x>/user/) includes this
 * file and registers its export table with USER_DLL (see ../kapi.h).
 */
#ifndef PORTALS_USER_H
#define PORTALS_USER_H

#define PORTALS_USER 1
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
typedef unsigned short     wchar;
typedef __builtin_va_list  va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)
#define va_copy(d, s)  __builtin_va_copy(d, s)
#define NULL ((void *)0)
#define WINAPI __attribute__((ms_abi))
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
#define SC(name) u64 name(u64, u64, u64, u64, u64, u64)
u64 sys0(void);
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
u64 sys_map_image(const char *path, u64 *out2);

/* Other user-mode DLLs declare their own stubs: USER_SYSCALL(NtUserFoo, 0x1001)
 * then call  u64 NtUserFoo(a1, a2, ...) . */
#define USER_SYSCALL(name, nr) \
    __asm__(".text\n.globl " #name "\n" #name ":\n mov %rcx, %r10\n mov $" #nr ", %eax\n syscall\n ret\n"); \
    u64 name()

/* ---- the TEB of the running thread (GS:[0x30]) ---- */
static inline u8 *teb(void) { u8 *t; __asm__ volatile("mov %%gs:0x30, %0" : "=r"(t)); return t; }
#define TEB_LAST_ERROR(t) (*(u32 *)((t) + 0x68))
#define TEB_ERRNO(t)      (*(int *)((t) + 0x1900))
#define TEB_STRTOK(t)     (*(char **)((t) + 0x1908))
#define TEB_TLS_ARRAY     0x1A00

/* ---- the process (one copy per process: portals.dll's data is private) ---- */
#define MAX_ONEXIT 64
typedef void (WINAPI *onexit_fn)(void);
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
#define STD_HANDLE(fd) (*(volatile u64 *)(*(u8 **)(cur->peb + 0x20) + 0x20 + 8 * (fd)))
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
typedef struct { const char *name; void *addr; } export_t;
typedef struct { const char *name; const export_t *exports; } dll_t;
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
void WINAPI RtlCaptureContext(CONTEXT_ *ctx);
void WINAPI RtlRestoreContext(CONTEXT_ *ctx, EXCEPTION_RECORD_ *rec) __attribute__((noreturn));
void WINAPI RaiseException(u32 code, u32 flags, u32 n, const u64 *args);
#endif
