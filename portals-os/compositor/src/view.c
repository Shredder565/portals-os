/*
 * Windows ("views"), whatever kind of client made them (Wayland or X11).
 *
 * A view's position is the top-left corner of the client's own content; our
 * title bar sits above it. The functions here implement the Windows 11
 * behaviour: new windows centred (dialogs over their parent, others
 * cascaded), maximise, snap to the left/right half, minimise, show desktop,
 * and the taskbar's window list (wlr-foreign-toplevel-management).
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include "server.h"
#if HAVE_XWAYLAND
#include <wlr/xwayland.h>
#include <xcb/xproto.h>
#endif

struct wlr_surface *pc_view_surface(struct pc_view *view)
{
	if (view->type == PC_VIEW_XDG) {
		return view->xdg->base->surface;
	}
#if HAVE_XWAYLAND
	return view->xsurface->surface;
#else
	return NULL;
#endif
}

const char *pc_view_title(struct pc_view *view)
{
	const char *t = NULL;
	if (view->type == PC_VIEW_XDG) {
		t = view->xdg->title;
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		t = view->xsurface->title;
	}
#endif
	return t ? t : "";
}

const char *pc_view_app_id(struct pc_view *view)
{
	const char *t = NULL;
	if (view->type == PC_VIEW_XDG) {
		t = view->xdg->app_id;
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		t = view->xsurface->class;
	}
#endif
	return t ? t : "";
}

struct pc_view *pc_view_from_surface(struct pc_server *server, struct wlr_surface *s)
{
	if (!s) {
		return NULL;
	}
	s = wlr_surface_get_root_surface(s);
	struct pc_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (pc_view_surface(view) == s) {
			return view;
		}
	}
	return NULL;
}

static int title_h(struct pc_view *view)
{
	return view->ssd && !view->fullscreen ? PC_TITLE_H : 0;
}

void pc_view_frame_box(struct pc_view *view, struct wlr_box *box)
{
	if (view->ssd && !view->fullscreen) {
		*box = (struct wlr_box){ view->x - 1, view->y - PC_TITLE_H,
			view->w + 2, view->h + PC_TITLE_H + 1 };
	} else {
		*box = (struct wlr_box){ view->x, view->y, view->w, view->h };
	}
}

struct pc_output *pc_output_of_view(struct pc_view *view)
{
	return pc_output_at(view->server, view->x + view->w / 2.0,
		view->y - title_h(view) / 2.0 + 1);
}

void pc_view_update_output(struct pc_view *view)
{
	if (!view->ftl) {
		return;
	}
	struct pc_output *out = pc_output_of_view(view);
	struct wlr_output *o = out ? out->wlr_output : NULL;
	if (o == view->ftl_output) {
		return;
	}
	if (view->ftl_output) {
		wlr_foreign_toplevel_handle_v1_output_leave(view->ftl, view->ftl_output);
	}
	if (o) {
		wlr_foreign_toplevel_handle_v1_output_enter(view->ftl, o);
	}
	view->ftl_output = o;
}

void pc_view_move(struct pc_view *view, int x, int y)
{
	view->anchor_edges = 0;
	view->x = x;
	view->y = y;
	wlr_scene_node_set_position(&view->tree->node, x, y);
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		/* X11 clients need to know where they are (for their menus) */
		wlr_xwayland_surface_configure(view->xsurface, x, y,
			view->w > 0 ? view->w : 1, view->h > 0 ? view->h : 1);
	}
#endif
	pc_view_update_output(view);
}

/* Ask the client for a size and put it at x,y. The client answers with a
 * commit; pc_view_size_changed() then records the size it really took. */
void pc_view_set_box(struct pc_view *view, int x, int y, int w, int h)
{
	if (w < 1) {
		w = 1;
	}
	if (h < 1) {
		h = 1;
	}
	view->anchor_edges = 0;
	view->x = x;
	view->y = y;
	wlr_scene_node_set_position(&view->tree->node, x, y);
	if (view->type == PC_VIEW_XDG) {
		wlr_xdg_toplevel_set_size(view->xdg, w, h);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_configure(view->xsurface, x, y, w, h);
		view->w = w;
		view->h = h;
	}
#endif
	pc_view_update_output(view);
	pc_deco_update(view);
}

void pc_view_size_changed(struct pc_view *view, int w, int h)
{
	struct pc_server *server = view->server;
	if (w == view->w && h == view->h) {
		return;
	}
	view->w = w;
	view->h = h;
	/* While resizing from the left or top edge, keep the opposite edge still. */
	if (view->anchor_edges) {
		int x = view->x, y = view->y;
		if (view->anchor_edges & WLR_EDGE_LEFT) {
			x = view->anchor_right - w;
		}
		if (view->anchor_edges & WLR_EDGE_TOP) {
			y = view->anchor_bottom - h;
		}
		if (x != view->x || y != view->y) {
			view->x = x;
			view->y = y;
			wlr_scene_node_set_position(&view->tree->node, x, y);
		}
		if (server->grabbed != view && w == view->anchor_w && h == view->anchor_h) {
			view->anchor_edges = 0;
		}
	}
	pc_deco_update(view);
}

static struct wlr_box state_box(struct pc_view *view, struct pc_output *out)
{
	struct wlr_box u = out->usable;
	int t = view->ssd ? PC_TITLE_H : 0;
	if (view->fullscreen) {
		return out->full;
	}
	if (view->maximized) {
		return (struct wlr_box){ u.x, u.y + t, u.width, u.height - t };
	}
	if (view->snap == PC_SNAP_LEFT) {
		return (struct wlr_box){ u.x, u.y + t, u.width / 2, u.height - t };
	}
	if (view->snap == PC_SNAP_RIGHT) {
		return (struct wlr_box){ u.x + u.width / 2, u.y + t, u.width - u.width / 2,
			u.height - t };
	}
	return (struct wlr_box){ view->x, view->y, view->w, view->h };
}

static void apply_state(struct pc_view *view)
{
	struct pc_output *out = pc_output_of_view(view);
	if (!out) {
		return;
	}
	struct wlr_box b = state_box(view, out);
	pc_view_set_box(view, b.x, b.y, b.width, b.height);
}

static void save_box(struct pc_view *view)
{
	if (!view->maximized && view->snap == PC_SNAP_NONE && !view->fullscreen) {
		view->saved = (struct wlr_box){ view->x, view->y, view->w, view->h };
	}
}

static void set_tiled(struct pc_view *view)
{
	if (view->type != PC_VIEW_XDG) {
		return;
	}
	uint32_t edges = WLR_EDGE_NONE;
	if (view->maximized) {
		edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
	} else if (view->snap == PC_SNAP_LEFT) {
		edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
	} else if (view->snap == PC_SNAP_RIGHT) {
		edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
	}
	if (wl_resource_get_version(view->xdg->resource) >=
			XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION) {
		wlr_xdg_toplevel_set_tiled(view->xdg, edges);
	}
}

static void announce_maximized(struct pc_view *view)
{
	if (view->type == PC_VIEW_XDG && view->xdg->base->initialized) {
		wlr_xdg_toplevel_set_maximized(view->xdg, view->maximized);
		set_tiled(view);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_set_maximized(view->xsurface, view->maximized);
	}
#endif
	if (view->ftl) {
		wlr_foreign_toplevel_handle_v1_set_maximized(view->ftl, view->maximized);
	}
}

/* Where a window goes back to; a sane size if it never had one. */
static void restore_box(struct pc_view *view)
{
	struct wlr_box b = view->saved;
	if (b.width < 50 || b.height < 50) {
		struct pc_output *out = pc_output_of_view(view);
		if (!out) {
			return;
		}
		b.width = out->usable.width * 2 / 3;
		b.height = out->usable.height * 2 / 3;
		b.x = out->usable.x + (out->usable.width - b.width) / 2;
		b.y = out->usable.y + (out->usable.height - b.height) / 2;
	}
	pc_view_set_box(view, b.x, b.y, b.width, b.height);
}

void pc_view_maximize(struct pc_view *view, bool on)
{
	if (view->fullscreen) {
		return;
	}
	if (on) {
		save_box(view);
		view->maximized = true;
		view->snap = PC_SNAP_NONE;
		announce_maximized(view);
		apply_state(view);
	} else if (view->maximized || view->snap != PC_SNAP_NONE) {
		pc_view_restore(view);
	} else {
		announce_maximized(view); /* xdg-shell wants an answer anyway */
	}
}

void pc_view_snap(struct pc_view *view, enum pc_snap snap)
{
	if (view->fullscreen) {
		return;
	}
	if (snap == PC_SNAP_NONE) {
		pc_view_restore(view);
		return;
	}
	save_box(view);
	view->maximized = false;
	view->snap = snap;
	announce_maximized(view);
	apply_state(view);
}

void pc_view_restore(struct pc_view *view)
{
	view->maximized = false;
	view->snap = PC_SNAP_NONE;
	announce_maximized(view);
	restore_box(view);
}

void pc_view_minimize(struct pc_view *view, bool on)
{
	struct pc_server *server = view->server;
	if (view->minimized == on) {
		return;
	}
	view->minimized = on;
	if (!on) {
		view->hidden_by_desktop = false;
	}
	wlr_scene_node_set_enabled(&view->tree->node, !on);
	if (view->ftl) {
		wlr_foreign_toplevel_handle_v1_set_minimized(view->ftl, on);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_set_minimized(view->xsurface, on);
	}
#endif
	if (on && server->focused == view) {
		if (view->type == PC_VIEW_XDG) {
			wlr_xdg_toplevel_set_activated(view->xdg, false);
		}
		if (view->ftl) {
			wlr_foreign_toplevel_handle_v1_set_activated(view->ftl, false);
		}
		server->focused = NULL;
		pc_view_focus_top(server);
		if (server->focused == NULL) {
			pc_update_keyboard_focus(server);
		}
	}
}

void pc_view_fullscreen(struct pc_view *view, bool on)
{
	struct pc_server *server = view->server;
	if (view->fullscreen == on) {
		if (view->type == PC_VIEW_XDG && view->xdg->base->initialized) {
			wlr_xdg_toplevel_set_fullscreen(view->xdg, on);
		}
		return;
	}
	if (on) {
		view->fs_saved = (struct wlr_box){ view->x, view->y, view->w, view->h };
	}
	view->fullscreen = on;
	wlr_scene_node_reparent(&view->tree->node,
		on ? server->fullscreen_tree : server->view_tree);
	if (view->type == PC_VIEW_XDG && view->xdg->base->initialized) {
		wlr_xdg_toplevel_set_fullscreen(view->xdg, on);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_set_fullscreen(view->xsurface, on);
	}
#endif
	if (view->ftl) {
		wlr_foreign_toplevel_handle_v1_set_fullscreen(view->ftl, on);
	}
	if (on) {
		apply_state(view);
	} else if (view->maximized || view->snap != PC_SNAP_NONE) {
		apply_state(view);
	} else {
		struct wlr_box b = view->fs_saved;
		pc_view_set_box(view, b.x, b.y, b.width, b.height);
	}
}

void pc_view_close(struct pc_view *view)
{
	if (view->type == PC_VIEW_XDG) {
		wlr_xdg_toplevel_send_close(view->xdg);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_close(view->xsurface);
	}
#endif
}

static void set_activated(struct pc_view *view, bool on)
{
	if (view->type == PC_VIEW_XDG && view->xdg->base->initialized) {
		wlr_xdg_toplevel_set_activated(view->xdg, on);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		wlr_xwayland_surface_activate(view->xsurface, on);
		if (on) {
			wlr_xwayland_surface_restack(view->xsurface, NULL, XCB_STACK_MODE_ABOVE);
		}
	}
#endif
	if (view->ftl) {
		wlr_foreign_toplevel_handle_v1_set_activated(view->ftl, on);
	}
}

/* Bring a window to the front and give it the keyboard ("focus follows click"). */
void pc_view_focus(struct pc_view *view)
{
	struct pc_server *server = view->server;
	if (!view->mapped) {
		return;
	}
	if (view->minimized) {
		pc_view_minimize(view, false);
	}
	struct pc_view *prev = server->focused;
	if (prev && prev != view) {
		set_activated(prev, false);
		server->focused = NULL;
		pc_deco_update(prev);
	}
	wlr_scene_node_raise_to_top(&view->tree->node);
	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);
	server->focused = view;
	set_activated(view, true);
	pc_deco_update(view);
	pc_update_keyboard_focus(server);
}

void pc_view_focus_top(struct pc_server *server)
{
	struct pc_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->mapped && !view->minimized) {
			pc_view_focus(view);
			return;
		}
	}
	server->focused = NULL;
	pc_update_keyboard_focus(server);
}

/* Windows 11: new windows open centred on the screen with the pointer; a
 * window that would land exactly on another one moves down-right a bit. */
static void place_new(struct pc_view *view)
{
	struct pc_server *server = view->server;
	struct pc_view *parent = NULL;
	if (view->type == PC_VIEW_XDG && view->xdg->parent) {
		parent = pc_view_from_surface(server, view->xdg->parent->base->surface);
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11 && view->xsurface->parent) {
		parent = pc_view_from_surface(server, view->xsurface->parent->surface);
	}
#endif
	struct pc_output *out = parent && parent->mapped ? pc_output_of_view(parent)
		: pc_output_at(server, server->cursor->x, server->cursor->y);
	if (!out) {
		return;
	}
	struct wlr_box u = out->usable;
	int t = title_h(view);
	int x, y;
	if (parent && parent->mapped) {
		x = parent->x + (parent->w - view->w) / 2;
		y = parent->y + (parent->h - view->h) / 2;
	} else {
		x = u.x + (u.width - view->w) / 2;
		y = u.y + t + (u.height - t - view->h) / 2;
		for (int tries = 0; tries < 20; tries++) {
			bool taken = false;
			struct pc_view *other;
			wl_list_for_each(other, &server->views, link) {
				if (other != view && other->mapped && !other->minimized &&
						abs(other->x - x) < 8 && abs(other->y - y) < 8) {
					taken = true;
					break;
				}
			}
			if (!taken) {
				break;
			}
			x += 32;
			y += 32;
			if (x + view->w > u.x + u.width || y + view->h > u.y + u.height) {
				x = u.x + 32 * (tries % 4);
				y = u.y + t + 32 * (tries % 4);
			}
		}
	}
	/* keep the title bar on screen */
	if (x + view->w > u.x + u.width) {
		x = u.x + u.width - view->w;
	}
	if (y + view->h > u.y + u.height) {
		y = u.y + u.height - view->h;
	}
	if (x < u.x) {
		x = u.x;
	}
	if (y < u.y + t) {
		y = u.y + t;
	}
	pc_view_move(view, x, y);
}

static void ftl_activate(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, ftl_activate);
	pc_view_focus(view);
}

static void ftl_maximize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, ftl_maximize);
	struct wlr_foreign_toplevel_handle_v1_maximized_event *ev = data;
	pc_view_maximize(view, ev->maximized);
}

static void ftl_minimize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, ftl_minimize);
	struct wlr_foreign_toplevel_handle_v1_minimized_event *ev = data;
	if (ev->minimized) {
		pc_view_minimize(view, true);
	} else {
		pc_view_focus(view);
	}
}

static void ftl_close(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, ftl_close);
	pc_view_close(view);
}

static void ftl_fullscreen(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, ftl_fullscreen);
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *ev = data;
	pc_view_fullscreen(view, ev->fullscreen);
}

static void ftl_create(struct pc_view *view)
{
	view->ftl = wlr_foreign_toplevel_handle_v1_create(view->server->ftl_mgr);
	if (!view->ftl) {
		return;
	}
	wlr_foreign_toplevel_handle_v1_set_title(view->ftl, pc_view_title(view));
	wlr_foreign_toplevel_handle_v1_set_app_id(view->ftl, pc_view_app_id(view));
	wlr_foreign_toplevel_handle_v1_set_maximized(view->ftl, view->maximized);
	wlr_foreign_toplevel_handle_v1_set_fullscreen(view->ftl, view->fullscreen);
	view->ftl_output = NULL;
	pc_view_update_output(view);
	view->ftl_activate.notify = ftl_activate;
	wl_signal_add(&view->ftl->events.request_activate, &view->ftl_activate);
	view->ftl_maximize.notify = ftl_maximize;
	wl_signal_add(&view->ftl->events.request_maximize, &view->ftl_maximize);
	view->ftl_minimize.notify = ftl_minimize;
	wl_signal_add(&view->ftl->events.request_minimize, &view->ftl_minimize);
	view->ftl_close.notify = ftl_close;
	wl_signal_add(&view->ftl->events.request_close, &view->ftl_close);
	view->ftl_fullscreen.notify = ftl_fullscreen;
	wl_signal_add(&view->ftl->events.request_fullscreen, &view->ftl_fullscreen);
}

static void ftl_destroy(struct pc_view *view)
{
	if (!view->ftl) {
		return;
	}
	wl_list_remove(&view->ftl_activate.link);
	wl_list_remove(&view->ftl_maximize.link);
	wl_list_remove(&view->ftl_minimize.link);
	wl_list_remove(&view->ftl_close.link);
	wl_list_remove(&view->ftl_fullscreen.link);
	wlr_foreign_toplevel_handle_v1_destroy(view->ftl);
	view->ftl = NULL;
	view->ftl_output = NULL;
}

void pc_view_title_changed(struct pc_view *view)
{
	if (view->ftl) {
		wlr_foreign_toplevel_handle_v1_set_title(view->ftl, pc_view_title(view));
		wlr_foreign_toplevel_handle_v1_set_app_id(view->ftl, pc_view_app_id(view));
	}
	pc_deco_update(view);
	if (view->server->switching) {
		pc_switcher_update(view->server);
	}
}

void pc_view_set_ssd(struct pc_view *view, bool ssd)
{
	if (view->ssd == ssd) {
		return;
	}
	view->ssd = ssd;
	if (view->mapped && (view->maximized || view->snap != PC_SNAP_NONE)) {
		apply_state(view);
	}
	pc_deco_update(view);
}

/* Called by xdg.c / xwayland.c once the view's tree exists. */
void pc_view_init_common(struct pc_view *view)
{
	view->owner = (struct pc_owner){ PC_OWNER_VIEW, view };
	view->tree->node.data = &view->owner;
	wlr_scene_node_set_enabled(&view->tree->node, false);
	pc_deco_create(view);
	wl_list_init(&view->link);
}

void pc_view_finish_common(struct pc_view *view)
{
	struct pc_server *server = view->server;
	if (server->grabbed == view) {
		pc_reset_cursor_mode(server);
	}
	if (server->last_title_click_view == view) {
		server->last_title_click_view = NULL;
	}
	ftl_destroy(view);
	pc_deco_destroy(view);
	wl_list_remove(&view->link);
	wl_list_init(&view->link);
	wlr_scene_node_destroy(&view->tree->node);
}

void pc_view_mapped(struct pc_view *view)
{
	struct pc_server *server = view->server;
	view->mapped = true;
	view->minimized = false;
	wl_list_remove(&view->link);
	wl_list_insert(&server->views, &view->link);
	if (!view->placed) {
		view->placed = true;
		place_new(view);
		view->saved = (struct wlr_box){ view->x, view->y, view->w, view->h };
	}
	ftl_create(view);
	wlr_scene_node_set_enabled(&view->tree->node, true);
	bool want_max = false, want_fs = false;
	if (view->type == PC_VIEW_XDG) {
		want_max = view->xdg->requested.maximized;
		want_fs = view->xdg->requested.fullscreen;
	}
#if HAVE_XWAYLAND
	if (view->type == PC_VIEW_X11) {
		want_max = view->xsurface->maximized_horz && view->xsurface->maximized_vert;
		want_fs = view->xsurface->fullscreen;
	}
#endif
	if (want_fs) {
		pc_view_fullscreen(view, true);
	} else if (want_max) {
		pc_view_maximize(view, true);
	}
	pc_deco_update(view);
	pc_view_focus(view);
	if (server->switching) {
		pc_switcher_update(server);
	}
}

void pc_view_unmapped(struct pc_view *view)
{
	struct pc_server *server = view->server;
	view->mapped = false;
	if (server->grabbed == view) {
		pc_reset_cursor_mode(server);
	}
	wlr_scene_node_set_enabled(&view->tree->node, false);
	ftl_destroy(view);
	wl_list_remove(&view->link);
	wl_list_init(&view->link);
	if (server->focused == view) {
		server->focused = NULL;
		pc_view_focus_top(server);
	}
	if (server->switching) {
		pc_switcher_update(server);
	}
}

/* Screens or the taskbar changed: maximised and snapped windows follow;
 * windows left off every screen come back. */
void pc_view_refit_all(struct pc_server *server)
{
	struct pc_view *view;
	wl_list_for_each(view, &server->views, link) {
		if (!view->mapped) {
			continue;
		}
		double cx = view->x + view->w / 2.0, cy = view->y + 1;
		if (!wlr_output_layout_output_at(server->output_layout, cx, cy)) {
			struct pc_output *out = pc_output_at(server, cx, cy);
			if (out) {
				pc_view_move(view, out->usable.x + (out->usable.width - view->w) / 2,
					out->usable.y + title_h(view) +
					(out->usable.height - title_h(view) - view->h) / 2);
			}
		}
		if (view->maximized || view->snap != PC_SNAP_NONE || view->fullscreen) {
			struct pc_output *out = pc_output_of_view(view);
			if (out) {
				struct wlr_box b = state_box(view, out);
				if (b.x != view->x || b.y != view->y || b.width != view->w ||
						b.height != view->h) {
					pc_view_set_box(view, b.x, b.y, b.width, b.height);
				}
			}
		}
		pc_deco_update(view);
	}
}

/* Win+D: minimise everything; pressed again, bring those windows back. */
void pc_view_show_desktop(struct pc_server *server)
{
	struct pc_view *view;
	bool any_visible = false;
	wl_list_for_each(view, &server->views, link) {
		if (view->mapped && !view->minimized) {
			any_visible = true;
		}
	}
	if (any_visible) {
		/* Remember the order first: minimising moves focus (and list order)
		 * around, so start over after each one. */
		int rank = 0;
		wl_list_for_each(view, &server->views, link) {
			view->desktop_rank = rank++;
		}
		bool again = true;
		while (again) {
			again = false;
			wl_list_for_each(view, &server->views, link) {
				if (view->mapped && !view->minimized) {
					pc_view_minimize(view, true);
					view->hidden_by_desktop = true;
					again = true;
					break;
				}
			}
		}
		server->desktop_shown = true;
		return;
	}
	if (!server->desktop_shown) {
		return;
	}
	server->desktop_shown = false;
	/* back to front, so the window that was in front ends up there again */
	for (;;) {
		struct pc_view *next = NULL;
		wl_list_for_each(view, &server->views, link) {
			if (view->mapped && view->hidden_by_desktop &&
					(!next || view->desktop_rank > next->desktop_rank)) {
				next = view;
			}
		}
		if (!next) {
			break;
		}
		pc_view_focus(next); /* un-minimises and clears hidden_by_desktop */
	}
}
