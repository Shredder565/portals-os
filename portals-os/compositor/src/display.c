/*
 * Display settings.
 *
 *   wlr-output-management-v1: Settings, wlr-randr and kanshi can list the
 *     screens and change resolution, refresh rate, scale, rotation, position
 *     and turn screens on or off. Changes are saved as "output.NAME.*" lines
 *     in ~/.config/portals/compositor.conf (output_persist = yes), so they
 *     come back at the next sign-in.
 *   "portals-compositor msg output NAME mode|scale|position|transform|enable|disable"
 *     does the same through the control socket.
 *   wlr-gamma-control-v1: night light programs (gammastep, wlsunset) set the
 *     colour ramps of a screen.
 *   Built-in night light: night_light = on | schedule (night_light_from/_to,
 *     night_light_temperature), with a 30 minute fade at both ends. A gamma
 *     program, when running, wins on its screen.
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "server.h"

/* --------------------------------------------------- the output layout */

/* Puts a screen into the layout (turns it on in our books). */
bool pc_output_place(struct pc_output *out, bool has_pos, int x, int y)
{
	struct pc_server *server = out->server;
	struct wlr_output *o = out->wlr_output;
	if (!out->in_layout) {
		struct wlr_output_layout_output *lo = has_pos
			? wlr_output_layout_add(server->output_layout, o, x, y)
			: wlr_output_layout_add_auto(server->output_layout, o);
		if (!lo) {
			return false;
		}
		struct wlr_scene_output *so = wlr_scene_output_create(server->scene, o);
		wlr_scene_output_layout_add_output(server->scene_layout, lo, so);
		out->in_layout = true;
	} else if (has_pos) {
		wlr_output_layout_add(server->output_layout, o, x, y);
	}
	return true;
}

void pc_output_unplace(struct pc_output *out)
{
	struct pc_server *server = out->server;
	if (!out->in_layout) {
		return;
	}
	out->in_layout = false;
	/* the shell's bars on it close (it makes new ones when it comes back) */
	struct pc_layer *l, *tmp;
	wl_list_for_each_safe(l, tmp, &server->layers, link) {
		if (l->layer_surface->output == out->wlr_output) {
			wlr_layer_surface_v1_destroy(l->layer_surface);
		}
	}
	struct wlr_scene_output *so = wlr_scene_get_scene_output(server->scene, out->wlr_output);
	if (so) {
		wlr_scene_output_destroy(so);
	}
	wlr_output_layout_remove(server->output_layout, out->wlr_output);
	out->full = out->usable = (struct wlr_box){ 0 };
}

/* Tells output-management clients how things are now. */
void pc_display_update(struct pc_server *server)
{
	if (!server->output_mgr || server->shutting_down) {
		return;
	}
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, out->wlr_output);
		if (!head) {
			continue;
		}
		/* a screen blanked by the idle timer still counts as on */
		head->state.enabled = out->in_layout;
		if (out->in_layout) {
			struct wlr_box box;
			wlr_output_layout_get_box(server->output_layout, out->wlr_output, &box);
			head->state.x = box.x;
			head->state.y = box.y;
		}
	}
	wlr_output_manager_v1_set_configuration(server->output_mgr, config);
}

static void remember(struct pc_server *server, const struct wlr_output_head_v1_state *st)
{
	struct pc_output_rule r = { .transform = -1 };
	snprintf(r.name, sizeof(r.name), "%s", st->output->name);
	r.disabled = !st->enabled;
	if (st->enabled) {
		if (st->mode) {
			r.width = st->mode->width;
			r.height = st->mode->height;
			r.refresh_mhz = st->mode->refresh;
		} else if (st->custom_mode.width > 0) {
			r.width = st->custom_mode.width;
			r.height = st->custom_mode.height;
			r.refresh_mhz = st->custom_mode.refresh;
		}
		r.scale = st->scale;
		r.has_pos = true;
		r.x = st->x;
		r.y = st->y;
		r.transform = st->transform;
	}
	/* the running config, so a screen that comes back gets it again */
	struct pc_config *c = &server->config;
	struct pc_output_rule *slot = NULL;
	for (int i = 0; i < c->n_rules; i++) {
		if (!strcmp(c->rules[i].name, r.name)) {
			slot = &c->rules[i];
		}
	}
	if (!slot && c->n_rules < PC_MAX_OUTPUT_RULES) {
		slot = &c->rules[c->n_rules++];
	}
	if (slot) {
		*slot = r;
	}
	if (c->output_persist && c->user_config[0]) {
		if (!pc_config_save_output(c->user_config, &r)) {
			wlr_log(WLR_ERROR, "cannot save display settings to %s", c->user_config);
		}
	}
}

/* Applies (or only tests) a whole configuration, all screens at once. */
static bool apply_config(struct pc_server *server, struct wlr_output_configuration_v1 *config,
		bool test_only)
{
	struct wlr_output_configuration_head_v1 *head;
	int enabled = 0;
	wl_list_for_each(head, &config->heads, link) {
		if (head->state.enabled) {
			enabled++;
			if (head->state.scale < 0.25f || head->state.scale > 8) {
				return false;
			}
		}
	}
	if (enabled == 0) {
		/* turning every screen off would leave nothing to undo it with */
		return false;
	}
	size_t n = 0;
	struct wlr_backend_output_state *states =
		wlr_output_configuration_v1_build_state(config, &n);
	if (!states) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		struct pc_output *out = pc_output_for_wlr(server, states[i].output);
		if (out && states[i].base.enabled) {
			pc_output_gamma_state(out, &states[i].base);
		}
	}
	bool ok = test_only ? wlr_backend_test(server->backend, states, n)
		: wlr_backend_commit(server->backend, states, n);
	for (size_t i = 0; i < n; i++) {
		wlr_output_state_finish(&states[i].base);
	}
	free(states);
	if (!ok || test_only) {
		return ok;
	}
	wl_list_for_each(head, &config->heads, link) {
		struct pc_output *out = pc_output_for_wlr(server, head->state.output);
		if (!out) {
			continue;
		}
		if (head->state.enabled) {
			out->dpms_off = false;
			pc_output_place(out, true, head->state.x, head->state.y);
		} else {
			pc_output_unplace(out);
		}
		wlr_log(WLR_INFO, "output %s: %s %dx%d scale %.2f at %d,%d", out->wlr_output->name,
			head->state.enabled ? "on" : "off", out->wlr_output->width,
			out->wlr_output->height, out->wlr_output->scale, head->state.x, head->state.y);
		remember(server, &head->state);
	}
	pc_arrange_all(server);
	pc_lock_arrange(server);
	pc_display_update(server);
	return true;
}

static void mgr_apply(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, output_mgr_apply);
	struct wlr_output_configuration_v1 *config = data;
	if (apply_config(server, config, false)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
		pc_display_update(server);
	}
	wlr_output_configuration_v1_destroy(config);
}

static void mgr_test(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, output_mgr_test);
	struct wlr_output_configuration_v1 *config = data;
	if (apply_config(server, config, true)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}
	wlr_output_configuration_v1_destroy(config);
}

/* "msg output NAME WHAT [VALUE]" from the control socket. */
bool pc_display_configure(struct pc_server *server, const char *name, const char *what,
		const char *value, char *err, size_t errlen)
{
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
	struct wlr_output_configuration_head_v1 *target = NULL;
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		struct wlr_output_configuration_head_v1 *head =
			wlr_output_configuration_head_v1_create(config, out->wlr_output);
		head->state.enabled = out->in_layout;
		if (out->in_layout) {
			struct wlr_box box;
			wlr_output_layout_get_box(server->output_layout, out->wlr_output, &box);
			head->state.x = box.x;
			head->state.y = box.y;
		}
		if (!strcmp(out->wlr_output->name, name)) {
			target = head;
		}
	}
	bool ok = false;
	if (!target) {
		snprintf(err, errlen, "no screen named %s", name);
		goto out;
	}
	struct wlr_output_head_v1_state *st = &target->state;
	if (!strcmp(what, "enable")) {
		st->enabled = true;
	} else if (!strcmp(what, "disable")) {
		st->enabled = false;
	} else if (!strcmp(what, "scale") && value) {
		st->scale = (float)atof(value);
	} else if (!strcmp(what, "position") && value) {
		if (sscanf(value, "%d,%d", &st->x, &st->y) != 2) {
			snprintf(err, errlen, "position X,Y");
			goto out;
		}
	} else if (!strcmp(what, "transform") && value) {
		static const char *const names[] = { "normal", "90", "180", "270", "flipped",
			"flipped-90", "flipped-180", "flipped-270" };
		int t = -1;
		for (int i = 0; i < 8; i++) {
			if (!strcmp(value, names[i])) {
				t = i;
			}
		}
		if (t < 0) {
			snprintf(err, errlen, "transform: normal|90|180|270|flipped[-90|-180|-270]");
			goto out;
		}
		st->transform = t;
	} else if (!strcmp(what, "mode") && value) {
		int w, h;
		double hz = 0;
		if (sscanf(value, "%dx%d@%lf", &w, &h, &hz) < 2 || w <= 0 || h <= 0) {
			snprintf(err, errlen, "mode WxH[@Hz]");
			goto out;
		}
		struct wlr_output_mode *m, *best = NULL;
		wl_list_for_each(m, &st->output->modes, link) {
			if (m->width == w && m->height == h &&
					(hz <= 0 || fabs(m->refresh / 1000.0 - hz) < 1.5) &&
					(!best || m->refresh > best->refresh)) {
				best = m;
			}
		}
		if (best) {
			st->mode = best;
		} else if (wl_list_empty(&st->output->modes)) {
			st->mode = NULL;  /* virtual screens take any size */
			st->custom_mode.width = w;
			st->custom_mode.height = h;
			st->custom_mode.refresh = (int)(hz * 1000);
		} else {
			snprintf(err, errlen, "%s has no mode %s", name, value);
			goto out;
		}
	} else {
		snprintf(err, errlen, "output NAME mode WxH[@Hz]|scale S|position X,Y|"
			"transform T|enable|disable");
		goto out;
	}
	ok = apply_config(server, config, false);
	if (!ok) {
		snprintf(err, errlen, "the screen did not take it");
	}
out:
	wlr_output_configuration_v1_destroy(config);
	return ok;
}

/* ------------------------------------------------- gamma and night light */

/* White point of a colour temperature (Tanner Helland's fit), 0..1. */
static void white_point(int kelvin, double *r, double *g, double *b)
{
	double t = kelvin / 100.0;
	if (t <= 66) {
		*r = 1;
		*g = (99.4708025861 * log(t) - 161.1195681661) / 255;
		*b = t <= 19 ? 0 : (138.5177312231 * log(t - 10) - 305.0447927307) / 255;
	} else {
		*r = 329.698727446 * pow(t - 60, -0.1332047592) / 255;
		*g = 288.1221695283 * pow(t - 60, -0.0755148492) / 255;
		*b = 1;
	}
	*r = fmin(1, fmax(0, *r));
	*g = fmin(1, fmax(0, *g));
	*b = fmin(1, fmax(0, *b));
}

int pc_night_light_temp_at(const struct pc_config *c, int minute)
{
	if (c->night_light == 0) {
		return 6500;
	}
	if (c->night_light == 1) {
		return c->night_temp;
	}
	const int fade = 30;
	int from = c->night_from, to = c->night_to;
	int len = (to - from + 1440) % 1440;           /* length of the night */
	int pos = (minute - from + 1440) % 1440;       /* minutes into it */
	if (len == 0 || pos >= len) {
		return 6500;
	}
	double k = 1;
	if (pos < fade) {
		k = (double)pos / fade;
	}
	if (len - pos < fade) {
		k = fmin(k, (double)(len - pos) / fade);
	}
	return (int)(6500 - (6500 - c->night_temp) * k + 0.5);
}

void pc_output_gamma_state(struct pc_output *out, struct wlr_output_state *state)
{
	struct pc_server *server = out->server;
	struct wlr_gamma_control_v1 *gc = server->gamma_mgr
		? wlr_gamma_control_manager_v1_get_control(server->gamma_mgr, out->wlr_output) : NULL;
	if (gc) {
		wlr_gamma_control_v1_apply(gc, state);
		out->gamma_applied = true;
		return;
	}
	size_t n = wlr_output_get_gamma_size(out->wlr_output);
	if (n == 0) {
		return;
	}
	if (server->night_temp >= 6500) {
		if (out->gamma_applied) {
			wlr_output_state_set_gamma_lut(state, 0, NULL, NULL, NULL);
			out->gamma_applied = false;
		}
		return;
	}
	uint16_t *lut = malloc(3 * n * sizeof(uint16_t));
	if (!lut) {
		return;
	}
	double wr, wg, wb;
	white_point(server->night_temp, &wr, &wg, &wb);
	for (size_t i = 0; i < n; i++) {
		double v = n > 1 ? (double)i / (n - 1) * 65535 : 65535;
		lut[i] = (uint16_t)(v * wr);
		lut[n + i] = (uint16_t)(v * wg);
		lut[2 * n + i] = (uint16_t)(v * wb);
	}
	wlr_output_state_set_gamma_lut(state, n, lut, lut + n, lut + 2 * n);
	free(lut);
	out->gamma_applied = true;
}

void pc_output_apply_gamma(struct pc_output *out)
{
	if (!out->in_layout || out->dpms_off || !out->wlr_output->enabled) {
		return;   /* applied when it is turned on */
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	pc_output_gamma_state(out, &state);
	if (state.committed && !wlr_output_commit_state(out->wlr_output, &state)) {
		struct wlr_gamma_control_v1 *gc = out->server->gamma_mgr
			? wlr_gamma_control_manager_v1_get_control(out->server->gamma_mgr,
				out->wlr_output) : NULL;
		if (gc) {
			wlr_gamma_control_v1_send_failed_and_destroy(gc);
		}
		wlr_log(WLR_ERROR, "output %s: the colour ramp was not taken",
			out->wlr_output->name);
	}
	wlr_output_state_finish(&state);
}

static void gamma_set(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, gamma_set);
	const struct wlr_gamma_control_manager_v1_set_gamma_event *ev = data;
	struct pc_output *out = pc_output_for_wlr(server, ev->output);
	if (out) {
		pc_output_apply_gamma(out);
	}
}

void pc_night_light_update(struct pc_server *server)
{
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	int t = pc_night_light_temp_at(&server->config, tm.tm_hour * 60 + tm.tm_min);
	if (t == server->night_temp) {
		return;
	}
	server->night_temp = t;
	wlr_log(WLR_INFO, "night light: %dK", t);
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		pc_output_apply_gamma(out);
	}
}

int pc_night_tick(void *data)
{
	struct pc_server *server = data;
	pc_night_light_update(server);
	wl_event_source_timer_update(server->night_timer, 60 * 1000);
	return 0;
}

void pc_display_init(struct pc_server *server)
{
	server->output_mgr = wlr_output_manager_v1_create(server->display);
	server->output_mgr_apply.notify = mgr_apply;
	wl_signal_add(&server->output_mgr->events.apply, &server->output_mgr_apply);
	server->output_mgr_test.notify = mgr_test;
	wl_signal_add(&server->output_mgr->events.test, &server->output_mgr_test);

	server->gamma_mgr = wlr_gamma_control_manager_v1_create(server->display);
	server->gamma_set.notify = gamma_set;
	wl_signal_add(&server->gamma_mgr->events.set_gamma, &server->gamma_set);

	server->night_temp = 6500;
	pc_night_light_update(server);
	if (server->config.night_light == 2) {
		server->night_timer = wl_event_loop_add_timer(server->loop, pc_night_tick, server);
		wl_event_source_timer_update(server->night_timer, 60 * 1000);
	}
}
