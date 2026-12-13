/*
 * wsget.c - a plain Winsock program (mingw-w64, -lws2_32): resolves a name
 * with getaddrinfo, fetches a file over HTTP with a non-blocking connect +
 * select, then blocking recv, and checks its CRC-32.
 *   wsget <host> <port> <path> <expected crc32 hex>
 * Prints "RESULT wsget OK bytes=N crc=X" or "RESULT wsget FAIL ...".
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

    struct addrinfo hints = { 0 }, *ai;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int r = getaddrinfo(argv[1], argv[2], &hints, &ai);
    if (r) { printf("RESULT wsget FAIL getaddrinfo %d\n", r); return 1; }
    struct sockaddr_in *sin = (struct sockaddr_in *)ai->ai_addr;
    printf("%s -> %s:%u\n", argv[1], inet_ntoa(sin->sin_addr), ntohs(sin->sin_port));

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    r = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
    if (r == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) { printf("RESULT wsget FAIL connect %d\n", WSAGetLastError()); return 1; }
    fd_set wr;
    FD_ZERO(&wr);
    FD_SET(s, &wr);
    struct timeval tv = { 5, 0 };
    if (select(0, NULL, &wr, NULL, &tv) != 1 || !FD_ISSET(s, &wr)) { printf("RESULT wsget FAIL select\n"); return 1; }
    on = 0;
    ioctlsocket(s, FIONBIO, &on);
    freeaddrinfo(ai);

    char req[256];
    int n = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", argv[3], argv[1]);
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
    printf("RESULT wsget %s bytes=%lu crc=%08lx\n", crc == want && bytes ? "OK" : "FAIL", bytes, crc);
    return crc == want ? 0 : 1;
}
