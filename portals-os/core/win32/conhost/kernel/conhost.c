/*
 * conhost.c - console sessions for terminal windows (see ../conhost_abi.h).
 *
 * Until now every program wrote to the one kernel console (framebuffer +
 * serial port). A console host (terminal.exe) creates a session here; the
 * processes it starts, and theirs, are attached to it (process_created_hook
 * in src/process.c), and src/syscall.c asks us first for SYS_WRITE,
 * SYS_READLINE and SYS_CONSOLE:
 *
 *   output  a ring of bytes per session; the host takes them with CH_READ
 *           (it blocks with a timeout). A full ring makes the writer wait
 *           for the host (up to 2 s, then the bytes are dropped).
 *   input   the host edits the line in its window and sends it whole with
 *           CH_INPUT; SYS_READLINE of an attached program takes one line.
 *   state   size, cursor and attribute are reported by the host so that
 *           GetConsoleScreenBufferInfo answers; SetConsoleTextAttribute and
 *           the clear call become VT sequences in the output.
 *
 * When the host ends, its session closes: writes are dropped, reads return
 * "no input", so the programs end by themselves or stay silent.
 */
#include "../../../src/kapi.h"
#include "../conhost_abi.h"

/* not in kapi.h: ending a session's programs on Ctrl+C (src/process.c) */
void *process_by_pid(u32 pid);
void  process_terminate(void *p, u32 code);
int   process_ctrl_event(void *p, u32 event);
u32   process_parent_pid(void *p);
extern kevent_t con_in_ready;
void  kobj_unref(void *o);
extern void (*process_created_hook)(u32 creator_pid, u32 pid);

#define OUT_CAP 65536
#define IN_CAP 4096
#define MAXSESS 16
#define MAXATT 256
typedef struct {
    int used, closed;
    u32 id, host_pid;
    u8 *out; u32 oh, ot;                   /* output ring: head (write), tail (read) */
    u8 in[IN_CAP]; u32 ih, it; int lines;  /* input ring */
    kevent_t out_ev, space_ev, in_ev;
    kevent_t ready;                        /* manual-reset: input waits (waiting for the console input handle) */
    u32 raw, raw_pid;                      /* CON_RAW_* of the program that reads keys itself */
    int cols, rows, cx, cy, waiting;
    u32 cur_seq;                           /* how many bytes of output the host had processed when it last reported the cursor */
    u8 attr;
    void *hwnd;
    u16 title[128];
} session;
static session sess[MAXSESS];
static struct { u32 pid; session *s; } att[MAXATT];
static spinlock_t lk = SPINLOCK_INIT;
static u32 next_id = 1;

static session *by_id(u32 id) { for (int i = 0; i < MAXSESS; i++) if (sess[i].used && sess[i].id == id) return &sess[i]; return NULL; }
static session *of_pid(u32 pid) { for (int i = 0; i < MAXATT; i++) if (att[i].pid == pid && att[i].s) return att[i].s; return NULL; }
static int attach(u32 pid, session *s)
{
    for (int i = 0; i < MAXATT; i++) if (att[i].pid == pid && att[i].s) { att[i].s = s; return 1; }
    for (int i = 0; i < MAXATT; i++) if (!att[i].s) { att[i].pid = pid; att[i].s = s; return 1; }
    return 0;
}
static void detach(u32 pid) { for (int i = 0; i < MAXATT; i++) if (att[i].pid == pid) { att[i].s = NULL; att[i].pid = 0; } }

static void created(u32 creator, u32 pid)
{
    if (!creator) return;
    spin_lock(&lk);
    session *s = of_pid(creator);
    if (!s) for (int i = 0; i < MAXSESS; i++) if (sess[i].used && !sess[i].closed && sess[i].host_pid == creator) { s = &sess[i]; break; }
    if (s && !s->closed) attach(pid, s);
    spin_unlock(&lk);
}

static void close_session(session *s)
{
    s->closed = 1;
    kevent_set(&s->out_ev); kevent_set(&s->space_ev); kevent_set(&s->in_ev); kevent_set(&s->ready);
}

static void thread_exit(u32 tid, u32 pid, int last)
{
    (void)tid;
    if (!last) return;
    spin_lock(&lk);
    detach(pid);
    for (int i = 0; i < MAXSESS; i++) {
        session *s = &sess[i];
        if (!s->used) continue;
        if (s->host_pid == pid) {
            close_session(s);
            for (int k = 0; k < MAXATT; k++) if (att[k].s == s) { att[k].s = NULL; att[k].pid = 0; }
            kfree(s->out); s->out = NULL;
            s->used = 0;
        } else { if (s->raw_pid == pid) s->raw = s->raw_pid = 0; kevent_set(&s->out_ev); }          /* the host looks again (a program ended) */
    }
    spin_unlock(&lk);
}

/* ---- the hooks of src/syscall.c ------------------------------------------------ */
static session *mine(void)
{
    spin_lock(&lk);
    session *s = of_pid(current_pid());
    spin_unlock(&lk);
    return s;
}

int conhost_write(const char *buf, u64 n)
{
    session *s = mine();
    if (!s) return 0;
    u64 done = 0;
    int tries = 0;
    while (done < n) {
        spin_lock(&lk);
        if (!s->used || s->closed || !s->out) { spin_unlock(&lk); return 1; }
        while (done < n && s->oh - s->ot < OUT_CAP) s->out[s->oh++ % OUT_CAP] = (u8)buf[done++];
        kevent_set(&s->out_ev);
        spin_unlock(&lk);
        if (done < n) { if (++tries > 20 || kevent_wait(&s->space_ev, 100) < 0) return 1; }   /* the host is not reading: drop */
    }
    return 1;
}

int conhost_readline(char *buf, int size, int *len)
{
    session *s = mine();
    if (!s) return 0;
    for (;;) {
        spin_lock(&lk);
        if (!s->used || s->closed) { spin_unlock(&lk); buf[0] = 0; *len = -1; return 1; }
        if (s->lines > 0) {
            int n = 0;
            while (s->it != s->ih) {
                u8 c = s->in[s->it++ % IN_CAP];
                if (c == '\n') { s->lines--; break; }
                if (c != '\r' && n < size - 1) buf[n++] = (char)c;
            }
            buf[n] = 0;
            if (s->it == s->ih) kevent_reset(&s->ready);
            s->waiting = 0;
            spin_unlock(&lk);
            *len = n;
            return 1;
        }
        s->waiting = 1;
        kevent_set(&s->out_ev);                 /* the host shows its caret */
        spin_unlock(&lk);
        if (kevent_wait(&s->in_ev, 1000) < 0) { buf[0] = 0; *len = -1; return 1; }
    }
}

/* single keys (SetConsoleMode without line input): see sys_console 4 and 5 */
int conhost_raw(u64 op, u64 arg, u8 *buf, u64 *ret)
{
    session *s = mine();
    if (!s) return 0;
    *ret = 0;
    spin_lock(&lk);
    if (s->used && !s->closed) {
        if (op == 5) { s->raw = (u32)arg; s->raw_pid = arg ? current_pid() : 0; kevent_set(&s->out_ev); }      /* the host asks (CH_WAITING) */
        else {
            u32 t = s->it, n = 0, max = (u32)arg;
            while (n < max && t != s->ih) buf[n++] = s->in[t++ % IN_CAP];
            if (!(arg >> 32)) {
                for (u32 i = 0; i < n; i++) if (buf[i] == '\n' && s->lines > 0) s->lines--;
                s->it = t;
                if (t == s->ih) kevent_reset(&s->ready);
            }
            *ret = n;
        }
    }
    spin_unlock(&lk);
    return 1;
}
/* what a wait for the console's input handle waits for (src/kio.c) */
kevent_t *conhost_input_event(void) { session *s = mine(); return s ? &s->ready : &con_in_ready; }

int conhost_console(u64 op, u64 arg, int v[4], u64 *ret)
{
    session *s = mine();
    if (!s) return 0;
    char seq[48];
    *ret = 0;
    switch (op) {
    case 0: {                                   /* SetConsoleTextAttribute -> SGR */
        static const u8 ansi[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
        u8 a = (u8)arg;
        s->attr = a;
        int fg = ansi[a & 7] + ((a & 8) ? 90 : 30), bg = ansi[(a >> 4) & 7] + ((a & 0x80) ? 100 : 40);
        if (a == 7) fmt_snprintf(seq, sizeof seq, "\x1b[0m");
        else fmt_snprintf(seq, sizeof seq, "\x1b[0;%d;%dm", fg, bg);
        conhost_write(seq, strlen(seq));
        break;
    }
    case 1: *ret = s->attr; break;
    case 2: {                                   /* size and cursor (GetConsoleScreenBufferInfo) */
        /* the cursor is where the host put it after everything written so far: wait (a moment) until the host
         * has taken that output and reported back */
        spin_lock(&lk);
        u32 need = s->oh;
        spin_unlock(&lk);
        for (int i = 0; i < 250; i++) {
            spin_lock(&lk);
            int ok = !s->used || s->closed || (int)(s->cur_seq - need) >= 0;
            spin_unlock(&lk);
            if (ok) break;
            sleep_ms(2);
        }
        v[0] = s->cols; v[1] = s->rows; v[2] = s->cx; v[3] = s->cy;
        break;
    }
    case 3: conhost_write("\x1b[2J\x1b[H", 7); break;
    default: *ret = ~0ull;
    }
    return 1;
}

/* one program (a process group in Windows): it must share the caller's console */
static int may_signal(u32 target, void *p)
{
    u32 pid = current_pid();
    if (target == pid) return 1;
    spin_lock(&lk);
    session *a = of_pid(pid), *b = of_pid(target);
    spin_unlock(&lk);
    return a == b && (a || process_parent_pid(p) == pid);
}

/* ---- the system call -------------------------------------------------------------- */
static u64 k_conhost(u64 op, u64 a, u64 b, u64 c, u64 d)
{
    u32 pid = current_pid();
    u64 r = 0;
    switch (op) {
    case CH_CREATE: {
        u8 *ring = kmalloc(OUT_CAP);
        if (!ring) return 0;
        spin_lock(&lk);
        for (int i = 0; i < MAXSESS; i++) if (!sess[i].used) {
            session *s = &sess[i];
            memset(s, 0, sizeof *s);
            s->used = 1; s->id = next_id++; s->host_pid = pid; s->out = ring; ring = NULL;
            s->cols = a ? (int)a : 80; s->rows = b ? (int)b : 25; s->attr = 7;
            kevent_init(&s->out_ev, 0, 0); kevent_init(&s->space_ev, 0, 0); kevent_init(&s->in_ev, 0, 0); kevent_init(&s->ready, 1, 0);
            r = s->id;
            break;
        }
        spin_unlock(&lk);
        kfree(ring);
        break;
    }
    case CH_CLOSE:
        spin_lock(&lk);
        { session *s = by_id((u32)a); if (s && s->host_pid == pid) { close_session(s); r = 1; } }
        spin_unlock(&lk);
        break;
    case CH_READ: {
        if (!c || c > 16384 || !user_ok((void *)b, c, 1)) return ~0ull;
        u8 *tmp = kmalloc(c);
        if (!tmp) return ~0ull;
        for (int pass = 0; pass < 2; pass++) {
            spin_lock(&lk);
            session *s = by_id((u32)a);
            if (!s || s->host_pid != pid) { spin_unlock(&lk); kfree(tmp); return ~0ull; }
            u32 n = 0;
            while (n < c && s->ot != s->oh) tmp[n++] = s->out[s->ot++ % OUT_CAP];
            if (n) kevent_set(&s->space_ev);
            kevent_t *ev = &s->out_ev;
            spin_unlock(&lk);
            if (n) { r = copy_to_user((void *)b, tmp, n) < 0 ? ~0ull : n; break; }
            if (pass || !d) break;
            if (kevent_wait(ev, d) < 0) break;
        }
        kfree(tmp);
        break;
    }
    case CH_INPUT: {
        u8 tmp[512];
        if (!c || c > sizeof tmp || copy_from_user(tmp, (void *)b, c) < 0) return 0;
        spin_lock(&lk);
        session *s = by_id((u32)a);
        if (s && s->host_pid == pid && !s->closed) {
            for (u32 i = 0; i < c && s->ih - s->it < IN_CAP; i++) { s->in[s->ih++ % IN_CAP] = tmp[i]; if (tmp[i] == '\n') s->lines++; }
            kevent_set(&s->in_ev); kevent_set(&s->ready);
            r = 1;
        }
        spin_unlock(&lk);
        break;
    }
    case CH_RESIZE:
        spin_lock(&lk);
        { session *s = by_id((u32)a); if (s && s->host_pid == pid && b >= 10 && c >= 2) { s->cols = (int)b; s->rows = (int)c; r = 1; } }
        spin_unlock(&lk);
        break;
    case CH_CTRL: {
        u32 pids[32];
        int n = 0;
        spin_lock(&lk);
        session *s = by_id((u32)a);
        if (s && s->host_pid == pid) for (int i = 0; i < MAXATT && n < 32; i++) if (att[i].s == s) pids[n++] = att[i].pid;
        spin_unlock(&lk);
        /* the newest program is the foreground one: end it (its creator, the shell, reads again) */
        u32 top = 0;
        for (int i = 0; i < n; i++) if (pids[i] > top) top = pids[i];
        if (top && n > (int)(b >> 8)) {                    /* b >> 8: how many programs to keep (the session's own shell) */
            void *p = process_by_pid(top);
            if (p) { process_ctrl_event(p, (u32)(b & 0xFF)); kobj_unref(p); r = 1; }
        }
        break;
    }
    case CH_CLIENTS:
        spin_lock(&lk);
        { session *s = by_id((u32)a); if (s) for (int i = 0; i < MAXATT; i++) if (att[i].s == s) r++; }
        spin_unlock(&lk);
        break;
    case CH_ATTACH:
        spin_lock(&lk);
        if (a) { session *s = by_id((u32)a); if (s && s->host_pid == pid && !s->closed) r = (u64)attach((u32)b, s); }
        else { session *s = of_pid((u32)b); if (s && !s->closed) r = (u64)attach(pid, s); }
        spin_unlock(&lk);
        break;
    case CH_DETACH: spin_lock(&lk); detach(pid); spin_unlock(&lk); r = 1; break;
    case CH_MINE: spin_lock(&lk); { session *s = of_pid(pid); r = s ? s->id : 0; } spin_unlock(&lk); break;
    case CH_WINDOW:
        spin_lock(&lk);
        { session *s = a ? by_id((u32)a) : of_pid(pid); if (s) { if (b && s->host_pid == pid) s->hwnd = (void *)c; r = (u64)s->hwnd; } }
        spin_unlock(&lk);
        break;
    case CH_TITLE: {
        u16 t[128];
        memset(t, 0, sizeof t);
        if (a == 1) { if (c > 127) c = 127; if (copy_from_user(t, (void *)b, c * 2) < 0) return 0; }
        spin_lock(&lk);
        session *s = a == 2 ? by_id((u32)d) : of_pid(pid);
        if (s) {
            if (a == 1) { memcpy(s->title, t, sizeof t); kevent_set(&s->out_ev); r = 1; }
            else { memcpy(t, s->title, sizeof t); r = 1; }
        }
        spin_unlock(&lk);
        if (r && a != 1) { if (c > 128) c = 128; t[c ? c - 1 : 0] = 0; if (copy_to_user((void *)b, t, c * 2) < 0) r = 0; }
        break;
    }
    case CH_CURSOR:
        spin_lock(&lk);
        { session *s = by_id((u32)a); if (s && s->host_pid == pid && b) { s->cx = (int)(c & 0xFFFF); s->cy = (int)((c >> 16) & 0xFFFF); s->cur_seq = (u32)d; r = 1; } }
        spin_unlock(&lk);
        break;
    case CH_EVENT: {
        u32 pids[32];
        int n = 0;
        if (b) pids[n++] = (u32)b;
        else {
            spin_lock(&lk);
            session *s = of_pid(pid);
            if (s) { for (int i = 0; i < MAXATT && n < 32; i++) if (att[i].s == s) pids[n++] = att[i].pid; }
            else pids[n++] = pid;
            spin_unlock(&lk);
        }
        for (int i = 0; i < n; i++) {
            void *p = process_by_pid(pids[i]);
            if (!p) continue;
            if (!b || may_signal((u32)b, p)) { process_ctrl_event(p, (u32)a); r = 1; }
            kobj_unref(p);
        }
        break;
    }
    case CH_WAITING:
        spin_lock(&lk);
        { session *s = by_id((u32)a); r = s ? (u64)s->waiting | (u64)s->raw << 1 : 0; }
        spin_unlock(&lk);
        break;
    }
    return r;
}

static int conhost_init(void)
{
    ksyscall_register(CONHOST_SYS, (ksyscall_fn)(void *)k_conhost);
    process_created_hook = created;
#ifdef KAPI_THREAD_EXIT_HOOK
    kapi_on_thread_exit(thread_exit);
#endif
    return 0;
}
static driver_t conhost_driver = { "conhost", conhost_init, NULL };
KAPI_DRIVER(conhost_driver);
