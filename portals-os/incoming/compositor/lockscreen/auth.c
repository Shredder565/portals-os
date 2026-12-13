/*
 * Password check through PAM, service "portals-lock" (/etc/pam.d/portals-lock,
 * normally "@include common-auth"). It runs in a child process: pam_unix
 * waits about 2 seconds after a wrong password, and the lock screen should
 * keep drawing meanwhile. The child sends back one status byte and PAM's
 * last message (if any) through a pipe.
 *
 * Built with tests (-Dtests=true), PORTALS_LOCK_TEST_PASSWORD replaces PAM
 * with a plain comparison. The real PAM path is tested against a fake libpam
 * (tests/fakepam), which the dynamic linker loads instead of the real one.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "auth.h"

struct conv_data {
	const char *password;
	char message[256];
};

static int conv(int n, const struct pam_message **msg, struct pam_response **resp,
		void *data)
{
	struct conv_data *cd = data;
	if (n <= 0 || n > PAM_MAX_NUM_MSG) {
		return PAM_CONV_ERR;
	}
	struct pam_response *r = calloc(n, sizeof(*r));
	if (!r) {
		return PAM_BUF_ERR;
	}
	for (int i = 0; i < n; i++) {
		switch (msg[i]->msg_style) {
		case PAM_PROMPT_ECHO_OFF:
		case PAM_PROMPT_ECHO_ON:
			r[i].resp = strdup(cd->password);
			if (!r[i].resp) {
				goto fail;
			}
			break;
		case PAM_ERROR_MSG:
		case PAM_TEXT_INFO:
			snprintf(cd->message, sizeof(cd->message), "%s", msg[i]->msg);
			break;
		default:
			goto fail;
		}
	}
	*resp = r;
	return PAM_SUCCESS;
fail:
	for (int i = 0; i < n; i++) {
		if (r[i].resp) {
			explicit_bzero(r[i].resp, strlen(r[i].resp));
			free(r[i].resp);
		}
	}
	free(r);
	return PAM_CONV_ERR;
}

static int check(const char *user, const char *password, char *message, size_t len)
{
#ifdef PL_TESTS
	const char *test = getenv("PORTALS_LOCK_TEST_PASSWORD");
	if (test) {
		sleep(strcmp(password, test) ? 1 : 0);
		return !strcmp(password, test);
	}
#endif
	struct conv_data cd = { .password = password };
	struct pam_conv pc = { conv, &cd };
	pam_handle_t *h = NULL;
	int rc = pam_start(PL_PAM_SERVICE, user, &pc, &h);
	if (rc != PAM_SUCCESS) {
		snprintf(message, len, "PAM: %s", pam_strerror(h, rc));
		return -1;
	}
	rc = pam_authenticate(h, 0);
	int result = rc == PAM_SUCCESS ? 1 : (rc == PAM_AUTH_ERR || rc == PAM_USER_UNKNOWN ||
		rc == PAM_MAXTRIES || rc == PAM_CRED_INSUFFICIENT) ? 0 : -1;
	if (result == 1) {
		/* renew Kerberos tickets and the like, as other lock screens do */
		pam_setcred(h, PAM_REFRESH_CRED);
	} else if (result < 0 && !cd.message[0]) {
		snprintf(cd.message, sizeof(cd.message), "%s", pam_strerror(h, rc));
	}
	pam_end(h, rc);
	snprintf(message, len, "%s", cd.message);
	return result;
}

int pl_auth_start(const char *user, const char *password, pid_t *pid)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0) {
		return -1;
	}
	pid_t child = fork();
	if (child < 0) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (child == 0) {
		close(p[0]);
		signal(SIGPIPE, SIG_IGN);
		char message[256] = "";
		int r = check(user, password, message, sizeof(message));
		char out[1 + sizeof(message)];
		out[0] = r == 1 ? 'y' : r == 0 ? 'n' : 'e';
		size_t n = strlen(message);
		memcpy(out + 1, message, n);
		if (write(p[1], out, 1 + n) < 0) {
			_exit(2);
		}
		_exit(0);
	}
	close(p[1]);
	*pid = child;
	return p[0];
}

int pl_auth_finish(int fd, pid_t pid, char *msg, size_t len)
{
	char buf[300];
	ssize_t n;
	do {
		n = read(fd, buf, sizeof(buf) - 1);
	} while (n < 0 && errno == EINTR);
	close(fd);
	waitpid(pid, NULL, 0);
	if (msg && len) {
		msg[0] = '\0';
	}
	if (n <= 0) {
		return -1;
	}
	buf[n] = '\0';
	if (msg && len) {
		snprintf(msg, len, "%s", buf + 1);
	}
	return buf[0] == 'y' ? 1 : buf[0] == 'n' ? 0 : -1;
}
