/* kio.h - kernel32's handles, waiting, asynchronous I/O and processes inside portals.dll
 * (kio.c, proc.c, ntfile.c; the kernel half: ../kio.c, ../kio_abi.h). */
#ifndef PORTALS_USER_KIO_H
#define PORTALS_USER_KIO_H
#include "user.h"
#include "../kio_abi.h"

u64  kio_wait(u64 n, const u64 *hs, int all, u32 ms, int alertable, u64 signal);    /* WAIT_*; runs the APCs that end an alertable wait */
void kio_run_apcs(void);
void kio_inherit(u64 h);                                     /* HANDLE_FLAG_INHERIT */
u64  sys_dup_simple(u64 h, int inherit);                     /* another handle to the same thing in this process; 0 */
u32  kio_pipe_pair(u64 out[2], u32 size, int inherit);       /* CreatePipe: 0 or a Win32 error */
u32  kio_write_all(u64 h, const void *buf, u32 n);           /* 0 or a Win32 error */
u32  kio_status_error(u32 st);                               /* NTSTATUS -> Win32 error; sets nothing */
u64  sys_io(const kio_req *r);
typedef struct { u32 len; void *sd; int inherit; } sec_attr;
static inline int sa_inherits(const void *sa) { return sa && ((const sec_attr *)sa)->inherit; }

void ldr_each_thread(void (*fn)(u8 *teb, void *ctx), void *ctx);
wchar *env_wide(void);                                       /* the environment as a UTF-16 block, proc_alloc'd */
#endif
