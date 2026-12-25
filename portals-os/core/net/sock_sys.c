/*
 * sock_sys.c - the kernel half of ws2_32: system calls NET_SYS_BASE + n
 * that the user-mode ws2_32.dll (net/ws2_32.c) makes. At most 4 arguments
 * each (they arrive in r10, rdx, r8, r9). User pointers are checked and
 * copied (copy_from_user/copy_to_user); data moves through a 16 KB bounce
 * buffer per call (kmalloc: the call may block and others run meanwhile). Returns >= 0 or a negative NET_E* code.
 *
 * Addresses travel as one u64: ip << 16 | port (host byte order).
 * A socket belongs to the process that made it (sock_close_owner when the
 * process ends - needs a process-exit hook from the kernel).
 */
#include "sock.h"
#include "sock_sys.h"

#ifdef NET_HOST
u32 current_pid(void);
int copy_from_user(void *dst, const void *usrc, size_t n);
int copy_to_user(void *udst, const void *src, size_t n);
#endif

#define CHUNK 16384
#define OWNER ((void *)(u64)(current_pid() + 1))
#define ADDR(ip, port) ((u64)(ip) << 16 | (port))

/* the socket, if it exists and belongs to the calling process */
int sockobj_sd(u64 h) __attribute__((weak));               /* drivers/net/sockobj.c: sockets as handles */
s64 sockobj_wrap(int sd) __attribute__((weak));
int sockobj_close(u64 h) __attribute__((weak));
static int own(u64 s) { if (s >= SOCK_MAX && sockobj_sd) return sockobj_sd(s); return s < SOCK_MAX && sock_valid((int)s) && sock_owner((int)s) == OWNER ? (int)s : NET_EINVAL; }

static u64 sys_socket(u64 type, u64 af, u64 c, u64 d) { (void)c; (void)d; return (u64)(s64)sock_socket_af(af ? (int)af : NET_AF_INET, (int)type, OWNER); }
static u64 sys_bind(u64 s, u64 addr, u64 c, u64 d) { (void)c; (void)d; return (u64)(s64)sock_bind(own(s), (u32)(addr >> 16), (u16)addr); }
static u64 sys_listen(u64 s, u64 backlog, u64 c, u64 d) { (void)c; (void)d; return (u64)(s64)sock_listen(own(s), (int)backlog); }
static u64 sys_connect(u64 s, u64 addr, u64 c, u64 d) { (void)c; (void)d; return (u64)(s64)sock_connect(own(s), (u32)(addr >> 16), (u16)addr); }
static u64 sys_shutdown(u64 s, u64 how, u64 c, u64 d) { (void)c; (void)d; return (u64)(s64)sock_shutdown(own(s), (int)how); }
static u64 sys_close(u64 s, u64 b, u64 c, u64 d) { (void)b; (void)c; (void)d; return (u64)(s64)(s >= SOCK_MAX && sockobj_close ? sockobj_close(s) : sock_close(own(s))); }

static u64 sys_accept(u64 s, u64 uaddr, u64 c, u64 d)
{
    (void)c; (void)d;
    u32 ip; u16 port;
    int n = sock_accept(own(s), &ip, &port);
    u64 a = ADDR(ip, port);
    if (n >= 0 && uaddr && copy_to_user((void *)uaddr, &a, 8)) { sock_close(n); return (u64)(s64)NET_EINVAL; }
    if (n >= 0 && s >= SOCK_MAX && sockobj_wrap) return (u64)sockobj_wrap(n);
    return (u64)(s64)n;
}

/* send/sendto: copy the user's data in chunks */
static u64 sys_sendto(u64 s, u64 ubuf, u64 len, u64 addr)
{
    int k = own(s);
    s64 r = 0, done = 0;
    if (k < 0) return (u64)(s64)k;
    u8 *bounce = kmalloc(CHUNK);
    if (!bounce) return (u64)(s64)NET_ENOMEM;
    if (sock_type(k) == SOCK_DGRAM) {                     /* one datagram */
        if (len > CHUNK) r = NET_EMSGSIZE;
        else if (copy_from_user(bounce, (void *)ubuf, len)) r = NET_EINVAL;
        else r = sock_sendto(k, bounce, (int)len, (u32)(addr >> 16), (u16)addr);
        kfree(bounce);
        return (u64)r;
    }
    while ((u64)done < len) {
        int n = (int)(len - (u64)done < CHUNK ? len - (u64)done : CHUNK);
        if (copy_from_user(bounce, (u8 *)ubuf + done, (size_t)n)) { r = NET_EINVAL; break; }
        r = sock_send(k, bounce, n);
        if (r < 0) break;
        done += r;
        if (r < n) break;                                 /* non-blocking: partial */
    }
    kfree(bounce);
    return (u64)(done ? done : r);
}

static u64 sys_recvfrom(u64 s, u64 ubuf, u64 len, u64 uaddr)
{
    u32 ip = 0; u16 port = 0;
    u8 *bounce = kmalloc(CHUNK);
    if (!bounce) return (u64)(s64)NET_ENOMEM;
    int peek = len >> 62 & 1 ? NET_PEEK : 0;              /* bit 62: MSG_PEEK */
    len &= ~(1ull << 62);
    int n = sock_recvfrom(own(s), bounce, (int)(len < CHUNK ? len : CHUNK) | peek, &ip, &port);
    u64 a = ADDR(ip, port);
    if (n >= 0 && (copy_to_user((void *)ubuf, bounce, (size_t)n) || (uaddr && copy_to_user((void *)uaddr, &a, 8))))
        n = NET_EINVAL;
    kfree(bounce);
    return (u64)(s64)n;
}

/* ---- the *_SA calls: addresses of either family ---------------------------------- */
_Static_assert(sizeof(net_sysaddr) == sizeof(net_sockaddr), "net_sysaddr layout");

static int addr_in(u64 uaddr, net_sockaddr *a)
{
    net_sysaddr x;
    if (!uaddr || copy_from_user(&x, (void *)uaddr, sizeof x)) return NET_EINVAL;
    a->family = x.family; a->port = x.port; a->scope = x.scope;
    memcpy(a->addr.b, x.addr, 16);
    return 0;
}

static int addr_out(u64 uaddr, const net_sockaddr *a)
{
    net_sysaddr x;
    x.family = a->family; x.port = a->port; x.scope = a->scope;
    memcpy(x.addr, a->addr.b, 16);
    return uaddr && copy_to_user((void *)uaddr, &x, sizeof x) ? NET_EINVAL : 0;
}

static u64 sys_bind_sa(u64 s, u64 uaddr, u64 c, u64 d)
{
    (void)c; (void)d;
    net_sockaddr a;
    int r = addr_in(uaddr, &a);
    return (u64)(s64)(r ? r : sock_bind_sa(own(s), &a));
}

static u64 sys_connect_sa(u64 s, u64 uaddr, u64 c, u64 d)
{
    (void)c; (void)d;
    net_sockaddr a;
    int r = addr_in(uaddr, &a);
    return (u64)(s64)(r ? r : sock_connect_sa(own(s), &a));
}

static u64 sys_accept_sa(u64 s, u64 uaddr, u64 c, u64 d)
{
    (void)c; (void)d;
    net_sockaddr a;
    int n = sock_accept_sa(own(s), &a);
    if (n >= 0 && addr_out(uaddr, &a)) { sock_close(n); return (u64)(s64)NET_EINVAL; }
    if (n >= 0 && s >= SOCK_MAX && sockobj_wrap) return (u64)sockobj_wrap(n);
    return (u64)(s64)n;
}

static u64 sys_sendto_sa(u64 s, u64 ubuf, u64 len, u64 uaddr)
{
    int k = own(s);
    if (k < 0) return (u64)(s64)k;
    if (sock_type(k) != SOCK_DGRAM || !uaddr) return sys_sendto(s, ubuf, len, 0);
    net_sockaddr a;
    if (addr_in(uaddr, &a)) return (u64)(s64)NET_EINVAL;
    if (len > CHUNK) return (u64)(s64)NET_EMSGSIZE;
    u8 *bounce = kmalloc(CHUNK);
    if (!bounce) return (u64)(s64)NET_ENOMEM;
    s64 r = copy_from_user(bounce, (void *)ubuf, len) ? NET_EINVAL : sock_sendto_sa(k, bounce, (int)len, &a);
    kfree(bounce);
    return (u64)r;
}

static u64 sys_recvfrom_sa(u64 s, u64 ubuf, u64 len, u64 uaddr)
{
    net_sockaddr a;
    u8 *bounce = kmalloc(CHUNK);
    if (!bounce) return (u64)(s64)NET_ENOMEM;
    memset(&a, 0, sizeof a);
    int peek = len >> 62 & 1 ? NET_PEEK : 0;
    len &= ~(1ull << 62);
    int n = sock_recvfrom_sa(own(s), bounce, (int)(len < CHUNK ? len : CHUNK) | peek, &a);
    if (n >= 0 && (copy_to_user((void *)ubuf, bounce, (size_t)n) || (uaddr && addr_out(uaddr, &a)))) n = NET_EINVAL;
    kfree(bounce);
    return (u64)(s64)n;
}

static u64 sys_getname_sa(u64 s, u64 peer, u64 uaddr, u64 d)
{
    (void)d;
    net_sockaddr a;
    int r = sock_getname_sa(own(s), (int)peer, &a);
    if (!r) r = addr_out(uaddr, &a);
    return (u64)(s64)r;
}

/* lookup: a name to up to max addresses (16 bytes each, IPv4 v4-mapped), sorted */
static u64 sys_lookup(u64 uname, u64 uout, u64 max, u64 family)
{
    char name[256];
    ip6_addr res[16];
    int i = 0;
    for (; i < 255; i++) { if (copy_from_user(&name[i], (char *)uname + i, 1)) return (u64)(s64)NET_EINVAL; if (!name[i]) break; }
    name[i] = 0;
    if (max > 16) max = 16;
    if (!max) return (u64)(s64)NET_EINVAL;
    int n = dns_lookup(name, (int)family, res, (int)max, 5000);
    if (n > 0 && copy_to_user((void *)uout, res, (size_t)n * 16)) n = NET_EINVAL;
    return (u64)(s64)n;
}

/* options: FIONBIO, FIONREAD, timeouts, SO_ERROR, SO_TYPE */
static u64 sys_option(u64 s, u64 opt, u64 value, u64 d)
{
    (void)d;
    int k = own(s);
    if (k < 0) return (u64)(s64)k;
    switch (opt) {
    case NET_OPT_NONBLOCK: return (u64)(s64)sock_set_nonblock(k, (int)value);
    case NET_OPT_NREAD:    return (u64)(s64)sock_nread(k);
    case NET_OPT_RCVTIMEO: return (u64)(s64)sock_set_timeout(k, (int)value, -1);
    case NET_OPT_SNDTIMEO: return (u64)(s64)sock_set_timeout(k, -1, (int)value);
    case NET_OPT_ERROR:    return (u64)(s64)-sock_error(k);           /* as a positive errno */
    case NET_OPT_TYPE:     return (u64)(s64)sock_type(k);
    case NET_OPT_V6ONLY:   return (u64)(s64)sock_set_v6only(k, (int)value);
    case NET_OPT_GET_V6ONLY: return (u64)(s64)sock_get_v6only(k);
    case NET_OPT_FAMILY:   return (u64)(s64)sock_family(k);
    }
    return (u64)(s64)NET_EINVAL;
}

static u64 sys_getname(u64 s, u64 peer, u64 uaddr, u64 d)
{
    (void)d;
    u32 ip; u16 port;
    int r = sock_getname(own(s), (int)peer, &ip, &port);
    u64 a = ADDR(ip, port);
    if (!r && copy_to_user((void *)uaddr, &a, 8)) r = NET_EINVAL;
    return (u64)(s64)r;
}

/* poll: an array of {u32 socket, u32 events} in user memory, rewritten with what is ready */
static u64 sys_poll(u64 uarr, u64 n, u64 timeout, u64 d)
{
    (void)d;
    u32 arr[2 * SOCK_MAX];
    int sds[SOCK_MAX] = { 0 }, ev[SOCK_MAX] = { 0 };
    if (n > SOCK_MAX || copy_from_user(arr, (void *)uarr, n * 8)) return (u64)(s64)NET_EINVAL;
    for (u64 i = 0; i < n; i++) { sds[i] = arr[2 * i] >= SOCK_MAX ? own(arr[2 * i]) : (int)arr[2 * i]; ev[i] = (int)arr[2 * i + 1]; }
    int r = sock_poll(sds, ev, (int)n, (int)(s64)timeout);
    for (u64 i = 0; i < n; i++) arr[2 * i + 1] = (u32)ev[i];
    if (r >= 0 && copy_to_user((void *)uarr, arr, n * 8)) return (u64)(s64)NET_EINVAL;
    return (u64)(s64)r;
}

/* resolve: a host name (NUL-terminated, < 256 bytes) to an IPv4 address */
static u64 sys_resolve(u64 uname, u64 uip, u64 c, u64 d)
{
    (void)c; (void)d;
    char name[256];
    u32 ip;
    int i = 0;
    for (; i < 255; i++) { if (copy_from_user(&name[i], (char *)uname + i, 1)) return (u64)(s64)NET_EINVAL; if (!name[i]) break; }
    name[i] = 0;
    int r = dns_resolve(name, &ip, 5000);
    if (!r && copy_to_user((void *)uip, &ip, 4)) r = NET_EINVAL;
    return (u64)(s64)r;
}

typedef u64 (*sys_fn)(u64, u64, u64, u64);
/* the firewall: read its state, or load rules (from user mode: net/fwuser.c, which reads the registry) */
static u64 sys_fw(u64 op, u64 ubuf, u64 n, u64 d)
{
    (void)d;
    if (op == NET_FW_GET) {
        int max = n > 32768 ? 32768 : (int)n;
        u8 *b = kmalloc((size_t)max);
        if (!b) return (u64)(s64)NET_ENOMEM;
        int r = fw_get_state(b, max);
        if (r > 0 && copy_to_user((void *)ubuf, b, (size_t)r)) r = NET_EINVAL;
        kfree(b);
        return (u64)(s64)r;
    }
    if (op == NET_FW_SET) {
        int cnt = (int)(n & 0xFFFF), en = (int)((n >> 16) & 0xFF);
        if (cnt > FW_MAX_RULES) return (u64)(s64)NET_EINVAL;
        fw_rule *r = kmalloc(sizeof(fw_rule) * (size_t)(cnt ? cnt : 1));
        if (!r) return (u64)(s64)NET_ENOMEM;
        int e = cnt && copy_from_user(r, (void *)ubuf, sizeof(fw_rule) * (size_t)cnt) ? NET_EINVAL : fw_set_rules(r, cnt, en == 0xFF ? -1 : en);
        kfree(r);
        return (u64)(s64)e;
    }
    return (u64)(s64)NET_EINVAL;
}

static const sys_fn table[NET_SYS_COUNT] = {
    [NET_SYS_SOCKET] = sys_socket, [NET_SYS_BIND] = sys_bind, [NET_SYS_LISTEN] = sys_listen,
    [NET_SYS_ACCEPT] = sys_accept, [NET_SYS_CONNECT] = sys_connect, [NET_SYS_SENDTO] = sys_sendto,
    [NET_SYS_RECVFROM] = sys_recvfrom, [NET_SYS_SHUTDOWN] = sys_shutdown, [NET_SYS_CLOSE] = sys_close,
    [NET_SYS_OPTION] = sys_option, [NET_SYS_GETNAME] = sys_getname, [NET_SYS_POLL] = sys_poll,
    [NET_SYS_RESOLVE] = sys_resolve, [NET_SYS_BIND_SA] = sys_bind_sa, [NET_SYS_CONNECT_SA] = sys_connect_sa,
    [NET_SYS_ACCEPT_SA] = sys_accept_sa, [NET_SYS_SENDTO_SA] = sys_sendto_sa, [NET_SYS_RECVFROM_SA] = sys_recvfrom_sa,
    [NET_SYS_GETNAME_SA] = sys_getname_sa, [NET_SYS_LOOKUP] = sys_lookup, [NET_SYS_FW] = sys_fw,
};

unsigned long long net_syscall(unsigned nr, unsigned long long a1, unsigned long long a2,
                               unsigned long long a3, unsigned long long a4)
{
    if (nr >= NET_SYS_COUNT || !table[nr]) return (u64)(s64)NET_EINVAL;
    return table[nr](a1, a2, a3, a4);
}

/* The kernel calls this when a process has ended: close what it left open. */
void net_process_exit(u32 pid) { sock_close_owner((void *)(u64)(pid + 1)); }

#ifndef NET_HOST
/* One kernel entry point per number (the kernel passes up to 6 arguments). */
#define ENTRY(n) static u64 entry_##n(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) { (void)e; (void)f; return net_syscall(n, a, b, c, d); }
ENTRY(0) ENTRY(1) ENTRY(2) ENTRY(3) ENTRY(4) ENTRY(5) ENTRY(6) ENTRY(7) ENTRY(8) ENTRY(9) ENTRY(10) ENTRY(11) ENTRY(12)
ENTRY(13) ENTRY(14) ENTRY(15) ENTRY(16) ENTRY(17) ENTRY(18) ENTRY(19) ENTRY(20)
static const ksyscall_fn entries[NET_SYS_COUNT] = { entry_0, entry_1, entry_2, entry_3, entry_4, entry_5, entry_6,
                                                     entry_7, entry_8, entry_9, entry_10, entry_11, entry_12,
                                                     entry_13, entry_14, entry_15, entry_16, entry_17, entry_18, entry_19,
                                                     entry_20 };

void net_syscalls_register(void)
{
    for (u32 i = 0; i < NET_SYS_COUNT; i++)
        if (ksyscall_register(NET_SYS_BASE + i, entries[i]) != 0) {
            kprintf("[net] system call 0x%x is taken: no Winsock for programs\n", NET_SYS_BASE + i);
            return;
        }
}
#endif
