/* Password check for portals-lock: PAM (service "portals-lock") in a child
 * process, so the screen keeps drawing while PAM takes its time. */
#ifndef PORTALS_LOCK_AUTH_H
#define PORTALS_LOCK_AUTH_H

#include <stddef.h>
#include <sys/types.h>

#define PL_PAM_SERVICE "portals-lock"

/* Starts checking; returns a file descriptor that becomes readable with the
 * result, or -1. The caller wipes its copy of the password afterwards. */
int pl_auth_start(const char *user, const char *password, pid_t *pid);

/* Reads the result: 1 = right password, 0 = wrong, -1 = error. A message
 * from PAM (if any) goes into msg. Closes fd and reaps the child. */
int pl_auth_finish(int fd, pid_t pid, char *msg, size_t len);

#endif
