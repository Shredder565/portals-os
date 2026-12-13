/* portals-audiod: the Portals sound service.
 *
 *   portals-audiod [options]
 *     --socket PATH        (default $XDG_RUNTIME_DIR/pulse/native)
 *     --backend alsa|file|null
 *     --sink-file F.wav    backend=file: the output is written here
 *     --source SPEC        backend=file: sine:HZ or a WAV file as the input
 *     --alsa-device PCM    use just this ALSA device (no scanning)
 *     --rate HZ --channels N --latency-ms MS --periods N --idle-suspend-ms MS
 *     --state FILE         (default $XDG_STATE_HOME/portals-audio/state)
 *     --realtime           ask for SCHED_FIFO (needs an rtprio limit)
 *     -v | -vv | --version
 * Settings also come from /etc/portals/audio.conf and
 * ~/.config/portals/audio.conf (key = value, the option names without --). */
#include "core.h"
#include "server.h"

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <unistd.h>

#define MAX_POLL 512

static bool want_rt;

static bool set_opt(const char *key, const char *val)
{
	config *c = &C.cfg;
	if (!val)
		return false;
	if (!strcmp(key, "socket")) c->socket_path = xstrdup(val);
	else if (!strcmp(key, "backend")) c->backend = xstrdup(val);
	else if (!strcmp(key, "sink-file")) c->sink_file = xstrdup(val);
	else if (!strcmp(key, "source")) c->source_spec = xstrdup(val);
	else if (!strcmp(key, "alsa-device")) c->alsa_device = *val ? xstrdup(val) : NULL;
	else if (!strcmp(key, "rate")) c->rate = (unsigned)atoi(val);
	else if (!strcmp(key, "channels")) c->channels = (unsigned)atoi(val);
	else if (!strcmp(key, "latency-ms")) c->latency_ms = (unsigned)atoi(val);
	else if (!strcmp(key, "periods")) c->periods = (unsigned)atoi(val);
	else if (!strcmp(key, "idle-suspend-ms")) c->idle_suspend_ms = (unsigned)atoi(val);
	else if (!strcmp(key, "state")) c->state_path = xstrdup(val);
	else if (!strcmp(key, "realtime")) want_rt = !strcmp(val, "yes") || !strcmp(val, "1") || !strcmp(val, "true");
	else return false;
	return true;
}

static void read_conf(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *s = line;
		while (*s == ' ' || *s == '\t')
			s++;
		if (*s == '#' || *s == ';' || *s == '\n' || !*s)
			continue;
		char *eq = strchr(s, '=');
		if (!eq)
			continue;
		*eq = 0;
		char *k = s, *v = eq + 1, *e = k + strlen(k);
		while (e > k && (e[-1] == ' ' || e[-1] == '\t'))
			*--e = 0;
		while (*v == ' ' || *v == '\t')
			v++;
		e = v + strlen(v);
		while (e > v && (e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r'))
			*--e = 0;
		for (char *p = k; *p; p++)
			if (*p == '_')
				*p = '-';
		if (!set_opt(k, v))
			LOG_E("%s: unknown setting %s", path, k);
	}
	fclose(f);
}

static void defaults(void)
{
	config *c = &C.cfg;
	c->rate = 48000;
	c->channels = 2;
	c->latency_ms = 30;
	c->periods = 3;
	c->idle_suspend_ms = 5000;
	c->backend = "alsa";
	read_conf("/etc/portals/audio.conf");
	const char *home = getenv("HOME"), *xch = getenv("XDG_CONFIG_HOME");
	char p[1024];
	if (xch && *xch)
		snprintf(p, sizeof(p), "%s/portals/audio.conf", xch);
	else
		snprintf(p, sizeof(p), "%s/.config/portals/audio.conf", home ? home : "/");
	read_conf(p);
}

static void finish_config(void)
{
	config *c = &C.cfg;
	const char *rt = getenv("XDG_RUNTIME_DIR"), *home = getenv("HOME"), *xsh = getenv("XDG_STATE_HOME");
	char p[1024];
	if (!c->socket_path) {
		if (!rt || !*rt) {
			snprintf(p, sizeof(p), "/run/user/%u", (unsigned)getuid());
			rt = p;
		}
		char sp[1100];
		snprintf(sp, sizeof(sp), "%s/pulse/native", rt);
		c->socket_path = xstrdup(sp);
	}
	if (!c->state_path) {
		if (xsh && *xsh)
			snprintf(p, sizeof(p), "%s/portals-audio/state", xsh);
		else
			snprintf(p, sizeof(p), "%s/.local/state/portals-audio/state", home ? home : "/tmp");
		c->state_path = xstrdup(p);
	}
	if (c->rate < 8000 || c->rate > 384000)
		c->rate = 48000;
	if (c->channels < 1 || c->channels > 8)
		c->channels = 2;
	if (c->latency_ms < 4 || c->latency_ms > 2000)
		c->latency_ms = 30;
	if (c->periods < 2 || c->periods > 16)
		c->periods = 3;
}

static void go_realtime(void)
{
	/* a little priority is always welcome (allowed by RLIMIT_NICE only) */
	setpriority(PRIO_PROCESS, 0, -11);
	if (!want_rt)
		return;
	struct rlimit rl = {200000, 400000};   /* us of CPU without sleeping: a runaway guard */
	setrlimit(RLIMIT_RTTIME, &rl);
	struct sched_param sp = {.sched_priority = 5};
	if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) == 0)
		LOG_I("running with realtime priority");
	else
		LOG_I("no realtime priority: %s", strerror(errno));
}

int main(int argc, char **argv)
{
	defaults();
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "-v")) {
			log_level = 2;
		} else if (!strcmp(a, "-q")) {
			log_level = 0;
		} else if (!strcmp(a, "--version")) {
			printf("portals-audiod %s\n", PORTALS_AUDIO_VERSION);
			return 0;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			printf("usage: portals-audiod [--backend alsa|file|null] [--socket PATH]\n"
			       "  [--sink-file F.wav] [--source sine:HZ|F.wav] [--alsa-device PCM]\n"
			       "  [--rate HZ] [--channels N] [--latency-ms MS] [--periods N]\n"
			       "  [--idle-suspend-ms MS] [--state FILE] [--realtime] [-v] [--version]\n");
			return 0;
		} else if (!strcmp(a, "--realtime")) {
			want_rt = true;
		} else if (!strncmp(a, "--", 2) && i + 1 < argc && set_opt(a + 2, argv[i + 1])) {
			i++;
		} else {
			fprintf(stderr, "portals-audiod: unknown option %s (see --help)\n", a);
			return 2;
		}
	}
	finish_config();
	if (!strcmp(C.cfg.backend, "file") && !C.cfg.sink_file) {
		fprintf(stderr, "portals-audiod: --backend file needs --sink-file\n");
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGHUP);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

	if (server_listen(C.cfg.socket_path) < 0)
		return 1;
	go_realtime();
	core_init();
	LOG_I("portals-audiod %s ready: %u Hz, %u ms device buffer", PORTALS_AUDIO_VERSION,
	      C.cfg.rate, C.cfg.latency_ms);

	static struct pollfd pfd[MAX_POLL];
	for (;;) {
		int n = 0;
		pfd[n++] = (struct pollfd){.fd = sfd, .events = POLLIN};
		int dev_base = n;
		n += core_pollfds(pfd + n, MAX_POLL / 2);
		int card_base = n, ncard = cards_pollfds(pfd + n, 64);
		n += ncard;
		int srv_base = n, nsrv = server_pollfds(pfd + n, MAX_POLL - n);
		n += nsrv;
		int r = poll(pfd, (nfds_t)n, core_timeout());
		if (r < 0 && errno != EINTR) {
			LOG_E("poll: %s", strerror(errno));
			break;
		}
		if (r > 0 && pfd[0].revents) {
			struct signalfd_siginfo si;
			if (read(sfd, &si, sizeof(si)) == sizeof(si) && si.ssi_signo != SIGHUP)
				break;
		}
		if (r > 0) {
			core_dispatch(pfd + dev_base);        /* audio first */
			cards_dispatch(pfd + card_base, ncard);
			server_dispatch(pfd + srv_base, nsrv);
		}
		core_tick();
		server_flush();
	}
	LOG_I("stopping");
	server_close(C.cfg.socket_path);
	core_shutdown();
	return 0;
}
