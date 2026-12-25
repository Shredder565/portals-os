/*
 * sock.h - the kernel's socket API: what a ws2_32 (Winsock) layer, or any
 * other kernel code, uses. BSD-like, IPv4 and IPv6, small integer descriptors.
 *
 * Conventions
 *   - Addresses and ports are in HOST byte order here. ws2_32 converts from
 *     and to the network order of struct sockaddr_in / sockaddr_in6.
 *   - Families: an AF_INET socket takes AF_INET addresses (net_sockaddr
 *     family 2; the u32 calls below are shortcuts for it). An AF_INET6
 *     socket takes AF_INET6 addresses (family 23); with IPV6_V6ONLY off
 *     (Windows' default is on) also v4-mapped ones (::ffff:a.b.c.d), which
 *     then go over IPv4, and IPv4 peers show up v4-mapped.
 *   - Every call returns >= 0 on success or a negative NET_E* code
 *     (net.h; the numbers are Linux errno values). sock_wsa_error() maps
 *     them to WSAE* codes for WSAGetLastError().
 *   - Calls block (the caller sleeps with interrupts on, the stack keeps
 *     running from the timer and NIC interrupts) unless the socket is
 *     non-blocking (FIONBIO), then they return NET_EAGAIN (WSAEWOULDBLOCK).
 *     A connect on a non-blocking socket returns NET_EINPROGRESS; select
 *     reports it writable once connected, "except" if it failed.
 *   - Each socket remembers an owner (the process); sock_close_owner()
 *     closes what a finished program left open.
 *
 * Programs reach it through ws2_32.dll (net/ws2_32.c, user mode), which
 * makes the system calls of sock_sys.h; sock_sys.c turns them into these
 * calls after checking the user pointers.
 *
 * Winsock function -> kernel call:
 *   WSAStartup/WSACleanup      nothing to do in the kernel (bookkeeping only)
 *   socket(AF_INET[6], t, p)   sock_socket_af(af, SOCK_STREAM | SOCK_DGRAM)
 *   bind / listen / accept     sock_bind / sock_listen / sock_accept
 *   connect                    sock_connect
 *   send / recv                sock_send / sock_recv (MSG_PEEK: len | NET_PEEK)
 *   sendto / recvfrom          sock_sendto / sock_recvfrom
 *   shutdown / closesocket     sock_shutdown / sock_close
 *   select (+ __WSAFDIsSet)    sock_poll (read / write / except sets)
 *   ioctlsocket FIONBIO        sock_set_nonblock;  FIONREAD: sock_nread
 *   setsockopt SO_RCVTIMEO,
 *     SO_SNDTIMEO              sock_set_timeout; SO_REUSEADDR, TCP_NODELAY,
 *                              SO_KEEPALIVE, SO_*BUF: accepted, no effect
 *   getsockopt SO_ERROR        sock_error;  SO_TYPE: sock_type
 *   IPV6_V6ONLY                sock_set_v6only / sock_get_v6only
 *   getsockname / getpeername  sock_getname
 *   gethostbyname,
 *   getaddrinfo                dns_lookup (net.h, A + AAAA, RFC 6724 order) + numeric parse
 *   gethostname                "portals"
 */
#ifndef PORTALS_SOCK_H
#define PORTALS_SOCK_H

#include "net.h"

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_MAX    256

#define SOCK_POLL_READ   1          /* data, EOF, error, or a connection to accept */
#define SOCK_POLL_WRITE  2          /* connected and room to send */
#define SOCK_POLL_EXCEPT 4          /* a non-blocking connect failed */

#define NET_AF_INET  2
#define NET_AF_INET6 23
typedef struct {
    u16 family;                     /* NET_AF_INET or NET_AF_INET6 */
    u16 port;                       /* host byte order */
    u32 scope;                      /* IPv6 scope id (interface index) */
    ip6_addr addr;                  /* NET_AF_INET: ::ffff:a.b.c.d */
} net_sockaddr;

int  sock_socket(int type, void *owner);                 /* AF_INET */
int  sock_socket_af(int af, int type, void *owner);
int  sock_bind_sa(int s, const net_sockaddr *a);
int  sock_connect_sa(int s, const net_sockaddr *a);
int  sock_accept_sa(int s, net_sockaddr *a);
int  sock_sendto_sa(int s, const void *buf, int len, const net_sockaddr *a);   /* a NULL: connected */
int  sock_recvfrom_sa(int s, void *buf, int len, net_sockaddr *a);
int  sock_getname_sa(int s, int peer, net_sockaddr *a);
int  sock_set_v6only(int s, int on);
int  sock_get_v6only(int s);
int  sock_family(int s);
int  sock_bind(int s, u32 ip, u16 port);
int  sock_listen(int s, int backlog);
int  sock_accept(int s, u32 *ip, u16 *port);             /* new descriptor */
int  sock_connect(int s, u32 ip, u16 port);
int  sock_send(int s, const void *buf, int len);         /* bytes sent (all of them unless non-blocking) */
int  sock_recv(int s, void *buf, int len);               /* bytes; 0 = the peer closed */
int  sock_sendto(int s, const void *buf, int len, u32 ip, u16 port);
int  sock_recvfrom(int s, void *buf, int len, u32 *ip, u16 *port);
int  sock_shutdown(int s, int how);                      /* 0 recv, 1 send, 2 both */
int  sock_close(int s);
void sock_close_owner(void *owner);
int  sock_set_nonblock(int s, int on);
int  sock_set_timeout(int s, int recv_ms, int send_ms);  /* 0 = forever; -1 = leave as is */
int  sock_getname(int s, int peer, u32 *ip, u16 *port);
int  sock_nread(int s);                                  /* bytes ready to read */
int  sock_error(int s);                                  /* pending error, cleared */
int  sock_type(int s);
int  sock_state(int s);                                  /* 0 new, 1 listening, 2 connecting, 3 connected, 4 closed or failed */
void sock_set_owner(int s, void *owner);
int  sock_poll(const int *sds, int *events, int n, int timeout_ms);   /* events in: wanted; out: ready */
int  sock_valid(int s);
void *sock_owner(int s);
int  sock_wsa_error(int err);                            /* NET_E* -> WSAE* */

#endif
