/*
 * kio.c - kernel32: pipes, I/O completion ports, overlapped I/O, completion
 * routines (APCs), waitable timers, job objects, handle inheritance, thread
 * contexts, memory of other processes. The kernel does the work (../kio.c,
 * ../pipe.c, ../job.c); here are the Win32 shapes and error codes.
 *
 * APCs: the kernel queues them per thread and ends an alertable wait with
 * WAIT_IO_COMPLETION; kio_wait() then takes them one after the other
 * (KIO_APC_NEXT) and calls them, before the wait function returns.
 */
#include "kio.h"
#include "files.h"

typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
#define TRUE 1
#define FALSE 0
#define INVALID ((HANDLE)~0ull)

USER_SYSCALL(k_io, 0x1F00);
USER_SYSCALL(k_cancel, 0x1F01);
USER_SYSCALL(k_port_create, 0x1F02);
USER_SYSCALL(k_port_assoc, 0x1F03);
USER_SYSCALL(k_port_post, 0x1F04);
USER_SYSCALL(k_port_get, 0x1F05);
USER_SYSCALL(k_modes, 0x1F06);
USER_SYSCALL(k_pipe, 0x1F07);
USER_SYSCALL(k_timer, 0x1F08);
USER_SYSCALL(k_apc_queue, 0x1F09);
USER_SYSCALL(k_apc_next, 0x1F0A);
USER_SYSCALL(k_wait, 0x1F0B);
USER_SYSCALL(k_job, 0x1F0C);
USER_SYSCALL(k_context, 0x1F0D);
USER_SYSCALL(k_handle, 0x1F0F);
USER_SYSCALL(k_memory, 0x1F10);
USER_SYSCALL(k_dup, 0x1F11);
USER_SYSCALL(k_object, 0x1F12);
USER_SYSCALL(k_times, 0x1F14);
_Static_assert(KIO_IO == 0x1F00 && KIO_TIMES == 0x1F14, "system call numbers");

#define CUR_PROCESS (~0ull)                               /* (as the kernel takes it) */
#define ST_PENDING 0x103u
#define ST_BUFFER_OVERFLOW 0x80000005u
static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static BOOL fail(u32 e) { set_err(e); return FALSE; }
u32 WINAPI RtlNtStatusToDosErrorNoTeb(u32 st);
u32 kio_status_error(u32 st) { return st ? RtlNtStatusToDosErrorNoTeb(st) : 0; }
static BOOL result(u64 st) { return st ? fail(kio_status_error((u32)st)) : TRUE; }
static int is_con(HANDLE h) { return h == (HANDLE)0x100 || h == (HANDLE)0x104 || h == (HANDLE)0x108 || h == (HANDLE)0x10C; }
static u32 to8(const wchar *w, char *out, u32 size)
{
    size_t n = w ? utf16_to_utf8(w, wcslen(w), NULL, 0) : 0;
    if (n >= size) return 206;
    if (w) utf16_to_utf8(w, wcslen(w), out, size - 1);
    out[n] = 0;
    return 0;
}

/* ---- handles ----------------------------------------------------------------------- */
void kio_inherit(u64 h) { KCALL(k_handle, h, U(1), U(1), U(0)); }
u64 sys_dup_simple(u64 h, int inherit)
{
    u64 out = 0;
    return KCALL(k_dup, CUR_PROCESS, h, CUR_PROCESS, U(&out), U(2), KA((inherit != 0)) << 32) ? 0 : out;
}
static BOOL WINAPI SetHandleInformation(HANDLE h, DWORD mask, DWORD flags)
{
    if (is_con(h)) return TRUE;
    return result(KCALL(k_handle, U(h), U(mask), U(flags), U(0)));
}
static BOOL WINAPI GetHandleInformation(HANDLE h, DWORD *flags)
{
    if (is_con(h)) { *flags = 1; return TRUE; }
    return result(KCALL(k_handle, U(h), U(0), U(0), U(flags)));
}
static BOOL WINAPI DuplicateHandle(HANDLE sp, HANDLE h, HANDLE dp, HANDLE *out, DWORD access, BOOL inherit, DWORD options)
{
    if (is_con(h)) { if (out) *out = h; return TRUE; }
    u64 o = 0;
    u64 st = KCALL(k_dup, U(sp), U(h), U(dp), out ? U(&o) : U(0), U(options), U(access) | KA((inherit != 0)) << 32);
    if (st) return result(st);
    if (out) *out = (HANDLE)o;
    return TRUE;
}

/* ---- waiting and APCs ------------------------------------------------------------------ */
typedef void (WINAPI *apc_fn)(uptr, uptr, uptr);
void kio_run_apcs(void) { u64 a[4]; while (KCALL(k_apc_next, U(a))) ((apc_fn)a[0])((uptr)a[1], (uptr)a[2], (uptr)a[3]); }
u64 kio_wait(u64 n, const u64 *hs, int all, u32 ms, int alertable, u64 signal)
{
    u64 r = KCALL(k_wait, n, U(hs), U(all), ms == 0xFFFFFFFFu ? ~0ull : U(ms), U(alertable), signal);
    if (r == 0xC0) kio_run_apcs();
    return r;
}
static DWORD WINAPI QueueUserAPC(void *fn, HANDLE thread, uptr arg) { return (DWORD)result(KCALL(k_apc_queue, U(thread), U(fn), arg, U(0), U(0))); }
static BOOL WINAPI QueueUserAPC2(void *fn, HANDLE thread, uptr arg, u32 flags) { (void)flags; return (BOOL)QueueUserAPC(fn, thread, arg); }

/* ---- reading and writing ------------------------------------------------------------------ */
typedef struct { uptr Internal, InternalHigh; u32 Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
u64 sys_io(const kio_req *r) { return KCALL(k_io, U(r)); }

u32 kio_write_all(u64 h, const void *buf, u32 n)
{
    const u8 *b = buf;
    while (n) {
        uptr io[2] = { 0, 0 };
        kio_req r = { .h = h, .iosb = U(io), .buf = U(b), .off = ~0ull, .len = n, .op = KIO_WRITE };
        u32 st = (u32)sys_io(&r);
        if (st) return kio_status_error(st);
        if (!io[1]) return 112;
        b += io[1]; n -= (u32)io[1];
    }
    return 0;
}

/* ReadFile / WriteFile on everything but the console (files.c). fn: a completion routine. */
static void WINAPI completion_thunk(uptr ctx, uptr iosb, uptr zero)
{
    (void)zero;
    OVERLAPPED *o = (OVERLAPPED *)iosb;
    ((void (WINAPI *)(DWORD, DWORD, OVERLAPPED *))ctx)(kio_status_error((u32)o->Internal), (DWORD)o->InternalHigh, o);
}
BOOL kio_rw(HANDLE h, void *buf, u32 n, u32 *done, void *ovl, int write, void *fn)
{
    uptr io[2] = { 0, 0 };
    OVERLAPPED *o = ovl;
    kio_req r = { .h = U(h), .iosb = U(io), .buf = U(buf), .off = ~0ull, .len = n, .op = write ? KIO_WRITE : KIO_READ };
    if (o) {
        o->Internal = ST_PENDING; o->InternalHigh = 0;
        r.iosb = U(o); r.ctx = U(o); r.off = (u64)o->OffsetHigh << 32 | o->Offset;
        if (fn) { r.apc = U(completion_thunk); r.ctx = U(fn); }
        else { r.event = U(o->hEvent) & ~1ull; if (U(o->hEvent) & 1) r.ctx = 0; }      /* (the low bit: no packet to the port) */
    }
    u32 st = (u32)sys_io(&r);
    if (st == ST_PENDING) { if (fn) { set_err(0); return TRUE; } return fail(997); }  /* ERROR_IO_PENDING */
    if (o && (st >> 30) == 3) { o->Internal = st; o->InternalHigh = 0; }
    u32 got = (st >> 30) == 3 ? 0 : (u32)(o ? o->InternalHigh : io[1]);
    if (done) *done = got;
    if (st == 0xC0000011u && !o) return TRUE;                /* STATUS_END_OF_FILE: 0 bytes read is no error without an OVERLAPPED */
    if (st) return fail(st == 0xC0000024u ? 6 : kio_status_error(st));
    if (fn) set_err(0);
    return TRUE;
}
static BOOL WINAPI ReadFileEx(HANDLE h, void *buf, DWORD n, void *ovl, void *fn) { return ovl ? kio_rw(h, buf, n, NULL, ovl, 0, fn) : fail(87); }
static BOOL WINAPI WriteFileEx(HANDLE h, const void *buf, DWORD n, void *ovl, void *fn) { return ovl ? kio_rw(h, (void *)buf, n, NULL, ovl, 1, fn) : fail(87); }

static BOOL WINAPI GetOverlappedResultEx(HANDLE h, void *ovl, DWORD *got, DWORD timeout, BOOL alertable)
{
    OVERLAPPED *o = ovl;
    if (!o) return fail(87);
    volatile u64 *st = (volatile u64 *)&o->Internal;
    u64 ev = U(o->hEvent) & ~1ull, start = tick_ms();
    if (!ev) ev = U(h);
    while ((u32)*st == ST_PENDING) {
        if (!timeout) return fail(996);                       /* ERROR_IO_INCOMPLETE */
        u64 left = timeout == 0xFFFFFFFFu ? 0xFFFFFFFFu : start + timeout > tick_ms() ? start + timeout - tick_ms() : 0;
        if (!left) return fail(258);                          /* WAIT_TIMEOUT */
        u64 w = kio_wait(1, &ev, 0, left > 100 ? 100 : (u32)left, alertable, 0);   /* (looked at again: others may use the event) */
        if (w == 0xC0) return fail(0xC0);
        if (w == 0xFFFFFFFF) sys_sleep(1);
    }
    if (got) *got = (DWORD)o->InternalHigh;
    return result((u32)*st);
}
static BOOL WINAPI GetOverlappedResult(HANDLE h, void *ovl, DWORD *got, BOOL wait) { return GetOverlappedResultEx(h, ovl, got, wait ? 0xFFFFFFFFu : 0, FALSE); }
static BOOL WINAPI CancelIoEx(HANDLE h, void *ovl) { return result(KCALL(k_cancel, U(h), U(ovl), U(0))); }
static BOOL WINAPI CancelIo(HANDLE h) { u64 st = KCALL(k_cancel, U(h), U(0), U(1)); return st == 0xC0000225u ? TRUE : result(st); }
static BOOL WINAPI CancelSynchronousIo(HANDLE t) { (void)t; return fail(1168); }     /* ERROR_NOT_FOUND */

/* ---- completion ports ------------------------------------------------------------------------ */
static HANDLE WINAPI CreateIoCompletionPort(HANDLE file, HANDLE port, uptr key, DWORD threads)
{
    (void)threads;
    HANDLE p = port;
    if (!p) { p = (HANDLE)KCALL(k_port_create, U(0)); if (!p) { set_err(8); return NULL; } }
    if (file == INVALID) { set_err(port ? 87 : 0); return port ? NULL : p; }
    u64 st = KCALL(k_port_assoc, U(file), U(p), key);
    if (st) { if (!port) sys_close(U(p)); result(st); return NULL; }
    set_err(0);
    return p;
}
static BOOL WINAPI PostQueuedCompletionStatus(HANDLE port, DWORD n, uptr key, void *ovl) { return result(KCALL(k_port_post, U(port), key, U(ovl), U(0), U(n))); }
static BOOL WINAPI GetQueuedCompletionStatus(HANDLE port, DWORD *n, uptr *key, void **ovl, DWORD ms)
{
    kio_packet k;
    u32 got = 0;
    *ovl = NULL;
    u64 st = KCALL(k_port_get, U(port), U(&k), U(1), ms == 0xFFFFFFFFu ? ~0ull : U(ms), U(0), U(&got));
    if (st) return fail(st == 0x102 ? 258 : st == 0xC0000120u ? 735 : kio_status_error((u32)st));
    *n = (DWORD)k.info; *key = k.key; *ovl = (void *)k.ctx;
    if ((k.status >> 30) == 3 || (u32)k.status == ST_BUFFER_OVERFLOW) return fail(kio_status_error((u32)k.status));    /* the operation itself failed */
    return TRUE;
}
typedef struct { uptr key; void *ovl; uptr internal; DWORD bytes; } OVERLAPPED_ENTRY;
static BOOL WINAPI GetQueuedCompletionStatusEx(HANDLE port, OVERLAPPED_ENTRY *out, DWORD max, DWORD *n, DWORD ms, BOOL alertable)
{
    kio_packet k[64];
    u32 got = 0;
    *n = 0;
    u64 st = KCALL(k_port_get, U(port), U(k), U(max < 64 ? max : 64), ms == 0xFFFFFFFFu ? ~0ull : U(ms), U(alertable != 0), U(&got));
    if (st == 0xC0) { kio_run_apcs(); return fail(0xC0); }
    if (st) return fail(st == 0x102 ? 258 : st == 0xC0000120u ? 735 : kio_status_error((u32)st));
    for (u32 i = 0; i < got; i++) { out[i].key = k[i].key; out[i].ovl = (void *)k[i].ctx; out[i].internal = k[i].status; out[i].bytes = (DWORD)k[i].info; }
    *n = got;
    return TRUE;
}
static BOOL WINAPI SetFileCompletionNotificationModes(HANDLE h, u8 modes) { return result(KCALL(k_modes, U(h), U(modes))); }

/* ---- pipes --------------------------------------------------------------------------------------- */
u32 kio_pipe_pair(u64 out[2], u32 size, int inherit)
{
    u64 st = KCALL(k_pipe, U(KP_ANON), U(out), U(size));
    if (st) return kio_status_error((u32)st);
    if (inherit) { kio_inherit(out[0]); kio_inherit(out[1]); }
    return 0;
}
static BOOL WINAPI CreatePipe(HANDLE *r, HANDLE *w, void *sa, DWORD size)
{
    u64 h[2];
    u32 e = kio_pipe_pair(h, size, sa_inherits(sa));
    if (e) return fail(e);
    *r = (HANDLE)h[0]; *w = (HANDLE)h[1];
    return TRUE;
}
/* "\\\\.\\pipe\\NAME" -> NAME, or NULL */
const char *kio_pipe_name(const char *p)
{
    static const char pre[] = "\\\\.\\pipe\\";
    for (int i = 0; pre[i]; i++) {
        char c = p[i] == '/' ? '\\' : (char)tolower_((u8)p[i]);
        if (i == 2 && c == '?') c = '.';
        if (c != pre[i]) return NULL;
    }
    return p[9] ? p + 9 : NULL;
}
int  se_sa_push(const void *sa);                              /* security.c: lpSecurityAttributes for the object made next */
void se_sa_pop(void);
static HANDLE WINAPI CreateNamedPipeA(const char *name, DWORD open, DWORD mode, DWORD max, DWORD out, DWORD in, DWORD timeout, void *sa)
{
    const char *n = name ? kio_pipe_name(name) : NULL;
    if (!n) { fail(123); return INVALID; }
    kio_pipe p = { .name = U(n), .open_mode = (open & 3) | (open & 0x40080000), .pipe_mode = mode & 7, .max_instances = max, .out_size = out, .in_size = in, .timeout = timeout };
    int pushed = se_sa_push(sa);
    u64 st = KCALL(k_pipe, U(KP_CREATE), U(&p));
    if (pushed) se_sa_pop();
    if (st) { result(st); return INVALID; }
    if (sa_inherits(sa)) kio_inherit(p.handle);
    set_err(0);
    return (HANDLE)p.handle;
}
static HANDLE WINAPI CreateNamedPipeW(const wchar *name, DWORD open, DWORD mode, DWORD max, DWORD out, DWORD in, DWORD timeout, void *sa)
{
    char n[600];
    u32 e = to8(name, n, sizeof n);
    if (e) { fail(e); return INVALID; }
    return CreateNamedPipeA(n, open, mode, max, out, in, timeout, sa);
}
/* CreateFile on a pipe's name (files.c): 0 or a Win32 error */
u32 kio_pipe_open(const char *name, u32 access, u32 flags, u64 *h) { return kio_status_error((u32)KCALL(k_pipe, U(KP_OPEN), U(name), U(access), U(flags), U(h))); }
u32 kio_pipe_create(kio_pipe *p) { return (u32)KCALL(k_pipe, U(KP_CREATE), U(p)); }
u32 kio_pipe_name_of(u64 h, char *buf, u32 size) { return (u32)KCALL(k_pipe, U(KP_NAME), h, U(buf), U(size)); }
int kio_is_pipe(u64 h) { u32 o[8]; return KCALL(k_pipe, U(KP_INFO), h, U(o)) == 0; }
u32 kio_pipe_info(u64 h, u32 o[8]) { return (u32)KCALL(k_pipe, U(KP_INFO), h, U(o)); }
u32 kio_pipe_flush(u64 h) { return kio_status_error((u32)KCALL(k_pipe, U(KP_FLUSH), h)); }
static BOOL WINAPI ConnectNamedPipe(HANDLE h, void *ovl)
{
    OVERLAPPED *o = ovl;
    uptr io[2];
    kio_req r = { .h = U(h), .iosb = U(io), .off = ~0ull, .op = KIO_LISTEN };
    if (o) { o->Internal = ST_PENDING; o->InternalHigh = 0; r.iosb = U(o); r.ctx = U(o->hEvent) & 1 ? 0 : U(o); r.event = U(o->hEvent) & ~1ull; }
    return result(sys_io(&r));
}
static BOOL WINAPI DisconnectNamedPipe(HANDLE h) { return result(KCALL(k_pipe, U(KP_DISCONNECT), U(h))); }
static BOOL WINAPI PeekNamedPipe(HANDLE h, void *buf, DWORD n, DWORD *read, DWORD *avail, DWORD *left)
{
    u32 o[3] = { 0, 0, 0 };
    u64 st = KCALL(k_pipe, U(KP_PEEK), U(h), U(buf), U(n), U(o));
    if (st) return result(st);
    if (read) *read = o[0];
    if (avail) *avail = o[1];
    if (left) *left = o[2];
    return TRUE;
}
static BOOL WINAPI WaitNamedPipeA(const char *name, DWORD ms)
{
    const char *n = name ? kio_pipe_name(name) : NULL;
    if (!n) return fail(123);
    return result(KCALL(k_pipe, U(KP_WAIT), U(n), ms == 0xFFFFFFFFu ? ~0ull : U(ms)));
}
static BOOL WINAPI WaitNamedPipeW(const wchar *name, DWORD ms) { char n[600]; u32 e = to8(name, n, sizeof n); return e ? fail(e) : WaitNamedPipeA(n, ms); }
static BOOL WINAPI SetNamedPipeHandleState(HANDLE h, const DWORD *mode, const DWORD *max, const DWORD *timeout)
{
    (void)max; (void)timeout;
    return mode ? result(KCALL(k_pipe, U(KP_SET_STATE), U(h), U(*mode))) : TRUE;
}
static BOOL WINAPI GetNamedPipeInfo(HANDLE h, DWORD *flags, DWORD *out, DWORD *in, DWORD *max)
{
    u32 o[8];
    u64 st = KCALL(k_pipe, U(KP_INFO), U(h), U(o));
    if (st) return result(st);
    if (flags) *flags = o[0];
    if (out) *out = o[2];
    if (in) *in = o[3];
    if (max) *max = o[4] > 255 ? 255 : o[4];
    return TRUE;
}
static BOOL WINAPI GetNamedPipeHandleStateW(HANDLE h, DWORD *state, DWORD *inst, DWORD *max, DWORD *to, wchar *user, DWORD n)
{
    u32 o[8];
    u64 st = KCALL(k_pipe, U(KP_INFO), U(h), U(o));
    if (st) return result(st);
    if (state) *state = o[1];
    if (inst) *inst = o[5];
    if (max) *max = 0;
    if (to) *to = 0;
    if (user && n) user[0] = 0;
    return TRUE;
}
static BOOL WINAPI GetNamedPipeClientProcessId(HANDLE h, u32 *pid)
{
    u32 o[8];
    u64 st = KCALL(k_pipe, U(KP_INFO), U(h), U(o));
    if (st) return result(st);
    *pid = o[7];
    return TRUE;
}
static BOOL WINAPI TransactNamedPipe(HANDLE h, void *in, DWORD nin, void *out, DWORD nout, DWORD *got, void *ovl)
{
    if (ovl) return fail(50);                                 /* ERROR_NOT_SUPPORTED: only synchronously */
    u32 e = kio_write_all(U(h), in, nin);
    return e ? fail(e) : kio_rw(h, out, nout, got, NULL, 0, NULL);
}
static BOOL WINAPI CallNamedPipeW(const wchar *name, void *in, DWORD nin, void *out, DWORD nout, DWORD *got, DWORD ms)
{
    char n[600];
    u32 e = to8(name, n, sizeof n);
    if (e) return fail(e);
    const char *pn = kio_pipe_name(n);
    u64 h;
    if (!pn) return fail(123);
    while ((e = kio_pipe_open(pn, 3, 0, &h)) == 231) if (!WaitNamedPipeA(n, ms)) return FALSE;
    if (e) return fail(e);
    DWORD mode = 2;
    SetNamedPipeHandleState((HANDLE)h, &mode, NULL, NULL);
    BOOL r = TransactNamedPipe((HANDLE)h, in, nin, out, nout, got, NULL);
    e = TEB_LAST_ERROR(teb());
    sys_close(h);
    set_err(e);
    return r;
}

/* ---- waitable timers ------------------------------------------------------------------------------- */
static HANDLE WINAPI CreateWaitableTimerW(void *sa, BOOL manual, const wchar *name)
{
    (void)name;                                               /* (names are not shared between processes yet) */
    u64 h = KCALL(k_timer, U(KT_CREATE), U(manual != 0));
    if (h && sa_inherits(sa)) kio_inherit(h);
    set_err(h ? 0 : 8);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateWaitableTimerA(void *sa, BOOL manual, const char *name) { (void)name; return CreateWaitableTimerW(sa, manual, NULL); }
static HANDLE WINAPI CreateWaitableTimerExW(void *sa, const wchar *name, DWORD flags, DWORD access) { (void)access; return CreateWaitableTimerW(sa, flags & 1, name); }
static HANDLE WINAPI CreateWaitableTimerExA(void *sa, const char *name, DWORD flags, DWORD access) { (void)access; (void)name; return CreateWaitableTimerW(sa, flags & 1, NULL); }
static BOOL WINAPI SetWaitableTimer(HANDLE h, const s64 *due, long period, void *fn, void *arg, BOOL resume)
{
    (void)resume;
    if (!due || period < 0) return fail(87);
    return result(KCALL(k_timer, U(KT_SET), U(h), U(*due), U((u32)period), U(fn), U(arg)));
}
static BOOL WINAPI SetWaitableTimerEx(HANDLE h, const s64 *due, long period, void *fn, void *arg, void *wake, u32 tolerable) { (void)wake; (void)tolerable; return SetWaitableTimer(h, due, period, fn, arg, FALSE); }
static BOOL WINAPI CancelWaitableTimer(HANDLE h) { return result(KCALL(k_timer, U(KT_CANCEL), U(h), U(0), U(0), U(0), U(0))); }

/* ---- contexts ------------------------------------------------------------------------------------------ */
#define CTX_OURS ON64(0, 2)                                                  /* the CONTEXT of our kind of program */
static BOOL WINAPI GetThreadContext(HANDLE t, CONTEXT_ *c) { return result(KCALL(k_context, U(t), U(0 | CTX_OURS), U(c))); }
#ifndef __i386__
static BOOL WINAPI Wow64GetThreadContext(HANDLE t, CONTEXT32 *c) { return result(KCALL(k_context, U(t), U(2), U(c))); }
static BOOL WINAPI Wow64SetThreadContext(HANDLE t, const CONTEXT32 *c) { return result(KCALL(k_context, U(t), U(3), U(c))); }
#endif
static BOOL WINAPI SetThreadContext(HANDLE t, const CONTEXT_ *c) { return result(KCALL(k_context, U(t), U(1 | CTX_OURS), U(c))); }
u32 WINAPI NtGetContextThread(uptr t, CONTEXT_ *c) { return (u32)KCALL(k_context, t, U(0 | CTX_OURS), U(c)); }
u32 WINAPI NtSetContextThread(uptr t, CONTEXT_ *c) { return (u32)KCALL(k_context, t, U(1 | CTX_OURS), U(c)); }

/* ---- jobs -------------------------------------------------------------------------------------------------- */
typedef struct { s64 PerProcessUserTimeLimit, PerJobUserTimeLimit; u32 LimitFlags; PAD64(pad) uptr MinWs, MaxWs; u32 ActiveProcessLimit; PAD64(pad2) uptr Affinity; u32 PriorityClass, SchedulingClass; } JOB_BASIC_LIMIT;
typedef struct { JOB_BASIC_LIMIT b; u64 io[6]; uptr ProcessMemoryLimit, JobMemoryLimit, PeakProcess, PeakJob; } JOB_EXT_LIMIT;
typedef struct { s64 user, kernel, puser, pkernel; u32 faults, total, active, terminated; } JOB_ACCOUNTING;
_Static_assert(sizeof(JOB_BASIC_LIMIT) == ON64(64, 48) && sizeof(JOB_EXT_LIMIT) == ON64(144, 112) && sizeof(JOB_ACCOUNTING) == 48, "job structures");
static HANDLE WINAPI CreateJobObjectW(void *sa, const wchar *name)
{
    (void)name;
    u64 h = KCALL(k_job, U(KJ_CREATE));
    if (h && sa_inherits(sa)) kio_inherit(h);
    set_err(h ? 0 : 8);
    return (HANDLE)h;
}
static HANDLE WINAPI CreateJobObjectA(void *sa, const char *name) { (void)name; return CreateJobObjectW(sa, NULL); }
static BOOL WINAPI AssignProcessToJobObject(HANDLE j, HANDLE p) { return result(KCALL(k_job, U(KJ_ASSIGN), U(j), U(p))); }
static BOOL WINAPI TerminateJobObject(HANDLE j, u32 code) { return result(KCALL(k_job, U(KJ_TERMINATE), U(j), U(code))); }
static BOOL WINAPI IsProcessInJob(HANDLE p, HANDLE j, BOOL *in) { *in = (BOOL)KCALL(k_job, U(KJ_IN), U(p), U(j)); return TRUE; }
static BOOL WINAPI SetInformationJobObject(HANDLE j, int cls, const void *info, DWORD len)
{
    if ((cls == 2 && len >= sizeof(JOB_BASIC_LIMIT)) || (cls == 9 && len >= sizeof(JOB_EXT_LIMIT))) {
        const JOB_BASIC_LIMIT *b = info;                      /* kept: active processes, kill on close, breakaway; memory and time limits are not enforced */
        return result(KCALL(k_job, U(KJ_LIMITS), U(j), U(b->LimitFlags), U(b->ActiveProcessLimit)));
    }
    if (cls == 7 && len >= 2 * sizeof(uptr)) return result(KCALL(k_job, U(KJ_PORT), U(j), ((const uptr *)info)[1], ((const uptr *)info)[0]));   /* key, port */
    if (cls == 4 || cls == 15) return TRUE;                   /* UI restrictions, CPU rate */
    return fail(87);
}
static BOOL WINAPI QueryInformationJobObject(HANDLE j, int cls, void *info, DWORD len, DWORD *ret)
{
    u64 v[8];
    u64 st = KCALL(k_job, U(KJ_QUERY), U(j), U(v));
    if (st) return result(st);
    u32 need = cls == 1 ? 48 : cls == 8 ? 96 : cls == 2 ? sizeof(JOB_BASIC_LIMIT) : cls == 9 ? sizeof(JOB_EXT_LIMIT) : cls == 3 ? 8 + sizeof(uptr) : 0;
    if (!need) return fail(87);
    if (ret) *ret = need;
    if (len < need) return fail(24);                          /* ERROR_BAD_LENGTH */
    memset(info, 0, need);
    if (cls == 1 || cls == 8) {
        JOB_ACCOUNTING *a = info;
        a->user = a->puser = (s64)v[5] * 10000; a->total = (u32)v[0]; a->active = (u32)v[1]; a->terminated = (u32)v[2];
    } else if (cls == 2 || cls == 9) { JOB_BASIC_LIMIT *b = info; b->LimitFlags = (u32)v[3]; b->ActiveProcessLimit = (u32)v[4]; }
    else {                                                    /* JobObjectBasicProcessIdList */
        u32 pids[256], max = (len - 8) / sizeof(uptr), n = (u32)KCALL(k_job, U(KJ_PIDS), U(j), U(pids), U(256));
        u32 k = n < max ? n : max;
        if (k > 256) k = 256;
        ((u32 *)info)[0] = n; ((u32 *)info)[1] = k;
        for (u32 i = 0; i < k; i++) ((uptr *)((u32 *)info + 2))[i] = pids[i];
        if (ret) *ret = 8 + (u32)sizeof(uptr) * k;
        if (k < n) return fail(234);
    }
    return TRUE;
}

/* ---- memory of processes -------------------------------------------------------------------------------------- */
static BOOL WINAPI ReadProcessMemory(HANDLE p, const void *at, void *buf, uptr n, uptr *done)
{
    u64 st = KCALL(k_memory, U(p), U(KM_READ), U(at), U(buf), n);
    if (done) *done = st ? 0 : n;
    return result(st);
}
static BOOL WINAPI WriteProcessMemory(HANDLE p, void *at, const void *buf, uptr n, uptr *done)
{
    u64 st = KCALL(k_memory, U(p), U(KM_WRITE), U(at), U(buf), n);
    if (st == 0x8000000Du) {                                  /* read-only pages: made writable for the moment, as Windows does */
        u32 old, o2;
        if (!KCALL(k_memory, U(p), U(KM_PROTECT), U(at), n, U(0x40), U(&old))) {
            st = KCALL(k_memory, U(p), U(KM_WRITE), U(at), U(buf), n);
            KCALL(k_memory, U(p), U(KM_PROTECT), U(at), n, U(old), U(&o2));
        }
    }
    if (done) *done = st ? 0 : n;
    return result(st);
}
static void *WINAPI VirtualAllocEx(HANDLE p, void *at, uptr n, DWORD type, DWORD prot)
{
    u64 a = U(at);
    u64 st = KCALL(k_memory, U(p), U(KM_ALLOC), U(&a), n, U(type & 0x3000), U(prot & 0x1FF));
    if (st) { result(st); return NULL; }
    return (void *)a;
}
static void *WINAPI VirtualAlloc2(HANDLE p, void *at, uptr n, DWORD type, DWORD prot, void *ext, u32 next)
{
    (void)ext;
    if (next || (type & 0x44000)) { set_err(87); return NULL; }      /* address requirements, placeholders: not here (programs fall back) */
    return VirtualAllocEx(p ? p : (HANDLE)CUR_PROCESS, at, n, type, prot);
}
static BOOL WINAPI VirtualFreeEx(HANDLE p, void *at, uptr n, DWORD type) { return result(KCALL(k_memory, U(p), U(KM_FREE), U(at), n, U(type))); }
static BOOL WINAPI VirtualProtectEx(HANDLE p, void *at, uptr n, DWORD prot, DWORD *old) { return result(KCALL(k_memory, U(p), U(KM_PROTECT), U(at), n, U(prot), U(old))); }
int mbi_out(const u64 *k, void *out);                         /* kernel32.c */
static uptr WINAPI VirtualQueryEx(HANDLE p, const void *at, void *m, uptr len)
{
    u64 b[6];
    if (len < ON64(48, 28)) { set_err(24); return 0; }
    if (!result(KCALL(k_memory, U(p), U(KM_QUERY), U(at), U(b)))) return 0;
    mbi_out(b, m);
    return ON64(48, 28);
}
/* 1: a process of a 32-bit program, -1: not a handle */
int kproc_wow(HANDLE p) { const u64 r = KCALL(k_object, U(p)); return r ? (r & 4) != 0 : -1; }
int kio_mapped_path(u64 p, u64 at, char *out, u32 size) { return KCALL(k_memory, p, U(KM_PATH), at, U(out), U(size)) == 0; }

/* ---- times --------------------------------------------------------------------------------------------------------- */
static BOOL times(HANDLE h, u64 *c, u64 *e, u64 *k, u64 *u)
{
    u64 v[4];
    if (!result(KCALL(k_times, U(h), U(v)))) return FALSE;
    if (c) *c = v[0];
    if (e) *e = v[1];
    if (k) *k = v[2];
    if (u) *u = v[3];
    return TRUE;
}
BOOL WINAPI GetProcessTimes(HANDLE h, u64 *c, u64 *e, u64 *k, u64 *u) { return times(h, c, e, k, u); }
BOOL WINAPI GetThreadTimes(HANDLE h, u64 *c, u64 *e, u64 *k, u64 *u) { return times(h, c, e, k, u); }

#define E(f) { #f, (void *)f }
static const export_t kio_exports[] = {
    E(SetHandleInformation), E(GetHandleInformation), E(DuplicateHandle), E(QueueUserAPC), E(QueueUserAPC2), E(ReadFileEx), E(WriteFileEx),
    E(GetOverlappedResult), E(GetOverlappedResultEx), E(CancelIo), E(CancelIoEx), E(CancelSynchronousIo), E(CreateIoCompletionPort),
    E(PostQueuedCompletionStatus), E(GetQueuedCompletionStatus), E(GetQueuedCompletionStatusEx), E(SetFileCompletionNotificationModes),
    E(CreatePipe), E(CreateNamedPipeA), E(CreateNamedPipeW), E(ConnectNamedPipe), E(DisconnectNamedPipe), E(PeekNamedPipe),
    E(WaitNamedPipeA), E(WaitNamedPipeW), E(SetNamedPipeHandleState), E(GetNamedPipeInfo), E(GetNamedPipeHandleStateW),
    E(GetNamedPipeClientProcessId), { "GetNamedPipeServerProcessId", (void *)GetNamedPipeClientProcessId }, E(TransactNamedPipe), E(CallNamedPipeW),
    E(CreateWaitableTimerA), E(CreateWaitableTimerW), E(CreateWaitableTimerExA), E(CreateWaitableTimerExW), E(SetWaitableTimer),
    E(SetWaitableTimerEx), E(CancelWaitableTimer), E(GetThreadContext), E(SetThreadContext),
    E(CreateJobObjectA), E(CreateJobObjectW), E(AssignProcessToJobObject), E(TerminateJobObject), E(IsProcessInJob),
    E(SetInformationJobObject), E(QueryInformationJobObject), E(ReadProcessMemory), E(WriteProcessMemory), E(VirtualAllocEx),
    E(VirtualAlloc2), E(VirtualFreeEx), E(VirtualProtectEx), E(VirtualQueryEx), E(GetProcessTimes), E(GetThreadTimes),
#ifndef __i386__
    E(Wow64GetThreadContext), E(Wow64SetThreadContext),
#endif
    { NULL, NULL }
};
USER_DLL(kio_k32, "kernel32.dll", kio_exports);
static const export_t kio_nt[] = {
    E(NtGetContextThread), { "ZwGetContextThread", (void *)NtGetContextThread }, E(NtSetContextThread), { "ZwSetContextThread", (void *)NtSetContextThread },
    { NULL, NULL }
};
USER_DLL(kio_ntdll, "ntdll.dll", kio_nt);
