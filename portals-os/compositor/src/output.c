/*
 * Screens and the layer shell.
 *
 * Screens are placed left to right in the order they appear unless
 * compositor.conf gives "output.NAME.position". Layer-shell surfaces (the
 * Portals taskbar, Start menu, Quick Settings, wallpaper, notifications) sit
 * in four layers: background and bottom below windows, top and overlay
 * above. A surface with an "exclusive zone" (the taskbar) shrinks the
 * screen's usable area, which maximised and snapped windows then fill.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <time.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "server.h"

struct pc_output *pc_output_for_wlr(struct pc_server *server, struct wlr_output *o)
{
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->wlr_output == o) {
			return out;
		}
	}
	return NULL;
}

struct pc_output *pc_output_at(struct pc_server *server, double lx, double ly)
{
	struct wlr_output *o = wlr_output_layout_output_at(server->output_layout, lx, ly);
	if (!o) {
		/* off every screen: use the closest one */
		double cx, cy;
		wlr_output_layout_closest_point(server->output_layout, NULL, lx, ly, &cx, &cy);
		o = wlr_output_layout_output_at(server->output_layout, cx, cy);
	}
	struct pc_output *out = o ? pc_output_for_wlr(server, o) : NULL;
	if (out && out->in_layout) {
		return out;
	}
	wl_list_for_each(out, &server->outputs, link) {
		if (out->in_layout) {
			return out;
		}
	}
	return NULL;
}

float pc_max_scale(struct pc_server *server)
{
	float s = 1;
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->in_layout && out->wlr_output->scale > s) {
			s = out->wlr_output->scale;
		}
	}
	return s;
}

static void output_frame(struct wl_listener *listener, void *data)
{
	struct pc_output *out = wl_container_of(listener, out, frame);
	struct wlr_scene_output *so =
		wlr_scene_get_scene_output(out->server->scene, out->wlr_output);
	if (!so) {
		return;
	}
	if (!pc_output_commit_tearing(out, so)) {
		wlr_scene_output_commit(so, NULL);
	}
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(so, &now);
}

static void output_request_state(struct wl_listener *listener, void *data)
{
	struct pc_output *out = wl_container_of(listener, out, request_state);
	const struct wlr_output_event_request_state *event = data;
	wlr_output_commit_state(out->wlr_output, event->state);
	pc_arrange_all(out->server);
}

static void output_destroy(struct wl_listener *listener, void *data)
{
	struct pc_output *out = wl_container_of(listener, out, destroy);
	struct pc_server *server = out->server;
	/* Shell surfaces on this screen are closed (the shell makes new ones for
	 * the screens that are left). */
	struct pc_layer *l, *tmp;
	wl_list_for_each_safe(l, tmp, &server->layers, link) {
		if (l->layer_surface->output == out->wlr_output) {
			wlr_layer_surface_v1_destroy(l->layer_surface);
		}
	}
	wl_list_remove(&out->frame.link);
	wl_list_remove(&out->request_state.link);
	wl_list_remove(&out->destroy.link);
	wl_list_remove(&out->link);
	if (!server->shutting_down) {   /* at exit the scene is already gone */
		if (out->lock_cover) {
			wlr_scene_node_destroy(&out->lock_cover->node);
		}
		if (out->lock_notice) {
			wlr_scene_node_destroy(&out->lock_notice->node);
		}
	}
	free(out);
	/* Windows on the screen that went away move to the remaining ones. */
	pc_arrange_all(server);
	pc_lock_arrange(server);
	pc_display_update(server);
}

/* Picks a mode: the configured one if the screen offers it (or any size on
 * the headless/nested backends), else the screen's preferred mode. */
static void apply_rule(struct pc_server *server, struct wlr_output *o,
		struct wlr_output_state *state, const struct pc_output_rule *rule)
{
	struct wlr_output_mode *mode = wlr_output_preferred_mode(o);
	if (rule && rule->width > 0) {
		struct wlr_output_mode *m, *best = NULL;
		wl_list_for_each(m, &o->modes, link) {
			if (m->width == rule->width && m->height == rule->height &&
					(!rule->refresh_mhz || abs(m->refresh - rule->refresh_mhz) < 1500) &&
					(!best || m->refresh > best->refresh)) {
				best = m;
			}
		}
		if (best) {
			mode = best;
		} else if (wl_list_empty(&o->modes)) {
			wlr_output_state_set_custom_mode(state, rule->width, rule->height,
				rule->refresh_mhz);
			mode = NULL;
		} else {
			wlr_log(WLR_ERROR, "output %s has no mode %dx%d, using its preferred one",
				o->name, rule->width, rule->height);
		}
	}
	if (mode) {
		wlr_output_state_set_mode(state, mode);
	}
	double scale = rule && rule->scale > 0 ? rule->scale : server->config.scale;
	wlr_output_state_set_scale(state, (float)scale);
}

static void new_output(struct wl_listener *listener, void *data)
{
	struct pc_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *o = data;
	const struct pc_output_rule *rule = pc_config_rule_for(&server->config, o->name);

	wlr_output_init_render(o, server->allocator, server->renderer);

	struct pc_output *out = calloc(1, sizeof(*out));
	out->wlr_output = o;
	out->server = server;
	out->frame.notify = output_frame;
	wl_signal_add(&o->events.frame, &out->frame);
	out->request_state.notify = output_request_state;
	wl_signal_add(&o->events.request_state, &out->request_state);
	out->destroy.notify = output_destroy;
	wl_signal_add(&o->events.destroy, &out->destroy);
	wl_list_insert(server->outputs.prev, &out->link);

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	if (rule && rule->disabled) {
		/* kept in the list so Settings / wlr-randr can turn it on again */
		wlr_output_state_set_enabled(&state, false);
		wlr_output_commit_state(o, &state);
		wlr_output_state_finish(&state);
		wlr_log(WLR_INFO, "output %s is turned off in compositor.conf", o->name);
		pc_lock_arrange(server);
		pc_display_update(server);
		return;
	}
	wlr_output_state_set_enabled(&state, true);
	apply_rule(server, o, &state, rule);
	if (rule && rule->transform >= 0) {
		wlr_output_state_set_transform(&state, rule->transform);
	}
	pc_output_gamma_state(out, &state);
	if (!wlr_output_commit_state(o, &state)) {
		/* the configured mode failed: fall back to the preferred one */
		wlr_output_state_finish(&state);
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, true);
		struct wlr_output_mode *mode = wlr_output_preferred_mode(o);
		if (mode) {
			wlr_output_state_set_mode(&state, mode);
		}
		wlr_output_commit_state(o, &state);
	}
	wlr_output_state_finish(&state);

	pc_output_place(out, rule && rule->has_pos, rule ? rule->x : 0, rule ? rule->y : 0);

	wlr_log(WLR_INFO, "output %s: %dx%d scale %.2f", o->name, o->width, o->height,
		o->scale);
	pc_arrange_all(server);
	pc_lock_output_added(out);
	pc_display_update(server);
}

static void layout_change(struct wl_listener *listener, void *data)
{
	struct pc_server *server = wl_container_of(listener, server, layout_change);
	pc_arrange_all(server);
	pc_lock_arrange(server);
	pc_display_update(server);
}

void pc_output_init(struct pc_server *server)
{
	wl_list_init(&server->outputs);
	server->output_layout = wlr_output_layout_create(server->display);
	server->new_output.notify = new_output;
	wl_signal_add(&server->backend->events.new_output, &server->new_output);
	server->layout_change.notify = layout_change;
	wl_signal_add(&server->output_layout->events.change, &server->layout_change);
}

/* ------------------------------------------------------------ layer shell */

static void arrange_layer(struct pc_output *out, enum zwlr_layer_shell_v1_layer layer,
		bool exclusive_pass)
{
	struct pc_layer *l;
	wl_list_for_each(l, &out->server->layers, link) {
		struct wlr_layer_surface_v1 *ls = l->layer_surface;
		if (ls->output != out->wlr_output || ls->current.layer != layer ||
				!ls->initialized) {
			continue;
		}
		/* Surfaces with an exclusive zone go first so the others fit around them. */
		if ((ls->current.exclusive_zone > 0) != exclusive_pass) {
			continue;
		}
		wlr_scene_layer_surface_v1_configure(l->scene, &out->full, &out->usable);
		/* popups follow the surface */
		wlr_scene_node_set_position(&l->popups->node, l->scene->tree->node.x,
			l->scene->tree->node.y);
	}
}

void pc_arrange_layers(struct pc_output *out)
{
	if (out->server->shutting_down || !out->in_layout) {
		return;
	}
	struct wlr_box full;
	wlr_output_layout_get_box(out->server->output_layout, out->wlr_output, &full);
	out->full = full;
	struct wlr_box old = out->usable;
	out->usable = full;
	static const enum zwlr_layer_shell_v1_layer order[] = {
		ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
		ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
	};
	for (int pass = 1; pass >= 0; pass--) {
		for (int i = 0; i < 4; i++) {
			arrange_layer(out, order[i], pass);
		}
	}
	if (!wlr_box_equal(&old, &out->usable)) {
		pc_view_refit_all(out->server);
	}
}

void pc_arrange_all(struct pc_server *server)
{
	if (server->shutting_down) {
		return;
	}
	/* the desktop colour covers every screen */
	struct wlr_box all;
	wlr_output_layout_get_box(server->output_layout, NULL, &all);
	wlr_scene_node_set_position(&server->background->node, all.x, all.y);
	wlr_scene_rect_set_size(server->background, all.width, all.height);

	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		pc_arrange_layers(out);
	}
	pc_view_refit_all(server);
}

static void layer_update_focus(struct pc_server *server)
{
	/* The topmost mapped surface that asks for exclusive keyboard focus
	 * (a lock screen, an open Start menu) gets it. */
	struct pc_layer *l, *want = NULL;
	wl_list_for_each(l, &server->layers, link) {
		struct wlr_layer_surface_v1 *ls = l->layer_surface;
		if (!l->mapped || ls->current.keyboard_interactive !=
				ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE ||
				ls->current.layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
			continue;
		}
		if (!want || ls->current.layer > want->layer_surface->current.layer) {
			want = l;
		}
	}
	if (want) {
		pc_focus_layer(server, want);
	} else if (server->focused_layer && (!server->focused_layer->mapped ||
			server->focused_layer->layer_surface->current.keyboard_interactive ==
			ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)) {
		pc_focus_layer(server, NULL);
	}
}

static struct pc_output *layer_output(struct pc_layer *l)
{
	return pc_output_for_wlr(l->server, l->layer_surface->output);
}

static void layer_map(struct wl_listener *listener, void *data)
{
	struct pc_layer *l = wl_container_of(listener, l, map);
	l->mapped = true;
	struct pc_output *out = layer_output(l);
	if (out) {
		pc_arrange_layers(out);
	}
	layer_update_focus(l->server);
}

static void layer_unmap(struct wl_listener *listener, void *data)
{
	struct pc_layer *l = wl_container_of(listener, l, unmap);
	l->mapped = false;
	struct pc_output *out = layer_output(l);
	if (out) {
		pc_arrange_layers(out);
	}
	if (l->server->focused_layer == l) {
		pc_focus_layer(l->server, NULL);
	}
	layer_update_focus(l->server);
}

static void layer_commit(struct wl_listener *listener, void *data)
{
	struct pc_layer *l = wl_container_of(listener, l, commit);
	struct wlr_layer_surface_v1 *ls = l->layer_surface;
	struct pc_server *server = l->server;
	if (!ls->output) {
		return;
	}
	if (ls->current.committed & WLR_LAYER_SURFACE_V1_STATE_LAYER) {
		/* the client moved itself to another layer */
		wlr_scene_node_reparent(&l->scene->tree->node,
			server->layer_tree[ls->current.layer]);
	}
	if (ls->initial_commit || ls->current.committed || ls->surface->mapped != l->mapped) {
		struct pc_output *out = layer_output(l);
		if (out) {
			pc_arrange_layers(out);
		}
		if (ls->current.committed & WLR_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY) {
			layer_update_focus(server);
		}
	}
}

static void layer_destroy(struct wl_listener *listener, void *data)
{
	struct pc_layer *l = wl_container_of(listener, l, destroy);
	struct pc_server *server = l->server;
	if (server->focused_layer == l) {
		server->focused_layer = NULL;
	}
	wl_list_remove(&l->link);
	wl_list_remove(&l->map.link);
	wl_list_remove(&l->unmap.link);
	wl_list_remove(&l->commit.link);
	wl_list_remove(&l->destroy.link);
	wl_list_remove(&l->new_popup.link);
	wlr_scene_node_destroy(&l->popups->node);
	struct pc_output *out = pc_output_for_wlr(server, l->layer_surface->output);
	free(l);
	if (out) {
		pc_arrange_layers(out);
	}
	pc_update_keyboard_focus(server);
}

/* Popups of the shell (right-click menus on the taskbar, etc.). */
struct pc_layer_popup {
	struct wlr_xdg_popup *popup;
	struct pc_layer *layer;
	struct wl_listener commit, destroy;
};

static void layer_popup_commit(struct wl_listener *listener, void *data)
{
	struct pc_layer_popup *p = wl_container_of(listener, p, commit);
	if (!p->popup->base->initial_commit) {
		return;
	}
	/* keep the menu on the shell's screen */
	struct pc_output *out = layer_output(p->layer);
	if (out) {
		struct wlr_box box = out->full;
		box.x -= p->layer->scene->tree->node.x;
		box.y -= p->layer->scene->tree->node.y;
		wlr_xdg_popup_unconstrain_from_box(p->popup, &box);
	}
	wlr_xdg_surface_schedule_configure(p->popup->base);
}

static void layer_popup_destroy(struct wl_listener *listener, void *data)
{
	struct pc_layer_popup *p = wl_container_of(listener, p, destroy);
	wl_list_remove(&p->commit.link);
	wl_list_remove(&p->destroy.link);
	free(p);
}

static void layer_new_popup(struct wl_listener *listener, void *data)
{
	struct pc_layer *l = wl_container_of(listener, l, new_popup);
	struct wlr_xdg_popup *popup = data;
	struct pc_layer_popup *p = calloc(1, sizeof(*p));
	p->popup = popup;
	p->layer = l;
	/* Popups go above everything so a taskbar menu is never hidden by a
	 * window; the tree follows the layer surface's position. */
	struct wlr_scene_tree *tree = wlr_scene_xdg_surface_create(l->popups, popup->base);
	popup->base->data = tree;
	tree->node.data = &l->owner;
	p->commit.notify = layer_popup_commit;
	wl_signal_add(&popup->base->surface->events.commit, &p->commit);
	p->destroy.notify = layer_popup_destroy;
	wl_signal_add(&popup->events.destroy, &p->destroy);
}

static void new_layer_surface(struct wl_listener *listener, void *data)
{
	struct pc_server *server = wl_container_of(listener, server, new_layer_surface);
	struct wlr_layer_surface_v1 *ls = data;
	if (!ls->output) {
		/* the client lets us choose: the screen under the pointer */
		struct pc_output *out = pc_output_at(server, server->cursor->x, server->cursor->y);
		if (!out) {
			wlr_layer_surface_v1_destroy(ls);
			return;
		}
		ls->output = out->wlr_output;
	}
	struct pc_layer *l = calloc(1, sizeof(*l));
	l->server = server;
	l->layer_surface = ls;
	l->owner = (struct pc_owner){ PC_OWNER_LAYER, l };
	l->scene = wlr_scene_layer_surface_v1_create(server->layer_tree[ls->pending.layer], ls);
	l->scene->tree->node.data = &l->owner;
	l->popups = wlr_scene_tree_create(server->ui_tree);
	ls->data = l;

	l->map.notify = layer_map;
	wl_signal_add(&ls->surface->events.map, &l->map);
	l->unmap.notify = layer_unmap;
	wl_signal_add(&ls->surface->events.unmap, &l->unmap);
	l->commit.notify = layer_commit;
	wl_signal_add(&ls->surface->events.commit, &l->commit);
	l->destroy.notify = layer_destroy;
	wl_signal_add(&ls->events.destroy, &l->destroy);
	l->new_popup.notify = layer_new_popup;
	wl_signal_add(&ls->events.new_popup, &l->new_popup);
	wl_list_insert(&server->layers, &l->link);
}

void pc_layer_init(struct pc_server *server)
{
	wl_list_init(&server->layers);
	server->layer_shell = wlr_layer_shell_v1_create(server->display, 4);
	server->new_layer_surface.notify = new_layer_surface;
	wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);
}
