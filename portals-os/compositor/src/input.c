/*
 * Keyboard and pointer.
 *
 * Pointer: click to focus, drag the title bar to move, drag an edge to
 * resize, double-click the title bar to maximise, caption buttons, and Aero
 * Snap (drag to the left/right edge = half the screen, to the top =
 * maximise; a preview shows where the window will go).
 *
 * Keyboard shortcuts (like Windows 11):
 *   Alt+Tab / Alt+Shift+Tab   switch windows (a list appears while Alt is held)
 *   Alt+F4                    close the window
 *   Win+Left / Win+Right      snap to half the screen (again = restore)
 *   Win+Up / Win+Down         maximise / restore, then minimise
 *   Win+D                     show the desktop (again = bring windows back)
 *   Ctrl+Alt+T                terminal
 *   Ctrl+Alt+F1..F12          switch virtual terminal
 *   Win alone                 runs "on_super_tap" from compositor.conf (Start menu)
 *   Win+L                     lock (always works, also when a game holds the keyboard)
 *
 * While locked (lock.c) only the lock screen gets input and only
 * Ctrl+Alt+F1..F12 work. A program holding keyboard-shortcuts-inhibit (a
 * game, a VM) gets the other shortcuts itself (pointer.c).
 */
#define _POSIX_C_SOURCE 200809L
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/backend/session.h>
#include <wlr/config.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "server.h"
#if WLR_HAS_LIBINPUT_BACKEND
#include <libinput.h>
#include <wlr/backend/libinput.h>
#endif

uint32_t pc_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void pc_activity(struct pc_server *server)
{
	wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
	pc_idle_activity(server);
}

#define activity pc_activity

/* ----------------------------------------------------- keyboard focus */

void pc_update_keyboard_focus(struct pc_server *server)
{
	struct wlr_surface *target = NULL;
	if (server->locked) {
		target = pc_lock_keyboard_target(server);
	} else if (server->focused_layer && server->focused_layer->mapped) {
		target = server->focused_layer->layer_surface->surface;
	} else if (server->focused && server->focused->mapped && !server->focused->minimized) {
		target = pc_view_surface(server->focused);
	}
	if (!target) {
		wlr_seat_keyboard_notify_clear_focus(server->seat);
		pc_text_input_focus(server, NULL);
		return;
	}
	if (server->seat->keyboard_state.focused_surface == target) {
		return;
	}
	struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
	if (kb) {
		wlr_seat_keyboard_notify_enter(server->seat, target, kb->keycodes,
			kb->num_keycodes, &kb->modifiers);
	} else {
		wlr_seat_keyboard_notify_enter(server->seat, target, NULL, 0, NULL);
	}
	pc_text_input_focus(server, target);
}

void pc_focus_layer(struct pc_server *server, struct pc_layer *layer)
{
	server->focused_layer = layer;
	pc_update_keyboard_focus(server);
}

/* -------------------------------------------------------------- Alt+Tab */

static int mapped_count(struct pc_server *server)
{
	int n = 0;
	struct pc_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (v->mapped) {
			n++;
		}
	}
	return n;
}

void pc_switcher_update(struct pc_server *server)
{
	int n = mapped_count(server);
	if (!server->switching || n == 0) {
		if (server->switcher) {
			wlr_scene_node_set_enabled(&server->switcher->node, false);
		}
		return;
	}
	server->switch_index = ((server->switch_index % n) + n) % n;
	struct pc_output *out = server->focused ? pc_output_of_view(server->focused)
		: pc_output_at(server, server->cursor->x, server->cursor->y);
	if (!out) {
		return;
	}
	int w, h;
	float scale = out->wlr_output->scale;
	struct wlr_buffer *buf = pc_draw_switcher(server, scale, &w, &h);
	if (!buf) {
		return;
	}
	if (!server->switcher) {
		server->switcher = wlr_scene_buffer_create(server->ui_tree, NULL);
	}
	wlr_scene_buffer_set_buffer(server->switcher, buf);
	wlr_buffer_drop(buf);
	wlr_scene_buffer_set_dest_size(server->switcher, w, h);
	wlr_scene_node_set_position(&server->switcher->node,
		out->full.x + (out->full.width - w) / 2, out->full.y + (out->full.height - h) / 2);
	wlr_scene_node_set_enabled(&server->switcher->node, true);
	wlr_scene_node_raise_to_top(&server->switcher->node);
}

static void switcher_step(struct pc_server *server, int step)
{
	if (!server->switching) {
		server->switching = true;
		server->switch_index = 0;
	}
	server->switch_index += step;
	pc_switcher_update(server);
}

static void switcher_end(struct pc_server *server, bool commit)
{
	if (!server->switching) {
		return;
	}
	server->switching = false;
	if (commit) {
		int i = 0;
		struct pc_view *v;
		wl_list_for_each(v, &server->views, link) {
			if (v->mapped && i++ == server->switch_index) {
				pc_view_focus(v);
				break;
			}
		}
	}
	pc_switcher_update(server);
}

void pc_modifiers_released(struct pc_server *server, uint32_t mods)
{
	if (server->switching && !(mods & WLR_MODIFIER_ALT)) {
		switcher_end(server, true);
	}
}

/* ------------------------------------------------------------ shortcuts */

bool pc_handle_shortcut(struct pc_server *server, uint32_t mods, xkb_keysym_t sym)
{
	struct pc_view *v = server->focused && server->focused->mapped ? server->focused : NULL;
	uint32_t m = mods & (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT |
		WLR_MODIFIER_LOGO);

	if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
		if (server->session) {
			wlr_session_change_vt(server->session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
		}
		return true;
	}
	if (server->locked) {
		return false;   /* the lock screen gets every other key */
	}
	/* Media keys work everywhere (also in games), like on Windows. */
	{
		static const xkb_keysym_t media[5] = {
			XKB_KEY_XF86AudioRaiseVolume, XKB_KEY_XF86AudioLowerVolume,
			XKB_KEY_XF86AudioMute, XKB_KEY_XF86MonBrightnessUp,
			XKB_KEY_XF86MonBrightnessDown,
		};
		for (int i = 0; i < 5; i++) {
			if (sym == media[i] && server->config.on_key[i][0]) {
				pc_spawn(server, server->config.on_key[i], "");
				return true;
			}
		}
	}
	if (m == WLR_MODIFIER_LOGO && (sym == XKB_KEY_l || sym == XKB_KEY_L)) {
		pc_lock_now(server, "Win+L");
		return true;
	}
	if (pc_shortcuts_inhibited(server)) {
		return false;   /* a game or VM holds the keyboard */
	}
	if (server->switching) {
		if (sym == XKB_KEY_Escape) {
			switcher_end(server, false);
			return true;
		}
		if (sym == XKB_KEY_Return) {
			switcher_end(server, true);
			return true;
		}
	}
	if ((m & WLR_MODIFIER_ALT) && !(m & (WLR_MODIFIER_CTRL | WLR_MODIFIER_LOGO))) {
		if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
			bool back = sym == XKB_KEY_ISO_Left_Tab || (m & WLR_MODIFIER_SHIFT);
			switcher_step(server, back ? -1 : 1);
			return true;
		}
		if (sym == XKB_KEY_F4 && m == WLR_MODIFIER_ALT) {
			if (v) {
				pc_view_close(v);
			}
			return true;
		}
	}
	if (m == WLR_MODIFIER_LOGO) {
		switch (sym) {
		case XKB_KEY_Left:
		case XKB_KEY_Right: {
			enum pc_snap side = sym == XKB_KEY_Left ? PC_SNAP_LEFT : PC_SNAP_RIGHT;
			enum pc_snap other = side == PC_SNAP_LEFT ? PC_SNAP_RIGHT : PC_SNAP_LEFT;
			if (v) {
				if (v->snap == other) {
					pc_view_restore(v);
				} else {
					pc_view_snap(v, side);
				}
			}
			return true;
		}
		case XKB_KEY_Up:
			if (v) {
				pc_view_maximize(v, true);
			}
			return true;
		case XKB_KEY_Down:
			if (v) {
				if (v->maximized || v->snap != PC_SNAP_NONE) {
					pc_view_restore(v);
				} else {
					pc_view_minimize(v, true);
				}
			}
			return true;
		case XKB_KEY_d:
		case XKB_KEY_D:
			pc_view_show_desktop(server);
			return true;
		default:
			break;
		}
	}
	if (m == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT) && (sym == XKB_KEY_t || sym == XKB_KEY_T)) {
		pc_spawn(server, server->config.terminal, "terminal");
		return true;
	}
	return false;
}

/* ------------------------------------------------------------- keyboard */

static void swallow(struct pc_server *server, uint32_t keycode, bool add)
{
	for (int i = 0; i < 32; i++) {
		if (add && server->swallowed[i] == 0) {
			server->swallowed[i] = keycode;
			return;
		}
		if (!add && server->swallowed[i] == keycode) {
			server->swallowed[i] = 0;
			return;
		}
	}
}

static bool is_swallowed(struct pc_server *server, uint32_t keycode)
{
	for (int i = 0; i < 32; i++) {
		if (server->swallowed[i] == keycode) {
			return true;
		}
	}
	return false;
}

static void keyboard_key(struct wl_listener *l, void *data)
{
	struct pc_keyboard *kb = wl_container_of(l, kb, key);
	struct pc_server *server = kb->server;
	struct wlr_keyboard_key_event *ev = data;
	uint32_t keycode = ev->keycode + 8;  /* evdev -> xkb */
	const xkb_keysym_t *syms;
	int n = xkb_state_key_get_syms(kb->wlr_keyboard->xkb_state, keycode, &syms);
	uint32_t mods = wlr_keyboard_get_modifiers(kb->wlr_keyboard);
	bool handled = false;
	activity(server);

	if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		bool is_super = n > 0 && (syms[0] == XKB_KEY_Super_L || syms[0] == XKB_KEY_Super_R);
		server->super_tap = is_super && !(mods & ~WLR_MODIFIER_LOGO);
		for (int i = 0; i < n && !handled; i++) {
			handled = pc_handle_shortcut(server, mods, syms[i]);
		}
		if (!handled && server->locked && pc_lock_key(server)) {
			handled = true;   /* no lock screen running: this key starts it */
		}
		if (handled) {
			swallow(server, ev->keycode, true);
		}
	} else {
		if (is_swallowed(server, ev->keycode)) {
			swallow(server, ev->keycode, false);
			handled = true;
		}
		bool is_super = n > 0 && (syms[0] == XKB_KEY_Super_L || syms[0] == XKB_KEY_Super_R);
		if (is_super && server->super_tap && server->config.on_super_tap[0] &&
				!server->locked && !pc_shortcuts_inhibited(server)) {
			pc_spawn(server, server->config.on_super_tap, "");
		}
		server->super_tap = false;
	}
	if (!handled && pc_text_input_key(server, kb->wlr_keyboard, ev->time_msec, ev->keycode,
			ev->state)) {
		handled = true;   /* an input method has the keyboard */
	}
	if (!handled) {
		wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_key(server->seat, ev->time_msec, ev->keycode, ev->state);
	}
}

static void keyboard_modifiers(struct wl_listener *l, void *data)
{
	struct pc_keyboard *kb = wl_container_of(l, kb, modifiers);
	if (!pc_text_input_modifiers(kb->server, kb->wlr_keyboard)) {
		wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
		wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
	}
	pc_modifiers_released(kb->server, wlr_keyboard_get_modifiers(kb->wlr_keyboard));
}

static void keyboard_destroy(struct wl_listener *l, void *data)
{
	struct pc_keyboard *kb = wl_container_of(l, kb, destroy);
	wl_list_remove(&kb->modifiers.link);
	wl_list_remove(&kb->key.link);
	wl_list_remove(&kb->destroy.link);
	wl_list_remove(&kb->link);
	free(kb);
}

static struct xkb_keymap *make_keymap(struct pc_config *c)
{
	struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_rule_names names = {
		.layout = c->kb_layout[0] ? c->kb_layout : NULL,
		.variant = c->kb_variant[0] ? c->kb_variant : NULL,
		.options = c->kb_options[0] ? c->kb_options : NULL,
		.model = c->kb_model[0] ? c->kb_model : NULL,
	};
	struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (!km) {
		wlr_log(WLR_ERROR, "keyboard layout '%s' (%s) did not load; using the default",
			c->kb_layout, c->kb_variant);
		km = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
	}
	xkb_context_unref(ctx);
	return km;
}

void pc_keyboard_add(struct pc_server *server, struct wlr_input_device *dev, bool is_virtual)
{
	struct wlr_keyboard *wk = wlr_keyboard_from_input_device(dev);
	struct pc_keyboard *kb = calloc(1, sizeof(*kb));
	kb->server = server;
	kb->wlr_keyboard = wk;
	if (!is_virtual) {
		/* a virtual keyboard brings its own keymap */
		struct xkb_keymap *km = make_keymap(&server->config);
		if (km) {
			wlr_keyboard_set_keymap(wk, km);
			xkb_keymap_unref(km);
		}
	}
	wlr_keyboard_set_repeat_info(wk, server->config.repeat_rate, server->config.repeat_delay);
	kb->modifiers.notify = keyboard_modifiers;
	wl_signal_add(&wk->events.modifiers, &kb->modifiers);
	kb->key.notify = keyboard_key;
	wl_signal_add(&wk->events.key, &kb->key);
	kb->destroy.notify = keyboard_destroy;
	wl_signal_add(&dev->events.destroy, &kb->destroy);
	wlr_seat_set_keyboard(server->seat, wk);
	wl_list_insert(&server->keyboards, &kb->link);
	pc_seat_update_caps(server);
}

static void new_pointer(struct pc_server *server, struct wlr_input_device *dev)
{
	pc_libinput_configure(server, dev);  /* touchpads: tap, natural scrolling */
	wlr_cursor_attach_input_device(server->cursor, dev);
}

void pc_seat_update_caps(struct pc_server *server)
{
	uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
	if (!wl_list_empty(&server->keyboards)) {
		caps |= WL_SEAT_CAPABILITY_KEYBOARD;
	}
	if (server->has_touch) {
		caps |= WL_SEAT_CAPABILITY_TOUCH;
	}
	wlr_seat_set_capabilities(server->seat, caps);
}

static void new_input(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_input);
	struct wlr_input_device *dev = data;
	switch (dev->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		pc_keyboard_add(server, dev, false);
		break;
	case WLR_INPUT_DEVICE_POINTER:
		new_pointer(server, dev);
		break;
	case WLR_INPUT_DEVICE_TOUCH:
		pc_touch_attach(server, dev);
		break;
	default:
		break; /* tablets: not yet */
	}
	pc_seat_update_caps(server);
}

/* ------------------------------------------------------- hit testing */

struct hit {
	enum pc_part part;
	struct pc_view *view;
	struct pc_layer *layer;
	struct wlr_surface *surface;
	double sx, sy;
	uint32_t edges;
};

static uint32_t edges_for(struct wlr_box *f, double x, double y)
{
	uint32_t e = 0;
	const int corner = 16;
	if (x < f->x) {
		e |= WLR_EDGE_LEFT;
	} else if (x >= f->x + f->width) {
		e |= WLR_EDGE_RIGHT;
	}
	if (y < f->y) {
		e |= WLR_EDGE_TOP;
	} else if (y >= f->y + f->height) {
		e |= WLR_EDGE_BOTTOM;
	}
	if (e & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
		if (y < f->y + corner) {
			e |= WLR_EDGE_TOP;
		} else if (y >= f->y + f->height - corner) {
			e |= WLR_EDGE_BOTTOM;
		}
	}
	if (e & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
		if (x < f->x + corner) {
			e |= WLR_EDGE_LEFT;
		} else if (x >= f->x + f->width - corner) {
			e |= WLR_EDGE_RIGHT;
		}
	}
	return e;
}

static bool resizable(struct pc_view *v)
{
	return v->mapped && !v->minimized && !v->maximized && !v->fullscreen;
}

static void hit_test(struct pc_server *server, double lx, double ly, struct hit *h)
{
	memset(h, 0, sizeof(*h));
	struct wlr_scene_node *node =
		wlr_scene_node_at(&server->scene->tree.node, lx, ly, &h->sx, &h->sy);
	struct pc_owner *owner = NULL;
	if (node) {
		if (node->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_surface *ss =
				wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
			if (ss) {
				h->surface = ss->surface;
			}
		}
		for (struct wlr_scene_node *n = node; n; n = n->parent ? &n->parent->node : NULL) {
			if (n->data) {
				owner = n->data;
				break;
			}
		}
	}
	if (owner && owner->type == PC_OWNER_LAYER) {
		h->layer = owner->ptr;
		if (h->layer->layer_surface->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
			h->part = h->surface ? PC_PART_CLIENT : PC_PART_NONE;
			return;
		}
	}
	struct pc_view *owner_view = owner && owner->type == PC_OWNER_VIEW ? owner->ptr : NULL;

	/* The invisible resize border around windows above (or at) the one hit. */
	struct pc_view *v;
	wl_list_for_each(v, &server->views, link) {
		if (!v->mapped || v->minimized) {
			continue;
		}
		struct wlr_box f;
		pc_view_frame_box(v, &f);
		bool inside = lx >= f.x && lx < f.x + f.width && ly >= f.y && ly < f.y + f.height;
		if (inside) {
			break;
		}
		struct wlr_box grow = { f.x - PC_RESIZE_MARGIN, f.y - PC_RESIZE_MARGIN,
			f.width + 2 * PC_RESIZE_MARGIN, f.height + 2 * PC_RESIZE_MARGIN };
		if (resizable(v) && wlr_box_contains_point(&grow, lx, ly) &&
				(!owner_view || v != owner_view || !h->surface)) {
			h->view = v;
			h->part = PC_PART_EDGE;
			h->edges = edges_for(&f, lx, ly);
			h->surface = NULL;
			return;
		}
		if (v == owner_view) {
			break;
		}
	}
	if (owner_view) {
		h->view = owner_view;
		if (h->surface) {
			h->part = PC_PART_CLIENT;
			return;
		}
		h->part = pc_deco_part_at(owner_view, lx, ly);
		if (h->part == PC_PART_NONE && resizable(owner_view)) {
			/* the 1px outline */
			struct wlr_box f;
			pc_view_frame_box(owner_view, &f);
			struct wlr_box inner = { f.x + 1, f.y + 1, f.width - 2, f.height - 2 };
			h->part = PC_PART_EDGE;
			h->edges = edges_for(&inner, lx, ly);
		}
		return;
	}
	if (h->layer) {
		h->part = h->surface ? PC_PART_CLIENT : PC_PART_NONE;
	}
}

static const char *edge_cursor(uint32_t e)
{
	switch (e) {
	case WLR_EDGE_TOP: return "n-resize";
	case WLR_EDGE_BOTTOM: return "s-resize";
	case WLR_EDGE_LEFT: return "w-resize";
	case WLR_EDGE_RIGHT: return "e-resize";
	case WLR_EDGE_TOP | WLR_EDGE_LEFT: return "nw-resize";
	case WLR_EDGE_TOP | WLR_EDGE_RIGHT: return "ne-resize";
	case WLR_EDGE_BOTTOM | WLR_EDGE_LEFT: return "sw-resize";
	case WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT: return "se-resize";
	default: return "default";
	}
}

static void set_hover(struct pc_server *server, struct pc_view *view, enum pc_button b)
{
	struct pc_view *v;
	wl_list_for_each(v, &server->views, link) {
		enum pc_button want = v == view ? b : PC_BTN_NONE;
		if (v->hover != want) {
			v->hover = want;
			pc_deco_update(v);
		}
	}
}

static enum pc_button part_button(enum pc_part p)
{
	switch (p) {
	case PC_PART_BTN_MIN: return PC_BTN_MIN;
	case PC_PART_BTN_MAX: return PC_BTN_MAX;
	case PC_PART_BTN_CLOSE: return PC_BTN_CLOSE;
	default: return PC_BTN_NONE;
	}
}

/* ------------------------------------------------- move, resize, snap */

void pc_reset_cursor_mode(struct pc_server *server)
{
	struct pc_view *v = server->grabbed;
	if (v && server->cursor_mode == PC_CURSOR_RESIZE && v->type == PC_VIEW_XDG &&
			v->xdg->base->initialized) {
		wlr_xdg_toplevel_set_resizing(v->xdg, false);
	}
	if (v && v->pressed != PC_BTN_NONE) {
		v->pressed = PC_BTN_NONE;
		pc_deco_update(v);
	}
	server->cursor_mode = PC_CURSOR_PASSTHROUGH;
	server->grabbed = NULL;
	server->grab_unsnap = false;
	server->snap_preview = PC_SNAP_NONE;
	server->snap_preview_max = false;
	if (server->snap_rect) {
		wlr_scene_node_set_enabled(&server->snap_rect->node, false);
	}
}

void pc_begin_interactive(struct pc_view *view, enum pc_cursor_mode mode, uint32_t edges)
{
	struct pc_server *server = view->server;
	if (!view->mapped || view->fullscreen) {
		return;
	}
	if (mode == PC_CURSOR_RESIZE && view->maximized) {
		return;
	}
	pc_view_focus(view);
	server->grabbed = view;
	server->cursor_mode = mode;
	server->grab_start_x = server->cursor->x;
	server->grab_start_y = server->cursor->y;
	server->grab_x = server->cursor->x - view->x;
	server->grab_y = server->cursor->y - view->y;
	server->grab_box = (struct wlr_box){ view->x, view->y, view->w, view->h };
	server->grab_unsnap = mode == PC_CURSOR_MOVE &&
		(view->maximized || view->snap != PC_SNAP_NONE);
	if (mode == PC_CURSOR_RESIZE) {
		double bx = view->x + ((edges & WLR_EDGE_RIGHT) ? view->w : 0);
		double by = view->y + ((edges & WLR_EDGE_BOTTOM) ? view->h : 0);
		server->grab_x = server->cursor->x - bx;
		server->grab_y = server->cursor->y - by;
		server->resize_edges = edges;
		if (view->type == PC_VIEW_XDG) {
			wlr_xdg_toplevel_set_resizing(view->xdg, true);
		}
	}
	/* the client no longer gets pointer events until the drag ends */
	wlr_seat_pointer_clear_focus(server->seat);
}

static void show_snap_preview(struct pc_server *server, struct pc_output *out)
{
	if (server->snap_preview == PC_SNAP_NONE && !server->snap_preview_max) {
		if (server->snap_rect) {
			wlr_scene_node_set_enabled(&server->snap_rect->node, false);
		}
		return;
	}
	struct wlr_box u = out->usable, b = u;
	if (server->snap_preview == PC_SNAP_LEFT) {
		b.width = u.width / 2;
	} else if (server->snap_preview == PC_SNAP_RIGHT) {
		b.x = u.x + u.width / 2;
		b.width = u.width - u.width / 2;
	}
	struct pc_color a = server->config.theme.accent;
	float c[4] = { a.r * 0.3f, a.g * 0.3f, a.b * 0.3f, 0.3f };
	if (!server->snap_rect) {
		server->snap_rect = wlr_scene_rect_create(server->ui_tree, 1, 1, c);
	}
	wlr_scene_rect_set_color(server->snap_rect, c);
	wlr_scene_rect_set_size(server->snap_rect, b.width - 16, b.height - 16);
	wlr_scene_node_set_position(&server->snap_rect->node, b.x + 8, b.y + 8);
	wlr_scene_node_set_enabled(&server->snap_rect->node, true);
	wlr_scene_node_raise_to_top(&server->snap_rect->node);
}

static void process_move(struct pc_server *server)
{
	struct pc_view *v = server->grabbed;
	double cx = server->cursor->x, cy = server->cursor->y;
	if (abs((int)(cx - server->grab_start_x)) >= 4 ||
			abs((int)(cy - server->grab_start_y)) >= 4) {
		server->last_title_click_view = NULL; /* a drag, not the first half of a double-click */
	}
	if (server->grab_unsnap) {
		if (abs((int)(cx - server->grab_start_x)) < 4 &&
				abs((int)(cy - server->grab_start_y)) < 4) {
			return;
		}
		/* Dragging a maximised or snapped window: it gets its old size back
		 * and stays under the pointer at the same relative spot. */
		double ratio = v->w > 0 ? server->grab_x / v->w : 0.5;
		int w = v->saved.width > 50 ? v->saved.width : v->w * 2 / 3;
		v->maximized = false;
		v->snap = PC_SNAP_NONE;
		pc_view_restore(v);
		server->grab_x = ratio * w;
		server->grab_unsnap = false;
		v->w = w;
	}
	int x = (int)(cx - server->grab_x), y = (int)(cy - server->grab_y);
	struct pc_output *out = pc_output_at(server, cx, cy);
	if (out && v->ssd && y - PC_TITLE_H < out->usable.y &&
			cy > out->full.y + PC_SNAP_EDGE) {
		y = out->usable.y + PC_TITLE_H; /* the title bar never goes off the top */
	}
	pc_view_move(v, x, y);

	server->snap_preview = PC_SNAP_NONE;
	server->snap_preview_max = false;
	if (out) {
		if (cx <= out->full.x + PC_SNAP_EDGE) {
			server->snap_preview = PC_SNAP_LEFT;
		} else if (cx >= out->full.x + out->full.width - 1 - PC_SNAP_EDGE) {
			server->snap_preview = PC_SNAP_RIGHT;
		} else if (cy <= out->full.y + PC_SNAP_EDGE) {
			server->snap_preview_max = true;
		}
		show_snap_preview(server, out);
	}
}

static void process_resize(struct pc_server *server)
{
	struct pc_view *v = server->grabbed;
	struct wlr_box g = server->grab_box;
	double bx = server->cursor->x - server->grab_x;
	double by = server->cursor->y - server->grab_y;
	int left = g.x, right = g.x + g.width, top = g.y, bottom = g.y + g.height;
	const int min_w = 3 * PC_BUTTON_W + 40, min_h = 40;
	if (server->resize_edges & WLR_EDGE_TOP) {
		top = (int)by;
		if (top > bottom - min_h) {
			top = bottom - min_h;
		}
	} else if (server->resize_edges & WLR_EDGE_BOTTOM) {
		bottom = (int)by;
		if (bottom < top + min_h) {
			bottom = top + min_h;
		}
	}
	if (server->resize_edges & WLR_EDGE_LEFT) {
		left = (int)bx;
		if (left > right - min_w) {
			left = right - min_w;
		}
	} else if (server->resize_edges & WLR_EDGE_RIGHT) {
		right = (int)bx;
		if (right < left + min_w) {
			right = left + min_w;
		}
	}
	if (v->snap != PC_SNAP_NONE) {
		v->snap = PC_SNAP_NONE; /* resizing a snapped window makes it floating */
	}
	if (v->type == PC_VIEW_XDG) {
		/* position follows in pc_view_size_changed() when the client answers */
		v->anchor_edges = server->resize_edges & (WLR_EDGE_LEFT | WLR_EDGE_TOP);
		v->anchor_right = right;
		v->anchor_bottom = bottom;
		v->anchor_w = right - left;
		v->anchor_h = bottom - top;
		wlr_xdg_toplevel_set_size(v->xdg, right - left, bottom - top);
	} else {
		pc_view_set_box(v, left, top, right - left, bottom - top);
	}
}

void pc_cursor_motion(struct pc_server *server, uint32_t time)
{
	struct wlr_seat *seat = server->seat;
	wlr_scene_node_set_position(&server->drag_tree->node, server->cursor->x,
		server->cursor->y);
	if (server->cursor_mode == PC_CURSOR_MOVE) {
		process_move(server);
		return;
	}
	if (server->cursor_mode == PC_CURSOR_RESIZE) {
		process_resize(server);
		return;
	}
	if (server->cursor_mode == PC_CURSOR_BUTTON) {
		return; /* a caption button is held down; it acts on release */
	}
	if (server->locked) {
		pc_lock_pointer_motion(server, time);
		return;
	}
	struct hit h;
	hit_test(server, server->cursor->x, server->cursor->y, &h);
	set_hover(server, h.view, h.view ? part_button(h.part) : PC_BTN_NONE);
	if (h.part == PC_PART_CLIENT && h.surface) {
		wlr_seat_pointer_notify_enter(seat, h.surface, h.sx, h.sy);
		wlr_seat_pointer_notify_motion(seat, time, h.sx, h.sy);
		pc_pointer_focus_changed(server);
		return;
	}
	wlr_seat_pointer_clear_focus(seat);
	pc_pointer_focus_changed(server);
	wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
		h.part == PC_PART_EDGE ? edge_cursor(h.edges) : "default");
}

static void finish_move(struct pc_server *server)
{
	struct pc_view *v = server->grabbed;
	enum pc_snap snap = server->snap_preview;
	bool max = server->snap_preview_max;
	pc_reset_cursor_mode(server);
	if (!v) {
		return;
	}
	if (max) {
		pc_view_maximize(v, true);
	} else if (snap != PC_SNAP_NONE) {
		pc_view_snap(v, snap);
	}
}

void pc_cursor_button(struct pc_server *server, uint32_t time, uint32_t button,
		bool pressed)
{
	activity(server);
	if (server->locked) {
		if (pressed) {
			pc_lock_button(server);
		}
		wlr_seat_pointer_notify_button(server->seat, time, button, pressed
			? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
		return;
	}
	if (!pressed) {
		enum pc_cursor_mode mode = server->cursor_mode;
		if (mode == PC_CURSOR_MOVE) {
			finish_move(server);
		} else if (mode == PC_CURSOR_RESIZE) {
			pc_reset_cursor_mode(server);
		} else if (mode == PC_CURSOR_BUTTON) {
			struct pc_view *v = server->grabbed;
			enum pc_button b = v->pressed;
			struct hit h;
			hit_test(server, server->cursor->x, server->cursor->y, &h);
			pc_reset_cursor_mode(server);
			if (h.view == v && part_button(h.part) == b) {
				if (b == PC_BTN_CLOSE) {
					pc_view_close(v);
				} else if (b == PC_BTN_MAX) {
					pc_view_maximize(v, !(v->maximized || v->snap != PC_SNAP_NONE));
				} else if (b == PC_BTN_MIN) {
					pc_view_minimize(v, true);
				}
			}
			pc_cursor_motion(server, time);
			return;
		}
		wlr_seat_pointer_notify_button(server->seat, time, button,
			WL_POINTER_BUTTON_STATE_RELEASED);
		if (mode != PC_CURSOR_PASSTHROUGH) {
			pc_cursor_motion(server, time);
		}
		return;
	}

	if (server->switching) {
		return;
	}
	struct hit h;
	hit_test(server, server->cursor->x, server->cursor->y, &h);
	if (h.layer) {
		if (h.layer->layer_surface->current.keyboard_interactive !=
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
			pc_focus_layer(server, h.layer);
		}
	} else if (server->focused_layer && server->focused_layer->layer_surface->current
			.keyboard_interactive != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
		/* clicking outside the Start menu (etc.) takes the keyboard back */
		pc_focus_layer(server, NULL);
	}
	if (h.view) {
		pc_view_focus(h.view);
	}
	if (h.part == PC_PART_CLIENT || !h.view) {
		wlr_seat_pointer_notify_button(server->seat, time, button,
			WL_POINTER_BUTTON_STATE_PRESSED);
		return;
	}
	if (button != BTN_LEFT) {
		return;
	}
	switch (h.part) {
	case PC_PART_TITLE:
		if (server->last_title_click_view == h.view &&
				time - server->last_title_click_ms < 500) {
			server->last_title_click_view = NULL;
			pc_view_maximize(h.view,
				!(h.view->maximized || h.view->snap != PC_SNAP_NONE));
			return;
		}
		server->last_title_click_view = h.view;
		server->last_title_click_ms = time;
		pc_begin_interactive(h.view, PC_CURSOR_MOVE, 0);
		break;
	case PC_PART_EDGE:
		pc_begin_interactive(h.view, PC_CURSOR_RESIZE, h.edges);
		break;
	case PC_PART_BTN_MIN:
	case PC_PART_BTN_MAX:
	case PC_PART_BTN_CLOSE:
		server->cursor_mode = PC_CURSOR_BUTTON;
		server->grabbed = h.view;
		h.view->pressed = part_button(h.part);
		pc_deco_update(h.view);
		break;
	default:
		break;
	}
}

static void cursor_motion(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, cursor_motion);
	struct wlr_pointer_motion_event *ev = data;
	activity(server);
	if (pc_pointer_motion_constrained(server, &ev->pointer->base, ev->time_msec * 1000ull,
			ev->delta_x, ev->delta_y, ev->unaccel_dx, ev->unaccel_dy)) {
		return;   /* a game locked or confined the pointer */
	}
	wlr_cursor_move(server->cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
	pc_cursor_motion(server, ev->time_msec);
}

static void cursor_motion_absolute(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *ev = data;
	wlr_cursor_warp_absolute(server->cursor, &ev->pointer->base, ev->x, ev->y);
	activity(server);
	pc_cursor_motion(server, ev->time_msec);
}

static void cursor_button(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, cursor_button);
	struct wlr_pointer_button_event *ev = data;
	pc_cursor_button(server, ev->time_msec, ev->button,
		ev->state == WL_POINTER_BUTTON_STATE_PRESSED);
}

static void cursor_axis(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, cursor_axis);
	struct wlr_pointer_axis_event *ev = data;
	activity(server);
	wlr_seat_pointer_notify_axis(server->seat, ev->time_msec, ev->orientation,
		ev->delta, ev->delta_discrete, ev->source, ev->relative_direction);
}

static void cursor_frame(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, cursor_frame);
	wlr_seat_pointer_notify_frame(server->seat);
}

/* ------------------------------------------------------ seat requests */

static void request_cursor(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *ev = data;
	if (server->seat->pointer_state.focused_client == ev->seat_client &&
			server->cursor_mode == PC_CURSOR_PASSTHROUGH) {
		wlr_cursor_set_surface(server->cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
	}
}

static void request_cursor_shape(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_cursor_shape);
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *ev = data;
	if (server->seat->pointer_state.focused_client == ev->seat_client &&
			server->cursor_mode == PC_CURSOR_PASSTHROUGH) {
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
			wlr_cursor_shape_v1_name(ev->shape));
	}
}

static void request_set_selection(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_set_selection);
	struct wlr_seat_request_set_selection_event *ev = data;
	wlr_seat_set_selection(server->seat, ev->source, ev->serial);
}

static void request_set_primary_selection(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_set_primary_selection);
	struct wlr_seat_request_set_primary_selection_event *ev = data;
	wlr_seat_set_primary_selection(server->seat, ev->source, ev->serial);
}

static void request_start_drag(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_start_drag);
	struct wlr_seat_request_start_drag_event *ev = data;
	if (wlr_seat_validate_pointer_grab_serial(server->seat, ev->origin, ev->serial)) {
		wlr_seat_start_pointer_drag(server->seat, ev->drag, ev->serial);
	} else {
		wlr_data_source_destroy(ev->drag->source);
	}
}

static void start_drag(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, start_drag);
	struct wlr_drag *drag = data;
	if (drag->icon) {
		/* the icon tree goes away with the icon */
		wlr_scene_drag_icon_create(server->drag_tree, drag->icon);
	}
	wlr_scene_node_raise_to_top(&server->drag_tree->node);
}

void pc_input_init(struct pc_server *server)
{
	wl_list_init(&server->keyboards);
	server->new_input.notify = new_input;
	wl_signal_add(&server->backend->events.new_input, &server->new_input);

	server->seat = wlr_seat_create(server->display, "seat0");
	server->request_cursor.notify = request_cursor;
	wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
	server->request_set_selection.notify = request_set_selection;
	wl_signal_add(&server->seat->events.request_set_selection,
		&server->request_set_selection);
	server->request_set_primary_selection.notify = request_set_primary_selection;
	wl_signal_add(&server->seat->events.request_set_primary_selection,
		&server->request_set_primary_selection);
	server->request_start_drag.notify = request_start_drag;
	wl_signal_add(&server->seat->events.request_start_drag, &server->request_start_drag);
	server->start_drag.notify = start_drag;
	wl_signal_add(&server->seat->events.start_drag, &server->start_drag);

	server->cursor = wlr_cursor_create();
	wlr_cursor_attach_output_layout(server->cursor, server->output_layout);
	server->cursor_mgr = wlr_xcursor_manager_create(
		server->config.cursor_theme[0] ? server->config.cursor_theme : NULL,
		server->config.cursor_size);
	server->cursor_motion.notify = cursor_motion;
	wl_signal_add(&server->cursor->events.motion, &server->cursor_motion);
	server->cursor_motion_absolute.notify = cursor_motion_absolute;
	wl_signal_add(&server->cursor->events.motion_absolute, &server->cursor_motion_absolute);
	server->cursor_button.notify = cursor_button;
	wl_signal_add(&server->cursor->events.button, &server->cursor_button);
	server->cursor_axis.notify = cursor_axis;
	wl_signal_add(&server->cursor->events.axis, &server->cursor_axis);
	server->cursor_frame.notify = cursor_frame;
	wl_signal_add(&server->cursor->events.frame, &server->cursor_frame);

	wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");

	/* a pointer from the start (virtual pointers, a mouse plugged in later) */
	pc_seat_update_caps(server);

	server->cursor_shape = wlr_cursor_shape_manager_v1_create(server->display, 1);
	server->request_cursor_shape.notify = request_cursor_shape;
	wl_signal_add(&server->cursor_shape->events.request_set_shape,
		&server->request_cursor_shape);
}

void pc_input_finish(struct pc_server *server)
{
	wlr_xcursor_manager_destroy(server->cursor_mgr);
	wlr_cursor_destroy(server->cursor);
}
