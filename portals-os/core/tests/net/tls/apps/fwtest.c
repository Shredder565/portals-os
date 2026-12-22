/*
 * fwtest.c - a Winsock server for the firewall test (mingw-w64, -lws2_32):
 *   fwtest PORT SECONDS
 * Listens on PORT (IPv4, any address), waits up to SECONDS for one client,
 * reads a line, answers "pong <line>". Prints "RESULT fwtest accepted from A"
 * or "RESULT fwtest timeout" (no connection got through).
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (argc < 3) { printf("usage: fwtest PORT SECONDS\n"); return 2; }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET; a.sin_port = htons((u_short)atoi(argv[1])); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4)) { printf("RESULT fwtest FAIL bind/listen %d\n", WSAGetLastError()); return 1; }
    printf("fwtest: listening on port %s\n", argv[1]);
    fd_set rd;
    FD_ZERO(&rd); FD_SET(l, &rd);
    struct timeval tv = { atoi(argv[2]), 0 };
    if (select(0, &rd, NULL, NULL, &tv) != 1) { printf("RESULT fwtest timeout\n"); closesocket(l); return 0; }
    struct sockaddr_in peer;
    int pl = sizeof peer;
    SOCKET c = accept(l, (struct sockaddr *)&peer, &pl);
    char line[200];
    int n = recv(c, line, sizeof line - 1, 0);
    if (n < 0) n = 0;
    line[n] = 0;
    char reply[256];
    int rl = snprintf(reply, sizeof reply, "pong %s", line);
    send(c, reply, rl, 0);
    char ip[64];
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
    printf("RESULT fwtest accepted from %s\n", ip);
    closesocket(c);
    closesocket(l);
    return 0;
}
