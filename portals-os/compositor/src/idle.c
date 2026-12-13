/*
 * Idle: turn the screens off after screen_off_after, lock after lock_after
 * (compositor.conf; Windows 11 defaults: 10 minutes). While locked, the
 * screens go off after locked_screen_off_after (1 minute). A program that
 * asks the screen to stay on (idle-inhibit: video players) holds both
 * timers while the desktop shows. Any key, click or pointer motion turns the
 * screens back on.
 *
 * Programs can watch idleness themselves with ext-idle-notify (wlroots
 * does that part) and turn screens off with wlr-output-power-management
 * (swayidle + wlopm style); both work next to our own timers.
 *
 * Input only stores a time stamp; one timer wakes up at the next deadline
 * and checks again, so busy input costs nothing extra.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <time.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "server.h"

long pc_mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------ screen power */

void pc_output_set_power(struct pc_output *out, bool on)
{
	if (!out->in_layout || out->dpms_off == !on) {
		return;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, on);
	if (on) {
		pc_output_gamma_state(out, &state);
	}
	if (!wlr_output_commit_state(out->wlr_output, &state)) {
		wlr_log(WLR_ERROR, "output %s: cannot turn it %s", out->wlr_output->name,
			on ? "on" : "off");
	} else {
		out->dpms_off = !on;
		wlr_log(WLR_INFO, "output %s: screen %s", out->wlr_output->name, on ? "on" : "off");
	}
	wlr_output_state_finish(&state);
	if (on) {
		wlr_output_schedule_frame(out->wlr_output);
	}
}

void pc_screens_power(struct pc_server *server, bool on)
{
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		pc_output_set_power(out, on);
	}
	server->screens_off = !on;
	pc_logind_set_idle_hint(server, !on);
}

static void power_set_mode(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, output_power_set_mode);
	struct wlr_output_power_v1_set_mode_event *ev = data;
	struct pc_output *out = pc_output_for_wlr(server, ev->output);
	if (out) {
		pc_output_set_power(out, ev->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	}
}

/* --------------------------------------------------------- the timer */

static bool held(struct pc_server *server)
{
	return server->idle_inhibitors > 0 && !server->locked;
}

static void arm(struct pc_server *server)
{
	long now = pc_mono_ms();
	long next = -1;
	const struct pc_config *c = &server->config;
	long base = server->last_activity_ms;
	if (!held(server)) {
		int off = server->locked ? c->locked_screen_off_secs : c->screen_off_secs;
		if (server->locked && server->locked_since_ms > base) {
			base = server->locked_since_ms;
		}
		if (off > 0 && !server->screens_off) {
			next = base + off * 1000L;
		}
		if (c->lock_secs > 0 && !server->locked) {
			long t = server->last_activity_ms + c->lock_secs * 1000L;
			if (next < 0 || t < next) {
				next = t;
			}
		}
	}
	if (next < 0) {
		wl_event_source_timer_update(server->idle_timer, 0);
		return;
	}
	long wait = next - now;
	wl_event_source_timer_update(server->idle_timer, wait < 1 ? 1 : (int)wait);
}

static int idle_timeout(void *data)
{
	struct pc_server *server = data;
	long now = pc_mono_ms();
	const struct pc_config *c = &server->config;
	if (!held(server)) {
		long idle = now - server->last_activity_ms;
		if (c->lock_secs > 0 && !server->locked && idle >= c->lock_secs * 1000L - 5) {
			pc_lock_now(server, "idle");
		}
		long base = server->last_activity_ms;
		if (server->locked && server->locked_since_ms > base) {
			base = server->locked_since_ms;
		}
		int off = server->locked ? c->locked_screen_off_secs : c->screen_off_secs;
		if (off > 0 && !server->screens_off && now - base >= off * 1000L - 5) {
			pc_screens_power(server, false);
		}
	}
	arm(server);
	return 0;
}

void pc_idle_activity(struct pc_server *server)
{
	server->last_activity_ms = pc_mono_ms();
	if (server->screens_off) {
		pc_screens_power(server, true);
		arm(server);
	}
}

void pc_idle_reset(struct pc_server *server)
{
	server->last_activity_ms = pc_mono_ms();
	arm(server);
}

/* -------------------------------------------------------- idle inhibit */

struct pc_inhibitor {
	struct wl_listener destroy;
	struct pc_server *server;
};

static void idle_inhibitor_destroy(struct wl_listener *l, void *data)
{
	struct pc_inhibitor *inh = wl_container_of(l, inh, destroy);
	struct pc_server *server = inh->server;
	server->idle_inhibitors--;
	wlr_idle_notifier_v1_set_inhibited(server->idle_notifier, server->idle_inhibitors > 0);
	wl_list_remove(&inh->destroy.link);
	free(inh);
	/* the video ended: count from now */
	pc_idle_reset(server);
}

/* A video player asks the screen to stay on. */
static void new_idle_inhibitor(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_idle_inhibitor);
	struct wlr_idle_inhibitor_v1 *wlr_inh = data;
	struct pc_inhibitor *inh = calloc(1, sizeof(*inh));
	inh->server = server;
	inh->destroy.notify = idle_inhibitor_destroy;
	wl_signal_add(&wlr_inh->events.destroy, &inh->destroy);
	server->idle_inhibitors++;
	wlr_idle_notifier_v1_set_inhibited(server->idle_notifier, true);
	arm(server);
}

void pc_idle_init(struct pc_server *server)
{
	server->idle_notifier = wlr_idle_notifier_v1_create(server->display);
	server->idle_inhibit = wlr_idle_inhibit_v1_create(server->display);
	server->new_idle_inhibitor.notify = new_idle_inhibitor;
	wl_signal_add(&server->idle_inhibit->events.new_inhibitor, &server->new_idle_inhibitor);
	server->output_power = wlr_output_power_manager_v1_create(server->display);
	server->output_power_set_mode.notify = power_set_mode;
	wl_signal_add(&server->output_power->events.set_mode, &server->output_power_set_mode);
	server->idle_timer = wl_event_loop_add_timer(server->loop, idle_timeout, server);
	pc_idle_reset(server);
}
