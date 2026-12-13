/*
 * Input for games and touch:
 *   - relative-pointer-v1: raw mouse motion (first-person games, Wine);
 *   - pointer-constraints-v1: a game locks the pointer in place or keeps it
 *     inside its window while it has the pointer;
 *   - keyboard-shortcuts-inhibit-v1: a game, a remote desktop or a VM gets
 *     Win+D, Alt+Tab etc. itself while it has the keyboard (Win+L and
 *     Ctrl+Alt+F1..F12 always stay ours);
 *   - virtual-pointer / virtual-keyboard: remote desktop servers, on-screen
 *     keyboards, test tools (virtual_input = no turns them off);
 *   - pointer-gestures-v1: touchpad swipe/pinch/hold go to the program;
 *   - touch screens: touches go to the program under the finger; a touch on
 *     a title bar acts like the mouse (drag to move, buttons);
 *   - tearing-control-v1: a full-screen game that asks for it gets
 *     tearing page flips (lower latency), allow_tearing = no turns it off;
 *   - touchpad defaults like Windows: tap to click, natural (content-follows)
 *     two-finger scrolling, off while typing.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <wlr/config.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include "server.h"
#if WLR_HAS_LIBINPUT_BACKEND
#include <libinput.h>
#include <wlr/backend/libinput.h>
#endif

/* ------------------------------------------------- pointer constraints */

struct pc_constraint {
	struct pc_server *server;
	struct wlr_pointer_constraint_v1 *constraint;
	struct wl_listener destroy;
};

static void deactivate(struct pc_server *server)
{
	struct wlr_pointer_constraint_v1 *c = server->active_constraint;
	if (!c) {
		return;
	}
	server->active_constraint = NULL;
	wlr_pointer_constraint_v1_send_deactivated(c);
}

static void activate(struct pc_server *server, struct wlr_pointer_constraint_v1 *c)
{
	if (server->active_constraint == c) {
		return;
	}
	deactivate(server);
	server->active_constraint = c;
	if (c) {
		wlr_pointer_constraint_v1_send_activated(c);
	}
}

/* The pointer went to another surface: its constraint (if any) applies. */
void pc_pointer_focus_changed(struct pc_server *server)
{
	struct wlr_surface *s = server->seat->pointer_state.focused_surface;
	struct wlr_pointer_constraint_v1 *c = s
		? wlr_pointer_constraints_v1_constraint_for_surface(server->constraints, s,
			server->seat)
		: NULL;
	activate(server, c);
}

static void constraint_destroy(struct wl_listener *l, void *data)
{
	struct pc_constraint *pc = wl_container_of(l, pc, destroy);
	struct pc_server *server = pc->server;
	struct wlr_pointer_constraint_v1 *c = pc->constraint;
	if (server->active_constraint == c) {
		server->active_constraint = NULL;
		/* the game may say where the pointer should be when it lets go */
		if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
				c->current.cursor_hint.enabled &&
				server->seat->pointer_state.focused_surface == c->surface) {
			double ox = server->cursor->x - server->seat->pointer_state.sx;
			double oy = server->cursor->y - server->seat->pointer_state.sy;
			wlr_cursor_warp(server->cursor, NULL, ox + c->current.cursor_hint.x,
				oy + c->current.cursor_hint.y);
		}
	}
	wl_list_remove(&pc->destroy.link);
	free(pc);
}

static void new_constraint(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_constraint);
	struct wlr_pointer_constraint_v1 *c = data;
	struct pc_constraint *pc = calloc(1, sizeof(*pc));
	pc->server = server;
	pc->constraint = c;
	pc->destroy.notify = constraint_destroy;
	wl_signal_add(&c->events.destroy, &pc->destroy);
	if (server->seat->pointer_state.focused_surface == c->surface) {
		activate(server, c);
	}
}

/* Relative motion from a mouse. Returns true when the constraint handled it
 * (the caller then does nothing more). */
bool pc_pointer_motion_constrained(struct pc_server *server, struct wlr_input_device *dev,
		uint64_t time_usec, double dx, double dy, double dx_unaccel, double dy_unaccel)
{
	wlr_relative_pointer_manager_v1_send_relative_motion(server->relative_pointer,
		server->seat, time_usec, dx, dy, dx_unaccel, dy_unaccel);
	struct wlr_pointer_constraint_v1 *c = server->active_constraint;
	if (!c || server->cursor_mode != PC_CURSOR_PASSTHROUGH ||
			server->seat->pointer_state.focused_surface != c->surface) {
		return false;
	}
	if (c->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return true;   /* the pointer stays; the game reads relative motion */
	}
	double sx = server->seat->pointer_state.sx, sy = server->seat->pointer_state.sy;
	double nx, ny;
	if (!wlr_region_confine(&c->region, sx, sy, sx + dx, sy + dy, &nx, &ny)) {
		return true;
	}
	wlr_cursor_move(server->cursor, dev, nx - sx, ny - sy);
	pc_cursor_motion(server, (uint32_t)(time_usec / 1000));
	return true;
}

/* ------------------------------------------------- shortcuts inhibit */

static void new_kbd_inhibitor(struct wl_listener *l, void *data)
{
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inh = data;
	/* Granted right away (KDE asks once; we may add that later). It only
	 * counts while that window has the keyboard. */
	wlr_keyboard_shortcuts_inhibitor_v1_activate(inh);
}

bool pc_shortcuts_inhibited(struct pc_server *server)
{
	struct wlr_surface *focus = server->seat->keyboard_state.focused_surface;
	if (!focus || server->locked) {
		return false;
	}
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inh;
	wl_list_for_each(inh, &server->kbd_inhibit->inhibitors, link) {
		if (inh->surface == focus && inh->active) {
			return true;
		}
	}
	return false;
}

/* ------------------------------------------------------ virtual input */

static void new_virtual_pointer(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_virtual_pointer);
	struct wlr_virtual_pointer_v1_new_pointer_event *ev = data;
	struct wlr_input_device *dev = &ev->new_pointer->pointer.base;
	wlr_cursor_attach_input_device(server->cursor, dev);
	if (ev->suggested_output) {
		wlr_cursor_map_input_to_output(server->cursor, dev, ev->suggested_output);
	}
}

static void new_virtual_keyboard(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_virtual_keyboard);
	struct wlr_virtual_keyboard_v1 *vk = data;
	pc_keyboard_add(server, &vk->keyboard.base, true);
}

/* ---------------------------------------------------------- gestures */

#define FORWARD(name, type, call) \
	static void name(struct wl_listener *l, void *data) \
	{ \
		struct pc_server *server = wl_container_of(l, server, name); \
		type *ev = data; \
		pc_activity(server); \
		call; \
	}

FORWARD(swipe_begin, struct wlr_pointer_swipe_begin_event,
	wlr_pointer_gestures_v1_send_swipe_begin(server->gestures, server->seat,
		ev->time_msec, ev->fingers))
FORWARD(swipe_update, struct wlr_pointer_swipe_update_event,
	wlr_pointer_gestures_v1_send_swipe_update(server->gestures, server->seat,
		ev->time_msec, ev->dx, ev->dy))
FORWARD(swipe_end, struct wlr_pointer_swipe_end_event,
	wlr_pointer_gestures_v1_send_swipe_end(server->gestures, server->seat,
		ev->time_msec, ev->cancelled))
FORWARD(pinch_begin, struct wlr_pointer_pinch_begin_event,
	wlr_pointer_gestures_v1_send_pinch_begin(server->gestures, server->seat,
		ev->time_msec, ev->fingers))
FORWARD(pinch_update, struct wlr_pointer_pinch_update_event,
	wlr_pointer_gestures_v1_send_pinch_update(server->gestures, server->seat,
		ev->time_msec, ev->dx, ev->dy, ev->scale, ev->rotation))
FORWARD(pinch_end, struct wlr_pointer_pinch_end_event,
	wlr_pointer_gestures_v1_send_pinch_end(server->gestures, server->seat,
		ev->time_msec, ev->cancelled))
FORWARD(hold_begin, struct wlr_pointer_hold_begin_event,
	wlr_pointer_gestures_v1_send_hold_begin(server->gestures, server->seat,
		ev->time_msec, ev->fingers))
FORWARD(hold_end, struct wlr_pointer_hold_end_event,
	wlr_pointer_gestures_v1_send_hold_end(server->gestures, server->seat,
		ev->time_msec, ev->cancelled))

/* ------------------------------------------------------------- touch */

#define PC_MAX_TOUCH 16
static struct { int id; double ox, oy; bool used; } touches[PC_MAX_TOUCH];

static struct wlr_surface *touch_target(struct pc_server *server, double lx, double ly,
		double *sx, double *sy)
{
	struct wlr_scene_node *root = server->locked ? &server->lock_tree->node
		: &server->scene->tree.node;
	struct wlr_scene_node *node = wlr_scene_node_at(root, lx, ly, sx, sy);
	if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wlr_scene_surface *ss =
		wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
	if (!ss) {
		return NULL;
	}
	/* focus what was touched, like a click */
	for (struct wlr_scene_node *n = node; n; n = n->parent ? &n->parent->node : NULL) {
		struct pc_owner *o = n->data;
		if (!o) {
			continue;
		}
		if (o->type == PC_OWNER_VIEW && !server->locked) {
			pc_view_focus(o->ptr);
		} else if (o->type == PC_OWNER_LAYER && !server->locked) {
			struct pc_layer *layer = o->ptr;
			if (layer->layer_surface->current.keyboard_interactive) {
				pc_focus_layer(server, layer);
			}
		}
		break;
	}
	return ss->surface;
}

static void touch_down(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, touch_down);
	struct wlr_touch_down_event *ev = data;
	pc_activity(server);
	double lx, ly, sx, sy;
	wlr_cursor_absolute_to_layout_coords(server->cursor, &ev->touch->base, ev->x, ev->y,
		&lx, &ly);
	struct wlr_surface *s = touch_target(server, lx, ly, &sx, &sy);
	if (s) {
		for (int i = 0; i < PC_MAX_TOUCH; i++) {
			if (!touches[i].used) {
				touches[i].used = true;
				touches[i].id = ev->touch_id;
				touches[i].ox = lx - sx;
				touches[i].oy = ly - sy;
				break;
			}
		}
		wlr_seat_touch_notify_down(server->seat, s, ev->time_msec, ev->touch_id, sx, sy);
		return;
	}
	if (server->touch_emulating_id < 0) {
		/* title bar, edges, desktop: act like the mouse */
		server->touch_emulating_id = ev->touch_id;
		wlr_cursor_warp_closest(server->cursor, NULL, lx, ly);
		pc_cursor_motion(server, ev->time_msec);
		pc_cursor_button(server, ev->time_msec, 0x110 /* BTN_LEFT */, true);
	}
}

static void touch_motion(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, touch_motion);
	struct wlr_touch_motion_event *ev = data;
	pc_activity(server);
	double lx, ly;
	wlr_cursor_absolute_to_layout_coords(server->cursor, &ev->touch->base, ev->x, ev->y,
		&lx, &ly);
	if (ev->touch_id == server->touch_emulating_id) {
		wlr_cursor_warp_closest(server->cursor, NULL, lx, ly);
		pc_cursor_motion(server, ev->time_msec);
		return;
	}
	for (int i = 0; i < PC_MAX_TOUCH; i++) {
		if (touches[i].used && touches[i].id == ev->touch_id) {
			wlr_seat_touch_notify_motion(server->seat, ev->time_msec, ev->touch_id,
				lx - touches[i].ox, ly - touches[i].oy);
		}
	}
}

static void touch_up(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, touch_up);
	struct wlr_touch_up_event *ev = data;
	if (ev->touch_id == server->touch_emulating_id) {
		server->touch_emulating_id = -1;
		pc_cursor_button(server, ev->time_msec, 0x110, false);
		return;
	}
	for (int i = 0; i < PC_MAX_TOUCH; i++) {
		if (touches[i].used && touches[i].id == ev->touch_id) {
			touches[i].used = false;
		}
	}
	wlr_seat_touch_notify_up(server->seat, ev->time_msec, ev->touch_id);
}

static void touch_cancel(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, touch_cancel);
	struct wlr_touch_cancel_event *ev = data;
	if (ev->touch_id == server->touch_emulating_id) {
		server->touch_emulating_id = -1;
		pc_reset_cursor_mode(server);
		return;
	}
	struct wlr_touch_point *p = wlr_seat_touch_get_point(server->seat, ev->touch_id);
	if (p && p->client) {
		wlr_seat_touch_notify_cancel(server->seat, p->client);
	}
	for (int i = 0; i < PC_MAX_TOUCH; i++) {
		if (touches[i].used && touches[i].id == ev->touch_id) {
			touches[i].used = false;
		}
	}
}

static void touch_frame(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, touch_frame);
	wlr_seat_touch_notify_frame(server->seat);
}

void pc_touch_attach(struct pc_server *server, struct wlr_input_device *dev)
{
	wlr_cursor_attach_input_device(server->cursor, dev);
	struct wlr_touch *touch = wlr_touch_from_input_device(dev);
	if (touch->output_name) {
		struct pc_output *out;
		wl_list_for_each(out, &server->outputs, link) {
			if (!strcmp(out->wlr_output->name, touch->output_name)) {
				wlr_cursor_map_input_to_output(server->cursor, dev, out->wlr_output);
			}
		}
	}
	server->has_touch = true;
}

/* ------------------------------------------------------------ libinput */

void pc_libinput_configure(struct pc_server *server, struct wlr_input_device *dev)
{
#if WLR_HAS_LIBINPUT_BACKEND
	if (!wlr_input_device_is_libinput(dev)) {
		return;
	}
	const struct pc_config *c = &server->config;
	struct libinput_device *li = wlr_libinput_get_device_handle(dev);
	bool touchpad = libinput_device_config_tap_get_finger_count(li) > 0;
	if (touchpad) {
		libinput_device_config_tap_set_enabled(li, c->tap_to_click
			? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
		libinput_device_config_tap_set_drag_enabled(li, LIBINPUT_CONFIG_DRAG_ENABLED);
		if (libinput_device_config_scroll_get_methods(li) & LIBINPUT_CONFIG_SCROLL_2FG) {
			libinput_device_config_scroll_set_method(li, LIBINPUT_CONFIG_SCROLL_2FG);
		}
		if (libinput_device_config_dwt_is_available(li)) {
			libinput_device_config_dwt_set_enabled(li, c->disable_while_typing
				? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
		}
	}
	if (libinput_device_config_scroll_has_natural_scroll(li)) {
		libinput_device_config_scroll_set_natural_scroll_enabled(li,
			touchpad ? c->natural_scroll : c->mouse_natural_scroll);
	}
#endif
}

/* ------------------------------------------------------------- tearing */

bool pc_output_commit_tearing(struct pc_output *out, struct wlr_scene_output *so)
{
	struct pc_server *server = out->server;
	if (!server->config.allow_tearing || server->locked || !server->tearing) {
		return false;
	}
	struct pc_view *v, *fs = NULL;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped && v->fullscreen && !v->minimized && pc_output_of_view(v) == out) {
			fs = v;
			break;
		}
	}
	struct wlr_surface *s = fs ? pc_view_surface(fs) : NULL;
	if (!s || wlr_tearing_control_manager_v1_surface_hint_from_surface(server->tearing, s) !=
			WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC) {
		return false;
	}
	struct wlr_output_state state;
	wlr_output_state_init(&state);
	if (!wlr_scene_output_build_state(so, &state, NULL)) {
		wlr_output_state_finish(&state);
		return true;
	}
	state.tearing_page_flip = true;
	if (!wlr_output_test_state(out->wlr_output, &state)) {
		state.tearing_page_flip = false;
	}
	wlr_output_commit_state(out->wlr_output, &state);
	wlr_output_state_finish(&state);
	return true;
}

/* -------------------------------------------------------------- set-up */

void pc_pointer_init(struct pc_server *server)
{
	server->touch_emulating_id = -1;
	server->relative_pointer = wlr_relative_pointer_manager_v1_create(server->display);
	server->constraints = wlr_pointer_constraints_v1_create(server->display);
	server->new_constraint.notify = new_constraint;
	wl_signal_add(&server->constraints->events.new_constraint, &server->new_constraint);

	server->kbd_inhibit = wlr_keyboard_shortcuts_inhibit_v1_create(server->display);
	server->new_kbd_inhibitor.notify = new_kbd_inhibitor;
	wl_signal_add(&server->kbd_inhibit->events.new_inhibitor, &server->new_kbd_inhibitor);

	if (server->config.virtual_input) {
		server->virtual_pointer = wlr_virtual_pointer_manager_v1_create(server->display);
		server->new_virtual_pointer.notify = new_virtual_pointer;
		wl_signal_add(&server->virtual_pointer->events.new_virtual_pointer,
			&server->new_virtual_pointer);
		server->virtual_keyboard = wlr_virtual_keyboard_manager_v1_create(server->display);
		server->new_virtual_keyboard.notify = new_virtual_keyboard;
		wl_signal_add(&server->virtual_keyboard->events.new_virtual_keyboard,
			&server->new_virtual_keyboard);
	}

	server->gestures = wlr_pointer_gestures_v1_create(server->display);
	struct wlr_cursor *c = server->cursor;
#define LISTEN(sig, fn) server->fn.notify = fn; wl_signal_add(&c->events.sig, &server->fn)
	LISTEN(swipe_begin, swipe_begin);
	LISTEN(swipe_update, swipe_update);
	LISTEN(swipe_end, swipe_end);
	LISTEN(pinch_begin, pinch_begin);
	LISTEN(pinch_update, pinch_update);
	LISTEN(pinch_end, pinch_end);
	LISTEN(hold_begin, hold_begin);
	LISTEN(hold_end, hold_end);
	LISTEN(touch_down, touch_down);
	LISTEN(touch_up, touch_up);
	LISTEN(touch_motion, touch_motion);
	LISTEN(touch_cancel, touch_cancel);
	LISTEN(touch_frame, touch_frame);
#undef LISTEN

	server->tearing = wlr_tearing_control_manager_v1_create(server->display, 1);
}
