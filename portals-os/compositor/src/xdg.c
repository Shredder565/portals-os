/*
 * Wayland application windows (xdg-shell), their popups and menus, and who
 * draws the title bar (xdg-decoration and KDE's older server-decoration).
 * By default we draw it ("server-side"); a client that does not ask (GTK)
 * draws its own.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "server.h"

static struct pc_view *view_of_toplevel(struct wlr_xdg_toplevel *toplevel)
{
	if (!toplevel || !toplevel->base->data) {
		return NULL;
	}
	struct wlr_scene_tree *tree = toplevel->base->data;
	struct pc_owner *owner = tree->node.data;
	return owner && owner->type == PC_OWNER_VIEW ? owner->ptr : NULL;
}

static void update_geometry(struct pc_view *view)
{
	struct wlr_box geo;
	wlr_xdg_surface_get_geometry(view->xdg->base, &geo);
	/* a client's drop shadow lies outside its "window geometry" */
	wlr_scene_node_set_position(&view->surface_tree->node, -geo.x, -geo.y);
	pc_view_size_changed(view, geo.width, geo.height);
}

/* ---------------------------------------------------------- decorations */

struct pc_xdg_deco {
	struct wlr_xdg_toplevel_decoration_v1 *deco;
	struct pc_view *view;
	struct wl_listener request_mode, destroy;
};

static void apply_deco_mode(struct pc_view *view)
{
	struct wlr_xdg_toplevel_decoration_v1 *deco = view->xdg_decoration;
	if (!deco || !view->xdg->base->initialized) {
		return;
	}
	enum wlr_xdg_toplevel_decoration_v1_mode mode =
		WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
	if (!view->server->config.server_side_decorations &&
			deco->requested_mode != WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE) {
		mode = deco->requested_mode;
	}
	wlr_xdg_toplevel_decoration_v1_set_mode(deco, mode);
	pc_view_set_ssd(view, mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}

static void deco_request_mode(struct wl_listener *l, void *data)
{
	struct pc_xdg_deco *d = wl_container_of(l, d, request_mode);
	if (d->view) {
		apply_deco_mode(d->view);
	}
}

static void deco_destroy(struct wl_listener *l, void *data)
{
	struct pc_xdg_deco *d = wl_container_of(l, d, destroy);
	if (d->view) {
		d->view->xdg_decoration = NULL;
		pc_view_set_ssd(d->view, false);
	}
	wl_list_remove(&d->request_mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void new_xdg_decoration(struct wl_listener *l, void *data)
{
	struct wlr_xdg_toplevel_decoration_v1 *deco = data;
	struct pc_view *view = view_of_toplevel(deco->toplevel);
	struct pc_xdg_deco *d = calloc(1, sizeof(*d));
	d->deco = deco;
	d->view = view;
	deco->data = d;
	d->request_mode.notify = deco_request_mode;
	wl_signal_add(&deco->events.request_mode, &d->request_mode);
	d->destroy.notify = deco_destroy;
	wl_signal_add(&deco->events.destroy, &d->destroy);
	if (view) {
		view->xdg_decoration = deco;
		apply_deco_mode(view);
	}
}

/* KDE server-decoration (older Qt/KDE programs). */
struct pc_kde_deco {
	struct wlr_server_decoration *deco;
	struct wl_listener mode, destroy;
};

static void kde_deco_mode(struct wl_listener *l, void *data)
{
	struct pc_kde_deco *d = wl_container_of(l, d, mode);
	struct wlr_xdg_toplevel *t = wlr_xdg_toplevel_try_from_wlr_surface(d->deco->surface);
	struct pc_view *view = view_of_toplevel(t);
	if (view && !view->xdg_decoration) {
		pc_view_set_ssd(view, d->deco->mode == WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
	}
}

static void kde_deco_destroy(struct wl_listener *l, void *data)
{
	struct pc_kde_deco *d = wl_container_of(l, d, destroy);
	wl_list_remove(&d->mode.link);
	wl_list_remove(&d->destroy.link);
	free(d);
}

static void new_kde_decoration(struct wl_listener *l, void *data)
{
	struct pc_kde_deco *d = calloc(1, sizeof(*d));
	d->deco = data;
	d->mode.notify = kde_deco_mode;
	wl_signal_add(&d->deco->events.mode, &d->mode);
	d->destroy.notify = kde_deco_destroy;
	wl_signal_add(&d->deco->events.destroy, &d->destroy);
	kde_deco_mode(&d->mode, NULL);
}

/* ------------------------------------------------------------ toplevels */

static void xdg_map(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, map);
	update_geometry(view);
	pc_view_mapped(view);
}

static void xdg_unmap(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, unmap);
	pc_view_unmapped(view);
}

static void xdg_commit(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, commit);
	struct wlr_xdg_toplevel *t = view->xdg;
	if (t->base->initial_commit) {
		/* First commit: answer with a configure. Size 0x0 = "you choose";
		 * we place the window when it maps. */
		wlr_xdg_toplevel_set_wm_capabilities(t,
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE |
			WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
		wlr_xdg_toplevel_set_size(t, 0, 0);
		apply_deco_mode(view);
		return;
	}
	if (t->base->surface->mapped) {
		update_geometry(view);
	}
}

static void xdg_destroy(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, destroy);
	if (view->xdg_decoration) {
		struct pc_xdg_deco *d = view->xdg_decoration->data;
		if (d) {
			d->view = NULL;
		}
	}
	wl_list_remove(&view->map.link);
	wl_list_remove(&view->unmap.link);
	wl_list_remove(&view->commit.link);
	wl_list_remove(&view->destroy.link);
	wl_list_remove(&view->request_move.link);
	wl_list_remove(&view->request_resize.link);
	wl_list_remove(&view->request_maximize.link);
	wl_list_remove(&view->request_minimize.link);
	wl_list_remove(&view->request_fullscreen.link);
	wl_list_remove(&view->set_title.link);
	wl_list_remove(&view->set_app_id.link);
	view->xdg->base->data = NULL;
	pc_view_finish_common(view);
	free(view);
}

static void xdg_request_move(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_move);
	pc_begin_interactive(view, PC_CURSOR_MOVE, 0);
}

static void xdg_request_resize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_resize);
	struct wlr_xdg_toplevel_resize_event *ev = data;
	pc_begin_interactive(view, PC_CURSOR_RESIZE, ev->edges);
}

static void xdg_request_maximize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_maximize);
	if (!view->xdg->base->initialized) {
		return;
	}
	if (!view->mapped) {
		wlr_xdg_surface_schedule_configure(view->xdg->base);
		return;
	}
	pc_view_maximize(view, view->xdg->requested.maximized);
}

static void xdg_request_fullscreen(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_fullscreen);
	if (!view->xdg->base->initialized) {
		return;
	}
	if (!view->mapped) {
		wlr_xdg_surface_schedule_configure(view->xdg->base);
		return;
	}
	pc_view_fullscreen(view, view->xdg->requested.fullscreen);
}

static void xdg_request_minimize(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, request_minimize);
	if (view->mapped) {
		pc_view_minimize(view, true);
	}
}

static void xdg_set_title(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, set_title);
	pc_view_title_changed(view);
}

static void xdg_set_app_id(struct wl_listener *l, void *data)
{
	struct pc_view *view = wl_container_of(l, view, set_app_id);
	pc_view_title_changed(view);
}

static void new_xdg_toplevel(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_xdg_toplevel);
	struct wlr_xdg_toplevel *t = data;
	struct pc_view *view = calloc(1, sizeof(*view));
	view->server = server;
	view->type = PC_VIEW_XDG;
	view->xdg = t;
	view->tree = wlr_scene_tree_create(server->view_tree);
	view->surface_tree = wlr_scene_xdg_surface_create(view->tree, t->base);
	t->base->data = view->surface_tree;
	pc_view_init_common(view);
	view->surface_tree->node.data = &view->owner;

	view->map.notify = xdg_map;
	wl_signal_add(&t->base->surface->events.map, &view->map);
	view->unmap.notify = xdg_unmap;
	wl_signal_add(&t->base->surface->events.unmap, &view->unmap);
	view->commit.notify = xdg_commit;
	wl_signal_add(&t->base->surface->events.commit, &view->commit);
	view->destroy.notify = xdg_destroy;
	wl_signal_add(&t->events.destroy, &view->destroy);
	view->request_move.notify = xdg_request_move;
	wl_signal_add(&t->events.request_move, &view->request_move);
	view->request_resize.notify = xdg_request_resize;
	wl_signal_add(&t->events.request_resize, &view->request_resize);
	view->request_maximize.notify = xdg_request_maximize;
	wl_signal_add(&t->events.request_maximize, &view->request_maximize);
	view->request_minimize.notify = xdg_request_minimize;
	wl_signal_add(&t->events.request_minimize, &view->request_minimize);
	view->request_fullscreen.notify = xdg_request_fullscreen;
	wl_signal_add(&t->events.request_fullscreen, &view->request_fullscreen);
	view->set_title.notify = xdg_set_title;
	wl_signal_add(&t->events.set_title, &view->set_title);
	view->set_app_id.notify = xdg_set_app_id;
	wl_signal_add(&t->events.set_app_id, &view->set_app_id);
}

/* --------------------------------------------------------------- popups */

struct pc_popup {
	struct wlr_xdg_popup *popup;
	struct pc_server *server;
	struct wl_listener commit, destroy;
};

static void popup_commit(struct wl_listener *l, void *data)
{
	struct pc_popup *p = wl_container_of(l, p, commit);
	if (!p->popup->base->initial_commit) {
		return;
	}
	/* Find the window this menu belongs to and keep the menu on its screen. */
	struct wlr_surface *s = p->popup->parent;
	struct wlr_xdg_popup *up;
	while (s) {
		struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(s);
		if (!xs || xs->role != WLR_XDG_SURFACE_ROLE_POPUP) {
			break;
		}
		up = xs->popup;
		s = up->parent;
	}
	struct pc_view *view = pc_view_from_surface(p->server, s);
	if (view) {
		struct pc_output *out = pc_output_of_view(view);
		int sx, sy;
		wlr_scene_node_coords(&view->surface_tree->node, &sx, &sy);
		if (out) {
			struct wlr_box box = out->full;
			box.x -= sx;
			box.y -= sy;
			wlr_xdg_popup_unconstrain_from_box(p->popup, &box);
		}
	}
	wlr_xdg_surface_schedule_configure(p->popup->base);
}

static void popup_destroy(struct wl_listener *l, void *data)
{
	struct pc_popup *p = wl_container_of(l, p, destroy);
	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->destroy.link);
	free(p);
}

static void new_xdg_popup(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_xdg_popup);
	struct wlr_xdg_popup *popup = data;
	if (!popup->parent) {
		return; /* a layer-shell popup: output.c handles it */
	}
	struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(popup->parent);
	if (!parent || !parent->data) {
		return;
	}
	struct pc_popup *p = calloc(1, sizeof(*p));
	p->popup = popup;
	p->server = server;
	struct wlr_scene_tree *parent_tree = parent->data;
	popup->base->data = wlr_scene_xdg_surface_create(parent_tree, popup->base);
	p->commit.notify = popup_commit;
	wl_signal_add(&popup->base->surface->events.commit, &p->commit);
	p->destroy.notify = popup_destroy;
	wl_signal_add(&popup->events.destroy, &p->destroy);
}

/* ----------------------------------------------------------- activation */

static void request_activate(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, request_activate);
	struct wlr_xdg_activation_v1_request_activate_event *ev = data;
	struct pc_view *view = pc_view_from_surface(server, ev->surface);
	/* Only when the request comes from a real click or key press (a token
	 * tied to the seat); this stops windows stealing focus on their own. */
	if (view && view->mapped && ev->token->seat) {
		pc_view_focus(view);
	}
}

void pc_xdg_init(struct pc_server *server)
{
	wl_list_init(&server->views);
	server->xdg_shell = wlr_xdg_shell_create(server->display, 6);
	server->new_xdg_toplevel.notify = new_xdg_toplevel;
	wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);
	server->new_xdg_popup.notify = new_xdg_popup;
	wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);

	server->xdg_deco_mgr = wlr_xdg_decoration_manager_v1_create(server->display);
	server->new_xdg_decoration.notify = new_xdg_decoration;
	wl_signal_add(&server->xdg_deco_mgr->events.new_toplevel_decoration,
		&server->new_xdg_decoration);

	server->kde_deco_mgr = wlr_server_decoration_manager_create(server->display);
	wlr_server_decoration_manager_set_default_mode(server->kde_deco_mgr,
		server->config.server_side_decorations
			? WLR_SERVER_DECORATION_MANAGER_MODE_SERVER
			: WLR_SERVER_DECORATION_MANAGER_MODE_CLIENT);
	static struct wl_listener kde_new;
	kde_new.notify = new_kde_decoration;
	wl_signal_add(&server->kde_deco_mgr->events.new_decoration, &kde_new);

	server->activation = wlr_xdg_activation_v1_create(server->display);
	server->request_activate.notify = request_activate;
	wl_signal_add(&server->activation->events.request_activate, &server->request_activate);
}
