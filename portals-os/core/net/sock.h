/*
 * sock.h - the kernel's socket API: what a ws2_32 (Winsock) layer, or any
 * other kernel code, uses. BSD-like, IPv4 only, small integer descriptors.
 *
 * Conventions
 *   - Addresses and ports are in HOST byte order here. ws2_32 converts from
 *     and to the network order of struct sockaddr_in (htons/htonl).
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
 *   socket(AF_INET, t, p)      sock_socket(SOCK_STREAM | SOCK_DGRAM)
 *   bind / listen / accept     sock_bind / sock_listen / sock_accept
 *   connect                    sock_connect
 *   send / recv                sock_send / sock_recv (flags: MSG_PEEK unsupported)
 *   sendto / recvfrom          sock_sendto / sock_recvfrom
 *   shutdown / closesocket     sock_shutdown / sock_close
 *   select (+ __WSAFDIsSet)    sock_poll (read / write / except sets)
 *   ioctlsocket FIONBIO        sock_set_nonblock;  FIONREAD: sock_nread
 *   setsockopt SO_RCVTIMEO,
 *     SO_SNDTIMEO              sock_set_timeout; SO_REUSEADDR, TCP_NODELAY,
 *                              SO_KEEPALIVE, SO_*BUF: accepted, no effect
 *   getsockopt SO_ERROR        sock_error;  SO_TYPE: sock_type
 *   getsockname / getpeername  sock_getname
 *   gethostbyname,
 *   getaddrinfo                dns_resolve (net.h) + numeric parse
 *   gethostname                "portals"
 */
#ifndef PORTALS_SOCK_H
#define PORTALS_SOCK_H

#include "net.h"

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_MAX    64

#define SOCK_POLL_READ   1          /* data, EOF, error, or a connection to accept */
#define SOCK_POLL_WRITE  2          /* connected and room to send */
#define SOCK_POLL_EXCEPT 4          /* a non-blocking connect failed */

int  sock_socket(int type, void *owner);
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
int  sock_poll(const int *sds, int *events, int n, int timeout_ms);   /* events in: wanted; out: ready */
int  sock_valid(int s);
void *sock_owner(int s);
int  sock_wsa_error(int err);                            /* NET_E* -> WSAE* */

#endif
