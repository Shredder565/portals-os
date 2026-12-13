/*
 * X11 programs (Wine, older apps) through Xwayland. Xwayland starts on
 * demand, when the first X11 program connects. Normal X11 windows become
 * views like Wayland ones (our title bar unless the program asks for none);
 * menus and tooltips ("override-redirect" windows) are shown where they ask
 * to be, above the windows, without a title bar.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>
#include <xcb/xproto.h>
#include "server.h"

/* ------------------------------------------- menus, tooltips (unmanaged) */

struct pc_unmanaged {
	struct pc_server *server;
	struct wlr_xwayland_surface *xs;
	struct wlr_scene_tree *tree;
	struct wl_listener associate, dissociate, map, unmap, destroy, request_configure;
	struct wl_listener set_geometry;
};

static void um_map(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, map);
	u->tree = wlr_scene_subsurface_tree_create(u->server->unmanaged_tree, u->xs->surface);
	if (u->tree) {
		wlr_scene_node_set_position(&u->tree->node, u->xs->x, u->xs->y);
	}
	if (wlr_xwayland_or_surface_wants_focus(u->xs)) {
		struct wlr_keyboard *kb = wlr_seat_get_keyboard(u->server->seat);
		wlr_seat_keyboard_notify_enter(u->server->seat, u->xs->surface,
			kb ? kb->keycodes : NULL, kb ? kb->num_keycodes : 0,
			kb ? &kb->modifiers : NULL);
	}
}

static void um_unmap(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, unmap);
	if (u->tree) {
		wlr_scene_node_destroy(&u->tree->node);
		u->tree = NULL;
	}
	if (u->server->seat->keyboard_state.focused_surface == u->xs->surface) {
		wlr_seat_keyboard_notify_clear_focus(u->server->seat);
		pc_update_keyboard_focus(u->server);
	}
}

static void um_associate(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, associate);
	u->map.notify = um_map;
	wl_signal_add(&u->xs->surface->events.map, &u->map);
	u->unmap.notify = um_unmap;
	wl_signal_add(&u->xs->surface->events.unmap, &u->unmap);
}

static void um_dissociate(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, dissociate);
	wl_list_remove(&u->map.link);
	wl_list_remove(&u->unmap.link);
}

static void um_request_configure(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	wlr_xwayland_surface_configure(u->xs, ev->x, ev->y, ev->width, ev->height);
}

static void um_set_geometry(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, set_geometry);
	if (u->tree) {
		wlr_scene_node_set_position(&u->tree->node, u->xs->x, u->xs->y);
	}
}

static void um_destroy(struct wl_listener *l, void *data)
{
	struct pc_unmanaged *u = wl_container_of(l, u, destroy);
	if (u->xs->surface) {
		/* still associated */
		wl_list_remove(&u->map.link);
		wl_list_remove(&u->unmap.link);
	}
	wl_list_remove(&u->associate.link);
	wl_list_remove(&u->dissociate.link);
	wl_list_remove(&u->destroy.link);
	wl_list_remove(&u->request_configure.link);
	wl_list_remove(&u->set_geometry.link);
	if (u->tree) {
		wlr_scene_node_destroy(&u->tree->node);
	}
	free(u);
}

static void new_unmanaged(struct pc_server *server, struct wlr_xwayland_surface *xs)
{
	struct pc_unmanaged *u = calloc(1, sizeof(*u));
	u->server = server;
	u->xs = xs;
	u->associate.notify = um_associate;
	wl_signal_add(&xs->events.associate, &u->associate);
	u->dissociate.notify = um_dissociate;
	wl_signal_add(&xs->events.dissociate, &u->dissociate);
	u->destroy.notify = um_destroy;
	wl_signal_add(&xs->events.destroy, &u->destroy);
	u->request_configure.notify = um_request_configure;
	wl_signal_add(&xs->events.request_configure, &u->request_configure);
	u->set_geometry.notify = um_set_geometry;
	wl_signal_add(&xs->events.set_geometry, &u->set_geometry);
}

/* --------------------------------------------------------- normal windows */

static bool wants_decorations(struct wlr_xwayland_surface *xs)
{
	return xs->decorations == WLR_XWAYLAND_SURFACE_DECORATIONS_ALL;
}

static void x_commit(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, commit);
	struct wlr_surface *s = view->xsurface->surface;
	if (s->current.width > 0 && s->current.height > 0) {
		pc_view_size_changed(view, s->current.width, s->current.height);
	}
}

static void x_map(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, map);
	struct wlr_xwayland_surface *xs = view->xsurface;
	view->x11_surface_tree = wlr_scene_subsurface_tree_create(view->surface_tree, xs->surface);
	view->w = xs->width;
	view->h = xs->height;
	view->ssd = wants_decorations(xs);
	view->commit.notify = x_commit;
	wl_signal_add(&xs->surface->events.commit, &view->commit);
	pc_view_mapped(view);
}

static void x_unmap(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, unmap);
	pc_view_unmapped(view);
	wl_list_remove(&view->commit.link);
	if (view->x11_surface_tree) {
		wlr_scene_node_destroy(&view->x11_surface_tree->node);
		view->x11_surface_tree = NULL;
	}
}

static void x_associate(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, associate);
	view->map.notify = x_map;
	wl_signal_add(&view->xsurface->surface->events.map, &view->map);
	view->unmap.notify = x_unmap;
	wl_signal_add(&view->xsurface->surface->events.unmap, &view->unmap);
}

static void x_dissociate(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, dissociate);
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
}

static void x_request_configure(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_configure);
	struct wlr_xwayland_surface_configure_event *ev = data;
	if (!view->mapped) {
		wlr_xwayland_surface_configure(view->xsurface, ev->x, ev->y, ev->width, ev->height);
		return;
	}
	if (view->maximized || view->fullscreen || view->snap != PC_SNAP_NONE) {
		/* keep our size; tell the program again */
		pc_view_set_box(view, view->x, view->y, view->w, view->h);
		return;
	}
	pc_view_set_box(view, view->x, view->y, ev->width, ev->height);
}

static void x_request_activate(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_activate);
	if (view->mapped) {
		pc_view_focus(view);
	}
}

static void x_request_move(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_move);
	pc_begin_interactive(view, PC_CURSOR_MOVE, 0);
}

static void x_request_resize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_resize);
	struct wlr_xwayland_resize_event *ev = data;
	pc_begin_interactive(view, PC_CURSOR_RESIZE, ev->edges);
}

static void x_request_maximize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_maximize);
	if (view->mapped) {
		struct wlr_xwayland_surface *xs = view->xsurface;
		pc_view_maximize(view, xs->maximized_horz && xs->maximized_vert);
	}
}

static void x_request_minimize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_minimize);
	struct wlr_xwayland_minimize_event *ev = data;
	if (view->mapped) {
		if (ev->minimize) {
			pc_view_minimize(view, true);
		} else {
			pc_view_focus(view);
		}
	}
}

static void x_request_fullscreen(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_fullscreen);
	if (view->mapped) {
		pc_view_fullscreen(view, view->xsurface->fullscreen);
	}
}

static void x_set_title(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, set_title);
	pc_view_title_changed(view);
}

static void x_set_class(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, set_app_id);
	pc_view_title_changed(view);
}

static void x_set_decorations(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, set_decorations);
	pc_view_set_ssd(view, wants_decorations(view->xsurface));
}

static void x_destroy(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, destroy);
	if (view->xsurface->surface) {
		wl_list_remove(&view->map.link);
		wl_list_remove(&view->unmap.link);
	}
	wl_list_remove(&view->associate.link);
	wl_list_remove(&view->dissociate.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_configure.link);
	wl_list_remove(&view->request_activate.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_minimize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_app_id.link);
	wl_list_remove(&view->set_decorations.link);
	pc_view_finish_common(view);
	free(view);
}

static void new_xwayland_surface(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_xwayland_surface);
	struct wlr_xwayland_surface *xs = data;
	if (xs->override_redirect) {
		new_unmanaged(server, xs);
		return;
	}
	struct pc_view *view = calloc(1, sizeof(*view));
	view->server = server;
	view->type = PC_VIEW_X11;
	view->xsurface = xs;
	view->tree = wlr_scene_tree_create(server->view_tree);
	view->surface_tree = wlr_scene_tree_create(view->tree);
	pc_view_init_common(view);
	xs->data = view;

	view->associate.notify = x_associate;
	wl_signal_add(&xs->events.associate, &view->associate);
	view->dissociate.notify = x_dissociate;
	wl_signal_add(&xs->events.dissociate, &view->dissociate);
	view->destroy.notify = x_destroy;
	wl_signal_add(&xs->events.destroy, &view->destroy);
	view->request_configure.notify = x_request_configure;
	wl_signal_add(&xs->events.request_configure, &view->request_configure);
	view->request_activate.notify = x_request_activate;
	wl_signal_add(&xs->events.request_activate, &view->request_activate);
	view->request_move.notify = x_request_move;
	wl_signal_add(&xs->events.request_move, &view->request_move);
	view->request_resize.notify = x_request_resize;
	wl_signal_add(&xs->events.request_resize, &view->request_resize);
	view->request_maximize.notify = x_request_maximize;
	wl_signal_add(&xs->events.request_maximize, &view->request_maximize);
	view->request_minimize.notify = x_request_minimize;
	wl_signal_add(&xs->events.request_minimize, &view->request_minimize);
	view->request_fullscreen.notify = x_request_fullscreen;
	wl_signal_add(&xs->events.request_fullscreen, &view->request_fullscreen);
	view->set_title.notify = x_set_title;
	wl_signal_add(&xs->events.set_title, &view->set_title);
	view->set_app_id.notify = x_set_class;
	wl_signal_add(&xs->events.set_class, &view->set_app_id);
	view->set_decorations.notify = x_set_decorations;
	wl_signal_add(&xs->events.set_decorations, &view->set_decorations);
}

static void xwayland_ready(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, xwayland_ready);
	wlr_xwayland_set_seat(server->xwayland, server->seat);
	/* the default arrow for X11 programs that set no cursor */
	struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(server->cursor_mgr, "default", 1);
	if (xc) {
		struct wlr_xcursor_image *img = xc->images[0];
		wlr_xwayland_set_cursor(server->xwayland, img->buffer, img->width * 4,
			img->width, img->height, img->hotspot_x, img->hotspot_y);
	}
}

void pc_xwayland_init(struct pc_server *server)
{
	server->xwayland = wlr_xwayland_create(server->display, server->compositor, true);
	if (!server->xwayland) {
		wlr_log(WLR_ERROR, "Xwayland is not available; X11 programs will not start");
		unsetenv("DISPLAY");
		return;
	}
	server->xwayland_ready.notify = xwayland_ready;
	wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
	server->new_xwayland_surface.notify = new_xwayland_surface;
	wl_signal_add(&server->xwayland->events.new_surface, &server->new_xwayland_surface);
	setenv("DISPLAY", server->xwayland->display_name, true);
	wlr_log(WLR_INFO, "Xwayland on DISPLAY=%s (starts when needed)",
		server->xwayland->display_name);
}

void pc_xwayland_finish(struct pc_server *server)
{
	if (server->xwayland) {
		wl_list_remove(&server->xwayland_ready.link);
		wl_list_remove(&server->new_xwayland_surface.link);
		wlr_xwayland_destroy(server->xwayland);
		server->xwayland = NULL;
	}
}
