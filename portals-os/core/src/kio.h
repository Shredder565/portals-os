/* kio.h - asynchronous I/O inside the kernel: kio.c, pipe.c, job.c, fs/win32/files_sys.c. */
#ifndef PORTALS_KIO_H
#define PORTALS_KIO_H
#include "core.h"
#include "kio_abi.h"
#include "ntdefs.h"

#define ST_OK               0u
#define ST_PENDING          0x103u
#define ST_TIMEOUT          0x102u
#define ST_USER_APC         0xC0u
#define ST_BUFFER_OVERFLOW  0x80000005u
#define ST_INVALID_HANDLE   0xC0000008u
#define ST_INVALID_PARAM    0xC000000Du
#define ST_END_OF_FILE      0xC0000011u
#define ST_NO_MEMORY        0xC0000017u
#define ST_ACCESS_DENIED    0xC0000022u
#define ST_TYPE_MISMATCH    0xC0000024u
#define ST_ACCESS_VIOLATION 0xC0000005u
#define ST_CANCELLED        0xC0000120u
#define ST_NOT_FOUND        0xC0000225u
#define ST_QUOTA            0xC0000044u
#define ST_ILLEGAL_FUNCTION 0xC00000AFu
#define ST_THREAD_NOT_READY 0xC00000BBu       /* STATUS_NOT_SUPPORTED */

/* One read, write or connect. Lives until it is finished. */
typedef struct kirp {
    struct kirp *next;
    process_t *p;                             /* whose memory buf and iosb are in (a reference) */
    u32 tid;
    kobj_ext *file;                           /* (no reference: closing it finishes its requests) */
    u64 buf, off, iosb, ctx, apc;
    u32 len, op;
    thread_t *apc_thread;                     /* a reference, if apc */
    kevent_t *event;                          /* a reference, or NULL */
    int sync;                                 /* a thread waits for it in the kernel (wait, manual reset) */
    kevent_t wait;
    u32 status; u64 info;
    void *priv;                               /* the object's own (kmalloc; freed with the request) */
} kirp;

/* What a file-like object does. rw: returns ST_PENDING and keeps the request (finishing it later
 * with kio_finish), or another status with q->info set. cancel: finish those of p that match
 * (iosb 0: any, tid 0: any) with ST_CANCELLED; returns how many. */
typedef struct io_ops {
    u32 (*rw)(kobj_ext *o, kirp *q);
    u32 (*cancel)(kobj_ext *o, process_t *p, u64 iosb, u32 tid);
    u32 max_op;                               /* the highest kio_req.op it knows, if above KIO_LISTEN */
} io_ops;
void kio_finish(kirp *q, u32 status, u64 info);      /* thread context, may block; frees q (or wakes who waits for it) */
int  uvm_copy(process_t *p, u64 va, void *buf, u64 n, int write);
u32  kio_from_win32(u32 err);                        /* Win32 error -> NTSTATUS */
u32  iosb_word(process_t *p);                  /* the size of one word of an IO_STATUS_BLOCK of p */
void kport_post(struct kport *pt, u64 key, u64 ctx, u32 status, u64 info);
struct kport *kport_get(u64 h);                      /* a reference */
u32  pipe_syscall(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e);
u64  job_syscall(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e);
void pipe_cancel_owner(process_t *p, u32 tid);       /* a thread (tid) or process (0) ended: its requests end */
struct job_core *job_of_handle(u64 h);               /* a reference on the job's core, job_core_unref */
void job_core_unref(struct job_core *j);
#endif
