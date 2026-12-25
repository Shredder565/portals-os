/* netio_posix.c - net/http's sockets on the build machine (host tests). */
#include "../../../net/http/http.h"
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <errno.h>

int netio_connect(const char *host, u16 port, int timeout_ms, netsock *out, char *addr, size_t addrmax)
{
    (void)timeout_ms;
    char ps[8];
    snprintf(ps, sizeof ps, "%u", port);
    struct addrinfo hints = { 0 }, *list, *a;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, ps, &hints, &list)) return HTTP_E_RESOLVE;
    int r = HTTP_E_CONNECT;
    for (a = list; a; a = a->ai_next) {
        int s = socket(a->ai_family, SOCK_STREAM, 0);
        if (s < 0) continue;
        if (!connect(s, a->ai_addr, a->ai_addrlen)) {
            *out = s;
            if (addr) getnameinfo(a->ai_addr, a->ai_addrlen, addr, (socklen_t)addrmax, NULL, 0, NI_NUMERICHOST);
            r = 0;
            break;
        }
        close(s);
    }
    freeaddrinfo(list);
    return r;
}
int netio_send(netsock s, const void *p, int n) { ssize_t r = send((int)s, p, (size_t)n, MSG_NOSIGNAL); return r < 0 ? HTTP_E_SEND : (int)r; }
int netio_recv(netsock s, void *p, int n)
{
    ssize_t r = recv((int)s, p, (size_t)n, 0);
    if (r >= 0) return (int)r;
    return errno == EAGAIN || errno == EWOULDBLOCK ? HTTP_E_TIMEOUT : HTTP_E_CLOSED;
}
void netio_set_timeouts(netsock s, int recv_ms, int send_ms)
{
    struct timeval r = { recv_ms / 1000, (recv_ms % 1000) * 1000 }, w = { send_ms / 1000, (send_ms % 1000) * 1000 };
    setsockopt((int)s, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    setsockopt((int)s, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof w);
}
void netio_close(netsock s) { close((int)s); }
int netio_pending(netsock s) { struct pollfd p = { (int)s, POLLIN, 0 }; return poll(&p, 1, 0) > 0; }
u64 netio_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000; }
const char *netio_env(const char *n) { return getenv(n); }
typedef struct { pthread_mutex_t m; pthread_cond_t c; } psync;       /* (all zero is a valid start on Linux) */
_Static_assert(sizeof(psync) <= sizeof(hsync), "hsync");
void sync_lock(hsync *s) { pthread_mutex_lock(&((psync *)s)->m); }
void sync_unlock(hsync *s) { pthread_mutex_unlock(&((psync *)s)->m); }
void sync_wake(hsync *s) { pthread_cond_broadcast(&((psync *)s)->c); }
void sync_wait(hsync *s, int ms)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_nsec += (long)(ms % 1000) * 1000000; t.tv_sec += ms / 1000 + t.tv_nsec / 1000000000; t.tv_nsec %= 1000000000;
    pthread_cond_timedwait(&((psync *)s)->c, &((psync *)s)->m, &t);
}
