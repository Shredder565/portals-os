/* sockaio.c - sockets as handles: completion ports with AcceptEx, ConnectEx, WSASend and WSARecv, event
 * selection, WSAPoll, inheritance. Everything over the loopback interface. */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include "t.h"

static void *ext(SOCKET s, GUID g) { void *f = NULL; DWORD n; WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof g, &f, sizeof f, &n, NULL, NULL); return f; }

int main(int argc, char **argv)
{
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    if (argc > 1) {                                        /* child: an inherited socket */
        SOCKET s = (SOCKET)strtoull(argv[1], NULL, 10);
        return send(s, "from the child", 14, 0) == 14 ? 3 : 1;
    }
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), a = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED), c = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_OVERLAPPED);
    struct sockaddr_in sin = { .sin_family = AF_INET }, any = { .sin_family = AF_INET };
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int sl = sizeof sin;
    CHECK(!bind(l, (struct sockaddr *)&sin, sl) && !listen(l, 5) && !getsockname(l, (struct sockaddr *)&sin, &sl) && sin.sin_port);
    CHECK(GetFileType((HANDLE)l) == FILE_TYPE_PIPE);
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    CHECK(CreateIoCompletionPort((HANDLE)l, port, 1, 0) && CreateIoCompletionPort((HANDLE)a, port, 2, 0) && CreateIoCompletionPort((HANDLE)c, port, 3, 0));
    LPFN_ACCEPTEX ax = ext(l, (GUID)WSAID_ACCEPTEX);
    LPFN_CONNECTEX cx = ext(c, (GUID)WSAID_CONNECTEX);
    LPFN_GETACCEPTEXSOCKADDRS gx = ext(l, (GUID)WSAID_GETACCEPTEXSOCKADDRS);
    CHECK(ax && cx && gx);
    char out[128], buf[64];
    DWORD n, fl = 0;
    ULONG_PTR key;
    OVERLAPPED oa = { 0 }, oc = { 0 }, os = { 0 }, or = { 0 }, *po;
    CHECK(!ax(l, a, out, 0, 32, 32, &n, &oa) && WSAGetLastError() == ERROR_IO_PENDING);
    CHECK(!bind(c, (struct sockaddr *)&any, sizeof any));
    CHECK(cx(c, (struct sockaddr *)&sin, sizeof sin, NULL, 0, &n, &oc) || WSAGetLastError() == ERROR_IO_PENDING);
    int seen = 0;
    for (int i = 0; i < 2; i++) if (GetQueuedCompletionStatus(port, &n, &key, &po, 5000)) seen |= po == &oa && key == 1 ? 1 : po == &oc && key == 3 ? 2 : 4;
    CHECK(seen == 3);
    CHECK(!setsockopt(a, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&l, sizeof l));
    struct sockaddr *la, *ra;
    int lal, ral;
    gx(out, 0, 32, 32, &la, &lal, &ra, &ral);
    CHECK(((struct sockaddr_in *)la)->sin_port == sin.sin_port && ((struct sockaddr_in *)ra)->sin_addr.s_addr == sin.sin_addr.s_addr);
    WSABUF rb[2] = { { 3, buf }, { 40, buf + 10 } }, sb[2] = { { 4, "gath" }, { 5, "ering" } };
    CHECK(WSARecv(a, rb, 2, NULL, &fl, &or, NULL) == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING);
    CHECK(!WSASend(c, sb, 2, &n, 0, &os, NULL) || WSAGetLastError() == WSA_IO_PENDING);
    seen = 0;
    for (int i = 0; i < 2; i++) if (GetQueuedCompletionStatus(port, &n, &key, &po, 5000)) { CHECK(n == 9); seen |= po == &or ? 1 : po == &os ? 2 : 4; }
    CHECK(seen == 3 && !memcmp(buf, "gat", 3) && !memcmp(buf + 10, "hering", 6));
    CHECK(WSARecv(a, rb, 1, NULL, &fl, &or, NULL) == SOCKET_ERROR && CancelIoEx((HANDLE)a, &or));
    CHECK(!GetQueuedCompletionStatus(port, &n, &key, &po, 5000) && po == &or && GetLastError() == ERROR_OPERATION_ABORTED);
    /* events */
    WSAEVENT ev = WSACreateEvent();
    WSANETWORKEVENTS ne;
    CHECK(!WSAEventSelect(a, ev, FD_READ | FD_CLOSE) && WSAWaitForMultipleEvents(1, &ev, FALSE, 50, FALSE) == WSA_WAIT_TIMEOUT);
    send(c, "ping", 4, 0);
    CHECK(WSAWaitForMultipleEvents(1, &ev, FALSE, 5000, FALSE) == WSA_WAIT_EVENT_0 && !WSAEnumNetworkEvents(a, ev, &ne) && (ne.lNetworkEvents & FD_READ) && !ne.iErrorCode[FD_READ_BIT]);
    CHECK(recv(a, buf, 2, MSG_PEEK) == 2 && recv(a, buf, 64, MSG_PEEK) == 4);
    CHECK(recv(a, buf, 64, 0) == 4);
    CHECK(recv(a, buf, 64, MSG_PEEK) == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
    CHECK(recv(a, buf, 64, 0) == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
    WSAEventSelect(a, NULL, 0);
    WSAPOLLFD pf[2] = { { c, POLLIN | POLLOUT, 0 }, { a, POLLIN, 0 } };
    CHECK(WSAPoll(pf, 2, 1000) == 1 && pf[0].revents == POLLWRNORM && !pf[1].revents);
    /* a child sends on our socket */
    char cmd[MAX_PATH + 40], self[MAX_PATH];
    GetModuleFileNameA(NULL, self, MAX_PATH);
    snprintf(cmd, sizeof cmd, "\"%s\" %llu", self, (unsigned long long)c);
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    CHECK(CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi) && WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0);
    CHECK(GetExitCodeProcess(pi.hProcess, &n) && n == 3);
    CHECK(WSAPoll(pf, 2, 5000) == 2 && (pf[1].revents & POLLRDNORM) && recv(a, buf, 64, 0) == 14 && !memcmp(buf, "from the child", 14));
    closesocket(c);
    CHECK(WSAPoll(pf + 1, 1, 5000) == 1 && (pf[1].revents & (POLLHUP | POLLRDNORM)));
    CHECK(send(c, "x", 1, 0) == SOCKET_ERROR && WSAGetLastError() == WSAENOTSOCK);
    /* nobody listens there */
    closesocket(l);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&sin, sizeof sin) == SOCKET_ERROR && WSAGetLastError() == WSAECONNREFUSED);
    int len = 0;
    CHECK(WSAEnumProtocolsW(NULL, NULL, (DWORD *)&len) == SOCKET_ERROR && WSAGetLastError() == WSAENOBUFS && len > 0);
    /* datagrams: a look, also overlapped, does not take them */
    SOCKET u = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
    struct sockaddr_in us = { .sin_family = AF_INET };
    us.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int ul = sizeof us;
    CHECK(!bind(u, (struct sockaddr *)&us, ul) && !getsockname(u, (struct sockaddr *)&us, &ul));
    CHECK(sendto(u, "one", 3, 0, (struct sockaddr *)&us, ul) == 3 && sendto(u, "three", 5, 0, (struct sockaddr *)&us, ul) == 5);
    char ub[16];
    WSABUF wb = { sizeof ub, ub };
    WSAOVERLAPPED uo = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
    DWORD un = 0, uf = MSG_PEEK;
    CHECK(recvfrom(u, ub, sizeof ub, MSG_PEEK, NULL, NULL) == 3);
    CHECK(!WSARecv(u, &wb, 1, NULL, &uf, &uo, NULL) || WSAGetLastError() == WSA_IO_PENDING);
    uf = 0;
    CHECK(WSAGetOverlappedResult(u, &uo, &un, TRUE, &uf) && un == 3 && !memcmp(ub, "one", 3));
    CHECK(recvfrom(u, ub, sizeof ub, 0, NULL, NULL) == 3 && recvfrom(u, ub, sizeof ub, 0, NULL, NULL) == 5 && !memcmp(ub, "three", 5));
    /* the flags variable may change while a receive waits: it was read at the call, and is not written later */
    ResetEvent(uo.hEvent);
    uf = 0;
    CHECK(WSARecv(u, &wb, 1, NULL, &uf, &uo, NULL) == SOCKET_ERROR && WSAGetLastError() == WSA_IO_PENDING);
    uf = 0xFFFFFFFF;
    sendto(u, "x", 1, 0, (struct sockaddr *)&us, ul);
    CHECK(WaitForSingleObject(uo.hEvent, 5000) == WAIT_OBJECT_0 && uf == 0xFFFFFFFF);
    u_long nb = 1, left = 1;
    ioctlsocket(u, FIONBIO, &nb);
    CHECK(recvfrom(u, ub, sizeof ub, 0, NULL, NULL) == SOCKET_ERROR && !ioctlsocket(u, FIONREAD, &left) && !left);
    closesocket(u);
    DONE("sockaio");
}
