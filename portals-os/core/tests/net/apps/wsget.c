/*
 * wsget.c - a plain Winsock program (mingw-w64, -lws2_32): resolves a name
 * with getaddrinfo (AF_UNSPEC: IPv4 and IPv6, in the order the system
 * prefers), tries the addresses until one connects (non-blocking connect +
 * select), fetches a file over HTTP with blocking recv and checks its
 * CRC-32. Prints the address with inet_ntop, getnameinfo and
 * WSAAddressToStringA.
 *   wsget <host> <port> <path> <expected crc32 hex>
 * Prints "RESULT wsget OK bytes=N crc=X family=AF_INET6 addr=..." or
 * "RESULT wsget FAIL ...".
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, int n)
{
    crc = ~crc & 0xFFFFFFFFul;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1)));
    }
    return ~crc & 0xFFFFFFFFul;
}

int main(int argc, char **argv)
{
    if (argc < 5) { printf("usage: wsget host port path crc\n"); return 2; }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { printf("RESULT wsget FAIL WSAStartup\n"); return 1; }
    printf("Winsock: %s\n", wsa.szDescription);

    struct addrinfo hints = { 0 }, *list, *ai;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int r = getaddrinfo(argv[1], argv[2], &hints, &list);
    if (r) { printf("RESULT wsget FAIL getaddrinfo %d\n", r); return 1; }

    SOCKET s = INVALID_SOCKET;
    char text[INET6_ADDRSTRLEN] = "?", ni[NI_MAXHOST] = "?", full[80] = "?";
    int family = 0;
    for (ai = list; ai && s == INVALID_SOCKET; ai = ai->ai_next) {
        void *a = ai->ai_family == AF_INET6 ? (void *)&((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr
                                            : (void *)&((struct sockaddr_in *)ai->ai_addr)->sin_addr;
        inet_ntop(ai->ai_family, a, text, sizeof text);
        getnameinfo(ai->ai_addr, (int)ai->ai_addrlen, ni, sizeof ni, NULL, 0, NI_NUMERICHOST);
        DWORD flen = sizeof full;
        WSAAddressToStringA(ai->ai_addr, (DWORD)ai->ai_addrlen, NULL, full, &flen);
        printf("%s -> %s (%s, getnameinfo %s, WSAAddressToString %s)\n", argv[1], text,
               ai->ai_family == AF_INET6 ? "AF_INET6" : "AF_INET", ni, full);
        s = socket(ai->ai_family, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) continue;
        u_long on = 1;
        ioctlsocket(s, FIONBIO, &on);
        r = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        if (r == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) { closesocket(s); s = INVALID_SOCKET; continue; }
        fd_set wr;
        FD_ZERO(&wr);
        FD_SET(s, &wr);
        struct timeval tv = { 5, 0 };
        if (select(0, NULL, &wr, NULL, &tv) != 1 || !FD_ISSET(s, &wr)) { closesocket(s); s = INVALID_SOCKET; continue; }
        on = 0;
        ioctlsocket(s, FIONBIO, &on);
        family = ai->ai_family;
    }
    freeaddrinfo(list);
    if (s == INVALID_SOCKET) { printf("RESULT wsget FAIL connect %d\n", WSAGetLastError()); return 1; }

    struct sockaddr_storage me;
    int mlen = sizeof me;
    char mine[INET6_ADDRSTRLEN] = "?";
    if (!getsockname(s, (struct sockaddr *)&me, &mlen))
        getnameinfo((struct sockaddr *)&me, mlen, mine, sizeof mine, NULL, 0, NI_NUMERICHOST);
    printf("connected from %s\n", mine);

    char req[300];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s%s%s\r\n\r\n", argv[3],
                     strchr(argv[1], ':') ? "[" : "", argv[1], strchr(argv[1], ':') ? "]" : "");
    if (send(s, req, n, 0) != n) { printf("RESULT wsget FAIL send %d\n", WSAGetLastError()); return 1; }

    static char buf[16384];
    unsigned long crc = 0, bytes = 0;
    int in_body = 0, nl = 0;
    while ((n = recv(s, buf, sizeof buf, 0)) > 0) {
        int i = 0;
        for (; !in_body && i < n; i++) {                 /* skip the headers */
            nl = buf[i] == '\n' ? nl + 1 : (buf[i] == '\r' ? nl : 0);
            if (nl == 2) in_body = 1;
        }
        crc = crc32_update(crc, (unsigned char *)buf + i, n - i);
        bytes += (unsigned long)(n - i);
    }
    closesocket(s);
    WSACleanup();
    unsigned long want = strtoul(argv[4], NULL, 16);
    printf("RESULT wsget %s bytes=%lu crc=%08lx family=%s addr=%s\n", crc == want && bytes ? "OK" : "FAIL", bytes, crc,
           family == AF_INET6 ? "AF_INET6" : "AF_INET", text);
    return crc == want ? 0 : 1;
}
