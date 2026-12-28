/*
 * kio_abi.h - system calls for asynchronous I/O, pipes, timers, APCs, jobs,
 * thread contexts and process creation (0x1F00..0x1F3F), shared by the
 * kernel (kio.c, pipe.c, job.c) and portals.dll (src/user/kio.c, ntfile.c).
 * Unless noted a call returns an NTSTATUS.
 */
#ifndef PORTALS_KIO_ABI_H
#define PORTALS_KIO_ABI_H

#define KIO_IO          0x1F00   /* (kio_req *): read, write or connect; 0x103 STATUS_PENDING */
#define KIO_CANCEL      0x1F01   /* (h, iosb or 0 = all, 1 = only the calling thread's) */
#define KIO_PORT_CREATE 0x1F02   /* () -> handle, 0 */
#define KIO_PORT_ASSOC  0x1F03   /* (h, port h, key) */
#define KIO_PORT_POST   0x1F04   /* (port h, key, context, status, information) */
#define KIO_PORT_GET    0x1F05   /* (port h, kio_packet *, max, timeout ms or ~0, alertable, u32 *got) */
#define KIO_MODES       0x1F06   /* (h, FILE_SKIP_*) */
#define KIO_PIPE        0x1F07   /* (op, a, b, c, d, e): KP_* */
#define KIO_TIMER       0x1F08   /* (op, h or manual, s64 due 100 ns, period ms, apc fn, apc arg): KT_* */
#define KIO_APC_QUEUE   0x1F09   /* (thread h, fn, a, b, c) */
#define KIO_APC_NEXT    0x1F0A   /* (u64 out[4]) -> 1: call out[0](out[1..3]), 0: none left */
#define KIO_WAIT        0x1F0B   /* (n, u64 *handles, all, timeout ms, alertable, handle to signal first or 0) -> WAIT_* */
#define KIO_JOB         0x1F0C   /* (op, ...): KJ_* */
#define KIO_CONTEXT     0x1F0D   /* (thread h, set, CONTEXT *); set | 2: the i386 CONTEXT of a thread of a 32-bit program */
#define KIO_PROCESS     0x1F0E   /* (kio_process *) -> 0 or a Win32 error */
#define KIO_HANDLE      0x1F0F   /* (h, mask, value, u32 *old): SetHandleInformation / GetHandleInformation */
#define KIO_MEMORY      0x1F10   /* (process h, op, address, buffer/size, size/type, prot): KM_* */
#define KIO_DUP         0x1F11   /* (src process h, h, dst process h, u64 *out, options, access | inherit << 32) */
#define KIO_OBJECT      0x1F12   /* (h) -> type << 32 | 1 if it is waitable; | 2 the null device, | 4 a 32-bit process; 0 = no such handle */
#define KIO_ALERT       0x1F13   /* (op, tid or address, timeout ms): NtAlertThreadByThreadId (0) / NtWaitForAlertByThreadId (1) */
#define KIO_TIMES       0x1F14   /* (h, u64 out[4]: creation, exit FILETIME, kernel, user 100 ns): a process or thread */

#define KIO_WOW_RAW     0x1F16   /* (1 | 0, 2 = only ask) -> old: C:\PORTALS\SYSTEM as it is for this thread of a 32-bit program (wow.c) */
#define KIO_NULL        0x1F15   /* () -> handle of the null device (CreateFile "NUL"), 0 */

#define KIO_READ    0
#define KIO_WRITE   1
#define KIO_LISTEN  2            /* ConnectNamedPipe */
typedef struct {
    u64 h, event, apc, ctx, iosb, buf, off;     /* apc: a completion routine IoApcRoutine(ctx, iosb, 0); off: ~0 = the file position */
    u32 len, op;
} kio_req;
typedef struct { u64 key, ctx, status, info; } kio_packet;  /* FILE_IO_COMPLETION_INFORMATION */

/* KIO_PIPE */
#define KP_CREATE     0          /* (kio_pipe *) */
#define KP_OPEN       1          /* (name utf-8, access, flags, u64 *h) */
#define KP_ANON       2          /* (u64 out[2]: read, write; size) */
#define KP_PEEK       3          /* (h, buf, len, u32 out[3]: read, available, left in this message) */
#define KP_DISCONNECT 4          /* (h) */
#define KP_SET_STATE  5          /* (h, mode: 1 PIPE_NOWAIT, 2 PIPE_READMODE_MESSAGE) */
#define KP_INFO       6          /* (h, u32 out[8]) */
#define KP_WAIT       7          /* (name, timeout ms: 0 = the pipe's default) */
#define KP_FLUSH      8          /* (h): until the other side has read everything */
#define KP_NAME       9          /* (h, char *buf, size) */
typedef struct {
    u64 name, handle;            /* utf-8 without \\.\pipe\, or 0; out */
    u32 open_mode;               /* 1 inbound (server reads), 2 outbound, 3 duplex; 0x40000000 overlapped; 0x80000 first instance */
    u32 pipe_mode;               /* 4 PIPE_TYPE_MESSAGE, 2 PIPE_READMODE_MESSAGE, 1 PIPE_NOWAIT */
    u32 max_instances, out_size, in_size, timeout;
} kio_pipe;

#define KT_CREATE 0              /* (0, manual) -> handle */
#define KT_SET    1
#define KT_CANCEL 2

#define KJ_CREATE    0           /* (0) -> handle */
#define KJ_ASSIGN    1           /* (job h, process h) */
#define KJ_TERMINATE 2           /* (job h, code) */
#define KJ_LIMITS    3           /* (job h, flags, active process limit) */
#define KJ_PORT      4           /* (job h, port h, key) */
#define KJ_QUERY     5           /* (job h or 0 = the caller's, u64 out[8]: total, active, terminated, flags, active limit, cpu ms) */
#define KJ_IN        6           /* (process h, job h or 0) -> 1 / 0 */
#define KJ_PIDS      7           /* (job h, u32 *pids, max) -> how many */

#define KM_READ  0               /* (h, 0, address, buffer, size) */
#define KM_WRITE 1
#define KM_ALLOC 2               /* (h, 2, u64 *address, size, type, prot) */
#define KM_FREE  3               /* (h, 3, address, size, type) */
#define KM_PROTECT 4             /* (h, 4, address, size, prot, u32 *old) */
#define KM_QUERY 5               /* (h, 5, address, MEMORY_BASIC_INFORMATION *) */
#define KM_PATH  6               /* (h, 6, address, char *out, size): the file mapped there */

typedef struct {                 /* CreateProcess */
    u64 cmd; u32 cmd_len;        /* UTF-16, units */
    u32 env_len; u64 env;        /* UTF-16 block, units with both final zeros; 0: the default */
    u64 app, cwd;                /* UTF-8; the program's full path; cwd 0: the creator's */
    u32 flags, si_flags, show, inherit;
    u64 std[3]; u32 use_std, n_hlist; u64 hlist;
    u64 crt; u32 crt_len, title_len; u64 title;
    u64 job;
    u64 out[4];                  /* process h, thread h, pid, tid */
} kio_process;
#endif
