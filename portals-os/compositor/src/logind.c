/*
 * systemd-logind over D-Bus (sd-bus from libsystemd):
 *   - Session.Lock ("loginctl lock-session", KDE/GNOME tools) locks,
 *     Session.Unlock ends a lock only when no lock screen is running
 *     (see lock.c);
 *   - Manager.PrepareForSleep: a "delay" sleep inhibitor lets us lock and
 *     cover the screens before the machine suspends;
 *   - SetLockedHint / SetIdleHint keep logind (and tools that ask it) informed.
 *
 * Without logind (or built without libsystemd) all of this is skipped.
 *
 * Tests: PORTALS_COMPOSITOR_LOGIND_BUS=session uses the session bus instead
 * and PORTALS_COMPOSITOR_LOGIND_SESSION names the session object, so signals
 * can be sent with gdbus emit.
 */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include "server.h"

#if HAVE_LOGIND
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>

#define LOGIND "org.freedesktop.login1"
#define LOGIND_PATH "/org/freedesktop/login1"

static void drain(struct pc_server *server)
{
	sd_bus *bus = server->bus;
	while (bus && sd_bus_process(bus, NULL) > 0) {
	}
	if (bus) {
		sd_bus_flush(bus);
	}
}

static int bus_readable(int fd, uint32_t mask, void *data)
{
	struct pc_server *server = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		wlr_log(WLR_ERROR, "lost the D-Bus connection to logind");
		wl_event_source_remove(server->bus_source);
		server->bus_source = NULL;
		return 0;
	}
	drain(server);
	return 0;
}

void pc_logind_release_sleep(struct pc_server *server)
{
	if (server->sleep_release_timer) {
		wl_event_source_remove(server->sleep_release_timer);
		server->sleep_release_timer = NULL;
	}
	if (server->sleep_inhibit_fd >= 0) {
		close(server->sleep_inhibit_fd);
		server->sleep_inhibit_fd = -1;
		wlr_log(WLR_INFO, "locked; suspend may go on");
	}
}

static int inhibit_reply(sd_bus_message *m, void *data, sd_bus_error *err)
{
	struct pc_server *server = data;
	if (sd_bus_message_is_method_error(m, NULL)) {
		wlr_log(WLR_ERROR, "logind: no sleep inhibitor: %s",
			sd_bus_message_get_error(m)->message);
		return 0;
	}
	int fd;
	if (sd_bus_message_read(m, "h", &fd) >= 0) {
		if (server->sleep_inhibit_fd >= 0) {
			close(server->sleep_inhibit_fd);
		}
		server->sleep_inhibit_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	}
	return 0;
}

void pc_logind_take_sleep_inhibitor(struct pc_server *server)
{
	if (!server->bus || !server->config.lock_before_sleep || server->sleep_inhibit_fd >= 0) {
		return;
	}
	sd_bus_call_method_async(server->bus, NULL, LOGIND, LOGIND_PATH,
		LOGIND ".Manager", "Inhibit", inhibit_reply, server, "ssss",
		"sleep", "Portals", "Lock the screen before suspend", "delay");
	sd_bus_flush(server->bus);
}

static int sleep_timeout(void *data)
{
	struct pc_server *server = data;
	pc_logind_release_sleep(server);
	return 0;
}

static int on_prepare_for_sleep(sd_bus_message *m, void *data, sd_bus_error *err)
{
	struct pc_server *server = data;
	int going = 0;
	if (sd_bus_message_read(m, "b", &going) < 0) {
		return 0;
	}
	if (going) {
		wlr_log(WLR_INFO, "logind: about to suspend");
		if (server->config.lock_before_sleep) {
			pc_lock_before_sleep(server);
			if (server->sleep_inhibit_fd >= 0 && !server->sleep_release_timer) {
				/* never hold the suspend up for long */
				server->sleep_release_timer =
					wl_event_loop_add_timer(server->loop, sleep_timeout, server);
				wl_event_source_timer_update(server->sleep_release_timer, 2000);
			}
		} else {
			pc_logind_release_sleep(server);
		}
	} else {
		wlr_log(WLR_INFO, "logind: resumed");
		pc_activity(server);
		pc_logind_take_sleep_inhibitor(server);
	}
	return 0;
}

static int on_lock(sd_bus_message *m, void *data, sd_bus_error *err)
{
	pc_lock_now(data, "loginctl lock-session");
	return 0;
}

static int on_unlock(sd_bus_message *m, void *data, sd_bus_error *err)
{
	pc_lock_force_unlock(data);
	return 0;
}

static void hint(struct pc_server *server, const char *method, bool on)
{
	if (!server->bus || !server->session_path) {
		return;
	}
	sd_bus_call_method_async(server->bus, NULL, LOGIND, server->session_path,
		LOGIND ".Session", method, NULL, NULL, "b", (int)on);
	sd_bus_flush(server->bus);
}

void pc_logind_set_locked_hint(struct pc_server *server, bool locked)
{
	hint(server, "SetLockedHint", locked);
}

void pc_logind_set_idle_hint(struct pc_server *server, bool idle)
{
	hint(server, "SetIdleHint", idle);
}

void pc_logind_init(struct pc_server *server)
{
	server->sleep_inhibit_fd = -1;
	sd_bus *bus = NULL;
	const char *test_bus = getenv("PORTALS_COMPOSITOR_LOGIND_BUS");
	bool test = test_bus && !strcmp(test_bus, "session");
	int r = test ? sd_bus_open_user(&bus) : sd_bus_open_system(&bus);
	if (r < 0) {
		wlr_log(WLR_INFO, "no D-Bus system bus: logind lock/suspend signals off");
		return;
	}
	char *path = NULL;
	if (test) {
		const char *p = getenv("PORTALS_COMPOSITOR_LOGIND_SESSION");
		path = strdup(p && *p ? p : LOGIND_PATH "/session/test");
	} else {
		char *id = NULL;
		const char *env = getenv("XDG_SESSION_ID");
		if (env && *env) {
			id = strdup(env);
		} else if (sd_pid_get_session(0, &id) < 0) {
			id = NULL;
		}
		if (id) {
			sd_bus_message *reply = NULL;
			sd_bus_error error = SD_BUS_ERROR_NULL;
			if (sd_bus_call_method(bus, LOGIND, LOGIND_PATH, LOGIND ".Manager",
					"GetSession", &error, &reply, "s", id) >= 0) {
				const char *p;
				if (sd_bus_message_read(reply, "o", &p) >= 0) {
					path = strdup(p);
				}
			} else {
				wlr_log(WLR_INFO, "logind does not know session %s: %s", id,
					error.message);
			}
			sd_bus_error_free(&error);
			sd_bus_message_unref(reply);
			free(id);
		}
	}
	const char *sender = test ? NULL : LOGIND;
	if (path) {
		sd_bus_match_signal(bus, NULL, sender, path, LOGIND ".Session", "Lock",
			on_lock, server);
		sd_bus_match_signal(bus, NULL, sender, path, LOGIND ".Session", "Unlock",
			on_unlock, server);
	}
	sd_bus_match_signal(bus, NULL, sender, LOGIND_PATH, LOGIND ".Manager",
		"PrepareForSleep", on_prepare_for_sleep, server);
	server->bus = bus;
	server->session_path = path;
	server->bus_source = wl_event_loop_add_fd(server->loop, sd_bus_get_fd(bus),
		WL_EVENT_READABLE, bus_readable, server);
	pc_logind_take_sleep_inhibitor(server);
	pc_logind_set_locked_hint(server, false);
	drain(server);
	wlr_log(WLR_INFO, "logind: listening for Lock/Unlock on %s", path ? path : "(none)");
}

void pc_logind_finish(struct pc_server *server)
{
	pc_logind_release_sleep(server);
	if (server->bus_source) {
		wl_event_source_remove(server->bus_source);
		server->bus_source = NULL;
	}
	if (server->bus) {
		sd_bus_flush_close_unref(server->bus);
		server->bus = NULL;
	}
	free(server->session_path);
	server->session_path = NULL;
}

#else /* no libsystemd */

void pc_logind_init(struct pc_server *server)
{
	server->sleep_inhibit_fd = -1;
}
void pc_logind_finish(struct pc_server *server) {}
void pc_logind_set_locked_hint(struct pc_server *server, bool locked) {}
void pc_logind_set_idle_hint(struct pc_server *server, bool idle) {}
void pc_logind_release_sleep(struct pc_server *server) {}
void pc_logind_take_sleep_inhibitor(struct pc_server *server) {}

#endif
