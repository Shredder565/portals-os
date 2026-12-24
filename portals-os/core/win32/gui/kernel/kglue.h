/*
 * kglue.h - everything the kernel half of the GUI takes from the rest of
 * Portals Core. Almost all of it is kapi.h (KAPI v1). The few things KAPI
 * does not offer yet are declared at the bottom, each with the kapi.h
 * addition that would replace it (see README.md, "What we need from kapi.h").
 */
#ifndef PORTALS_GUI_KGLUE_H
#define PORTALS_GUI_KGLUE_H

#include "../../../src/kapi.h"

typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)

static inline void *kg_alloc(size_t n) { return kmalloc(n); }
static inline void *kg_zalloc(size_t n) { return kzalloc(n); }
static inline void  kg_free(void *p) { if (p) kfree(p); }
static inline u64   kg_ms(void) { return tick_ms(); }
static inline u64   kg_filetime(void) { return filetime_now(); }
static inline u64   kg_tsc(void) { u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((u64)hi << 32) | lo; }
#define kg_log kprintf

/* user memory: the kernel may touch it only inside a system call of the
 * process that owns it, after user_ok() */
#define UOK(p, n, w) ((p) && user_ok((const void *)(p), (size_t)(n), (w)))

/* ---- not in kapi.h yet ---------------------------------------------------- */
/* string helpers of the kernel's libc (src/libc.c) */
int    stricmp_(const char *a, const char *b);
char  *strstr(const char *h, const char *n);
int    tolower_(int c);
size_t utf8_to_utf16(const char *s, size_t n, wchar *out, size_t outmax);
size_t utf16_to_utf8(const wchar *s, size_t n, char *out, size_t outmax);
/* the console font (src/font.c) */
extern const unsigned char font8x16[95][16];
/* the program folder of the RAM disk, for the Start menu (src/ramdisk.c)
 * -> wanted in kapi.h: an app list ("PORTALS\APPS" on the boot volume) */
typedef struct { char name[64]; u64 size; u8 *data; } kg_rd_file;
const kg_rd_file *fs_find(const char *path);
int   fs_list_dir(const char *path, void (*fn)(const char *name, u64 size, void *ctx), void *ctx);
/* starting a program from the Start menu (src/process.c)
 * -> wanted in kapi.h: u32 kapi_process_start(const char *cmdline) returning the pid */
void *process_create(const char *cmdline, const wchar *env, int suspended, void **main_thread, u32 *err);
void  kobj_unref(void *o);
void *process_by_pid(u32 pid);
/* power off / restart from the Start menu (src/main.c)
 * -> wanted in kapi.h: void kapi_power(int shutdown) */
void  sys_reset(int shutdown) __attribute__((noreturn));

/* mapping kernel pages into a process for share.c (src/mm.c: the view pages of file mappings, whose frames
 * the process never owns) -> wanted in kapi.h: void *kapi_map_user(u64 phys, size_t pages), kapi_unmap_user */
void *current_process(void);
u64   uvm_alloc(void *process, u64 addr, u64 size, u32 type, u32 prot, u32 memtype);
int   uvm_view_set(void *process, u64 va, u64 frame, int flags);
int   uvm_free(void *process, u64 addr, u64 size, u32 type);

#ifdef KAPI_PROCESS_START
static inline int kg_start_program(const char *cmdline) { return kapi_process_start(cmdline) ? 0 : -1; }
static inline void kg_power(int shutdown) { kapi_power(shutdown); }
#else
static inline int kg_start_program(const char *cmdline)
{
    u32 err = 0;
    void *p = process_create(cmdline, NULL, 0, NULL, &err);
    if (!p) return -1;
    kobj_unref(p);
    return 0;
}
static inline void kg_power(int shutdown) { sys_reset(shutdown); }
#endif
static inline int kg_process_alive(u32 pid)
{
    void *p = process_by_pid(pid);
    if (!p) return 0;
    kobj_unref(p);
    return 1;
}

/* Registered with the core when kapi.h has the hooks (README.md):
 *   win32k_thread_exit()  kapi_on_thread_exit: a thread (and maybe its
 *                         process) ends - its windows, queue, timers go;
 *   gui_desktop()         kapi_shell_command("desktop"). */
void win32k_thread_exit(u32 tid, u32 pid, int last_in_process);
void gui_desktop(void);

#endif
