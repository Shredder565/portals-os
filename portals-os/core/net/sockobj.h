/*
 * sockobj.h - sockets as handles (net/sockobj.c in the kernel; win32/ws2_32/user/ws2ext.c, ntfile.c).
 *
 * A SOCKET of a program is a handle in its handle table, like on Windows: it can
 * be inherited, duplicated, closed with CloseHandle, read with ReadFile, waited for
 * and tied to an I/O completion port. The calls of sock_sys.h take that handle.
 * Overlapped operations are requests of src/kio.c: KIO_IO with op KIO_SOCK and
 * buf = a sock_req.
 */
#ifndef PORTALS_SOCKOBJ_H
#define PORTALS_SOCKOBJ_H

#define SOCKOBJ_SYS 0x1840       /* (op, a, b, c, d) */
enum { SO_OPEN,                  /* (type, af) -> handle, or a negative errno */
       SO_IS,                    /* (h) -> 1 a socket, 2 the AFD device, 0 neither */
       SO_EVENT,                 /* (h, event h or 0, FD_* mask) -> 0, negative errno: WSAEventSelect */
       SO_EVENTS,                /* (h, event h to reset or 0, u32 out[1 + 10]: mask, errno values) */
       SO_AFD,                   /* () -> a handle of \Device\Afd */
       SO_STATE };               /* (h) -> 0 new, 1 listening, 2 connecting, 3 connected, 4 closed */

#define KIO_SOCK 3               /* kio_req.op */
enum { SQ_RECV, SQ_SEND, SQ_ACCEPT, SQ_CONNECT, SQ_POLL };
typedef struct {
    unsigned int op, nbufs;
    unsigned long long bufs;     /* WSABUF[nbufs]: {u32 len; char *buf}; accept, poll: the output buffer */
    unsigned long long name;     /* sockaddr: where it came from, where it goes, whom to connect to */
    unsigned long long namelen;  /* recv: int *; else the length */
    unsigned long long flags;    /* recv: u32 * or 0 */
    unsigned long long accept;   /* the socket that becomes the connection */
    unsigned int rlen, llen, alen;   /* accept: bytes to receive first, room for the two addresses */
    unsigned int outlen;         /* poll: size of the buffer */
} sock_req;
/* FD_* bits (winsock2.h) */
#define FD_READ_    1
#define FD_WRITE_   2
#define FD_OOB_     4
#define FD_ACCEPT_  8
#define FD_CONNECT_ 16
#define FD_CLOSE_   32
#endif
