/*
 * sock_sys.h - the system call interface between ws2_32.dll (user mode,
 * net/ws2_32.c) and the kernel's sockets (net/sock_sys.c). Shared by both.
 *
 * Numbers NET_SYS_BASE + NET_SYS_*; arguments in the Windows syscall
 * convention (r10, rdx, r8, r9; at most 4). Results: >= 0, or a negative
 * errno (NET_E* in net.h). Addresses are one u64: ip << 16 | port, host
 * byte order. Socket numbers are small integers (0..63).
 * The *_SA calls (IPv4 and IPv6) take a pointer to a net_sysaddr instead.
 */
#ifndef PORTALS_SOCK_SYS_H
#define PORTALS_SOCK_SYS_H

#define NET_SYS_BASE 0x1800   /* proposal: 0x1800..0x18FF for networking (user32/gdi32 use 0x1000..) */

enum {
    NET_SYS_SOCKET,           /* (type, af: 0/2 AF_INET, 23 AF_INET6) -> socket */
    NET_SYS_BIND,             /* (s, addr)                   -> 0 */
    NET_SYS_LISTEN,           /* (s, backlog)                -> 0 */
    NET_SYS_ACCEPT,           /* (s, u64 *addr_out)          -> new socket */
    NET_SYS_CONNECT,          /* (s, addr)                   -> 0 */
    NET_SYS_SENDTO,           /* (s, buf, len, addr or 0)    -> bytes */
    NET_SYS_RECVFROM,         /* (s, buf, len, u64 *addr_out or 0) -> bytes, 0 = closed */
    NET_SYS_SHUTDOWN,         /* (s, how)                    -> 0 */
    NET_SYS_CLOSE,            /* (s)                         -> 0 */
    NET_SYS_OPTION,           /* (s, NET_OPT_*, value)       -> see below */
    NET_SYS_GETNAME,          /* (s, peer?, u64 *addr_out)   -> 0 */
    NET_SYS_POLL,             /* ({u32 s, u32 events}[n], n, timeout_ms or -1) -> number ready */
    NET_SYS_RESOLVE,          /* (const char *name, u32 *ip_out) -> 0 */
    NET_SYS_BIND_SA,          /* (s, const net_sysaddr *)    -> 0 */
    NET_SYS_CONNECT_SA,       /* (s, const net_sysaddr *)    -> 0 */
    NET_SYS_ACCEPT_SA,        /* (s, net_sysaddr *out or 0)  -> new socket */
    NET_SYS_SENDTO_SA,        /* (s, buf, len, const net_sysaddr * or 0) -> bytes */
    NET_SYS_RECVFROM_SA,      /* (s, buf, len, net_sysaddr *out or 0) -> bytes */
    NET_SYS_GETNAME_SA,       /* (s, peer?, net_sysaddr *out) -> 0 */
    NET_SYS_LOOKUP,           /* (const char *name, u8 (*out)[16], max, family 0/4/6) -> count (RFC 6724 order) */
    NET_SYS_FW,               /* (NET_FW_GET, buf, size) -> bytes | (NET_FW_SET, fw_rule *, n | enabled << 16) -> 0 */
    NET_SYS_COUNT
};

enum {
    NET_OPT_NONBLOCK,         /* value 0/1 */
    NET_OPT_NREAD,            /* -> bytes waiting */
    NET_OPT_RCVTIMEO,         /* value: ms, 0 = forever */
    NET_OPT_SNDTIMEO,
    NET_OPT_ERROR,            /* -> pending error as a positive errno, 0 if none */
    NET_OPT_TYPE,             /* -> 1 stream, 2 datagram */
    NET_OPT_V6ONLY,           /* value 0/1 (before bind/connect) */
    NET_OPT_GET_V6ONLY,       /* -> 0/1 */
    NET_OPT_FAMILY            /* -> 2 or 23 */
};

/* An address as the *_SA calls pass it (host byte order; IPv4 as ::ffff:a.b.c.d). */
typedef struct {
    unsigned short family;    /* 2 AF_INET, 23 AF_INET6 */
    unsigned short port;
    unsigned int scope;       /* sin6_scope_id */
    unsigned char addr[16];
} net_sysaddr;

/* The firewall's rules (net/fw.c) as user mode passes them (net/fwuser.c). */
#define FW_MAX_RULES 64
#define FW_ALLOW 1
#define FW_BLOCK 2
typedef struct {
    char name[32];
    unsigned char action;     /* FW_ALLOW / FW_BLOCK */
    unsigned char proto;      /* 0 any, 6 TCP, 17 UDP */
    unsigned short port_lo, port_hi;
    char app[32];             /* program file name ("fwtest.exe"), "" or "*" = any */
} fw_rule;
typedef struct { unsigned int enabled, loaded, nrules, nlog; unsigned long long blocked; } fw_state_hdr;
#define NET_FW_GET 0
#define NET_FW_SET 1
int fw_set_rules(const fw_rule *r, int n, int enabled);   /* kernel */
int fw_get_state(unsigned char *out, int max);            /* kernel: header, rules, log lines */

unsigned long long net_syscall(unsigned nr, unsigned long long a1, unsigned long long a2,
                               unsigned long long a3, unsigned long long a4);
void net_syscalls_register(void);   /* kernel: ksyscall_register for every number */
void net_process_exit(unsigned pid);  /* kernel: a process ended; close its sockets */

#endif
