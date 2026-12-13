/* The listening socket and the client connections (server.c). */
#ifndef PA_SERVER_H
#define PA_SERVER_H

#include <poll.h>

#ifndef PORTALS_AUDIO_VERSION
#define PORTALS_AUDIO_VERSION "0.1.0"
#endif

int server_listen(const char *path);
int server_pollfds(struct pollfd *pfd, int max);
void server_dispatch(struct pollfd *pfd, int n);
void server_flush(void);
void server_close(const char *path);

#endif
