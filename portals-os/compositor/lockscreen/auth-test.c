/* pc-lock-auth-test USER: checks the password on stdin with portals-lock's
 * PAM code (auth.c) and prints "ok", "wrong" or "error: MESSAGE". Tests
 * only; run it with the fake libpam (tests/fakepam) on LD_LIBRARY_PATH. */
#include <stdio.h>
#include <string.h>
#include "auth.h"

int main(int argc, char **argv)
{
	char pw[256] = "";
	if (argc != 2 || !fgets(pw, sizeof(pw), stdin)) {
		fprintf(stderr, "usage: echo PASSWORD | pc-lock-auth-test USER\n");
		return 2;
	}
	pw[strcspn(pw, "\n")] = '\0';
	pid_t pid;
	int fd = pl_auth_start(argv[1], pw, &pid);
	if (fd < 0) {
		printf("error: no child\n");
		return 1;
	}
	char msg[256];
	int r = pl_auth_finish(fd, pid, msg, sizeof(msg));
	if (r == 1) {
		printf("ok\n");
	} else if (r == 0) {
		printf("wrong%s%s\n", msg[0] ? ": " : "", msg);
	} else {
		printf("error: %s\n", msg);
	}
	return r == 1 ? 0 : 1;
}
