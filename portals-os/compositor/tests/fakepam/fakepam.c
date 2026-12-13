/*
 * A fake libpam for testing portals-lock's real PAM code (lockscreen/auth.c)
 * without touching the system's PAM. Same functions and symbol version as
 * libpam.so.0; the dynamic linker picks it up through LD_LIBRARY_PATH.
 *
 *   PORTALS_FAKEPAM_PASSWORD   the right password (default "secret")
 *   PORTALS_FAKEPAM_LOG        file to append one line per call to
 *
 * pam_authenticate asks the application's conversation function for the
 * password (PAM_PROMPT_ECHO_OFF), like pam_unix, and on a wrong one also
 * sends an error message.
 */
#define _GNU_SOURCE
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct pam_handle {
	char service[64], user[64];
	struct pam_conv conv;
};

static void logf_(const char *fmt, const char *a, const char *b)
{
	const char *path = getenv("PORTALS_FAKEPAM_LOG");
	if (!path) {
		return;
	}
	FILE *f = fopen(path, "a");
	if (f) {
		fprintf(f, fmt, a, b);
		fputc('\n', f);
		fclose(f);
	}
}

int pam_start(const char *service, const char *user, const struct pam_conv *conv,
		pam_handle_t **pamh)
{
	struct pam_handle *h = calloc(1, sizeof(*h));
	if (!h) {
		return PAM_BUF_ERR;
	}
	snprintf(h->service, sizeof(h->service), "%s", service);
	snprintf(h->user, sizeof(h->user), "%s", user ? user : "");
	h->conv = *conv;
	*pamh = h;
	logf_("start service=%s user=%s", h->service, h->user);
	return PAM_SUCCESS;
}

int pam_end(pam_handle_t *h, int status)
{
	free(h);
	return PAM_SUCCESS;
}

static int say(pam_handle_t *h, int style, const char *text, char **answer)
{
	struct pam_message m = { style, text };
	const struct pam_message *mp = &m;
	struct pam_response *r = NULL;
	int rc = h->conv.conv(1, &mp, &r, h->conv.appdata_ptr);
	if (rc != PAM_SUCCESS) {
		return rc;
	}
	if (r) {
		if (answer) {
			*answer = r[0].resp;
		} else {
			free(r[0].resp);
		}
		free(r);
	}
	return PAM_SUCCESS;
}

int pam_authenticate(pam_handle_t *h, int flags)
{
	char *pw = NULL;
	int rc = say(h, PAM_PROMPT_ECHO_OFF, "Password: ", &pw);
	if (rc != PAM_SUCCESS) {
		return rc;
	}
	const char *want = getenv("PORTALS_FAKEPAM_PASSWORD");
	if (!want) {
		want = "secret";
	}
	int ok = pw && !strcmp(pw, want);
	if (pw) {
		explicit_bzero(pw, strlen(pw));
		free(pw);
	}
	logf_("authenticate user=%s result=%s", h->user, ok ? "ok" : "fail");
	if (!ok) {
		say(h, PAM_ERROR_MSG, "Authentication failure", NULL);
		return PAM_AUTH_ERR;
	}
	return PAM_SUCCESS;
}

int pam_setcred(pam_handle_t *h, int flags)
{
	logf_("setcred user=%s%s", h->user, "");
	return PAM_SUCCESS;
}

int pam_acct_mgmt(pam_handle_t *h, int flags)
{
	return PAM_SUCCESS;
}

const char *pam_strerror(pam_handle_t *h, int errnum)
{
	return errnum == PAM_AUTH_ERR ? "Authentication failure" : "fake PAM error";
}

int pam_set_item(pam_handle_t *h, int type, const void *item)
{
	return PAM_SUCCESS;
}

int pam_get_item(const pam_handle_t *h, int type, const void **item)
{
	*item = NULL;
	return PAM_SUCCESS;
}
