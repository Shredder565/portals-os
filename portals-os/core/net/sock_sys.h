/*
 * sock_sys.h - the system call interface between ws2_32.dll (user mode,
 * net/ws2_32.c) and the kernel's sockets (net/sock_sys.c). Shared by both.
 *
 * Numbers NET_SYS_BASE + NET_SYS_*; arguments in the Windows syscall
 * convention (r10, rdx, r8, r9; at most 4). Results: >= 0, or a negative
 * errno (NET_E* in net.h). Addresses are one u64: ip << 16 | port, host
 * byte order. Socket numbers are small integers (0..63).
 */
#ifndef PORTALS_SOCK_SYS_H
#define PORTALS_SOCK_SYS_H

#define NET_SYS_BASE 0x1800   /* proposal: 0x1800..0x18FF for networking (user32/gdi32 use 0x1000..) */

enum {
    NET_SYS_SOCKET,           /* (type)                      -> socket */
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
    NET_SYS_COUNT
};

enum {
    NET_OPT_NONBLOCK,         /* value 0/1 */
    NET_OPT_NREAD,            /* -> bytes waiting */
    NET_OPT_RCVTIMEO,         /* value: ms, 0 = forever */
    NET_OPT_SNDTIMEO,
    NET_OPT_ERROR,            /* -> pending error as a positive errno, 0 if none */
    NET_OPT_TYPE              /* -> 1 stream, 2 datagram */
};

unsigned long long net_syscall(unsigned nr, unsigned long long a1, unsigned long long a2,
                               unsigned long long a3, unsigned long long a4);
void net_syscalls_register(void);   /* kernel: ksyscall_register for every number */
void net_process_exit(unsigned pid);  /* kernel: a process ended; close its sockets */

#endif
