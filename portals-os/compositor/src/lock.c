/*
 * The lock screen (ext-session-lock-v1).
 *
 * Locking hides the desktop at once: every scene tree except ours is turned
 * off and each screen gets a solid cover, so nothing of the desktop is ever
 * drawn, captured (screencopy) or given input while locked. The lock screen
 * program (lock_command, default portals-lock) draws the clock and the
 * password box on lock surfaces above the cover.
 *
 * If the lock screen program dies, the session stays locked: the cover shows
 * "This PC is locked" and the program is started again (lock_restart; a key
 * press or click also starts it). Only the program unlocking through the
 * protocol (after checking the password) ends the lock, or, when no lock
 * screen runs at all, "loginctl unlock-session" (lock_logind_unlock).
 *
 * Locks come from: Win+L, logind's Lock signal (loginctl lock-session), the
 * idle timer (lock_after), before suspend (logind PrepareForSleep), or a lock
 * screen program that the user starts itself (it asks for the lock).
 */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/util/log.h>
#include "server.h"

/* colour of the cover: the darkest Portals brown */
static const float cover_color[4] = { 0x1A / 255.0f, 0x11 / 255.0f, 0x0B / 255.0f, 1 };

struct pc_lock_surface {
	struct wl_list link;
	struct pc_server *server;
	struct pc_owner owner;
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wlr_scene_tree *tree;
	struct wl_listener map, destroy, output_commit;
};

const char *pc_lock_state(struct pc_server *server)
{
	if (!server->locked) {
		return "unlocked";
	}
	return server->lock ? "locked" : "locked-no-locker";
}

/* --------------------------------------------------------- the cover */

static void show_desktop(struct pc_server *server, bool on)
{
	struct wlr_scene_node *node;
	wl_list_for_each(node, &server->scene->tree.children, link) {
		if (node != &server->lock_tree->node) {
			wlr_scene_node_set_enabled(node, on);
		}
	}
	wlr_scene_node_set_enabled(&server->lock_tree->node, !on);
	wlr_scene_node_raise_to_top(&server->lock_tree->node);
}

static void update_notice(struct pc_output *out)
{
	struct pc_server *server = out->server;
	bool want = server->locked && !server->lock && out->in_layout;
	if (!want) {
		if (out->lock_notice) {
			wlr_scene_node_destroy(&out->lock_notice->node);
			out->lock_notice = NULL;
		}
		return;
	}
	int w = out->full.width, h = 160;
	float scale = out->wlr_output->scale;
	struct wlr_buffer *buf = pc_draw_lock_notice(server, w, h, scale);
	if (!buf) {
		return;
	}
	if (!out->lock_notice) {
		out->lock_notice = wlr_scene_buffer_create(server->lock_tree, NULL);
	}
	wlr_scene_buffer_set_buffer(out->lock_notice, buf);
	wlr_buffer_drop(buf);
	wlr_scene_buffer_set_dest_size(out->lock_notice, w, h);
	wlr_scene_node_set_position(&out->lock_notice->node, out->full.x,
		out->full.y + (out->full.height - h) / 2);
}

/* Covers follow the screens (called when screens change). */
void pc_lock_arrange(struct pc_server *server)
{
	if (server->shutting_down) {
		return;
	}
	struct pc_output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (!out->lock_cover) {
			out->lock_cover = wlr_scene_rect_create(server->lock_tree, 0, 0, cover_color);
			wlr_scene_node_lower_to_bottom(&out->lock_cover->node);
		}
		wlr_scene_node_set_enabled(&out->lock_cover->node, out->in_layout);
		wlr_scene_node_set_position(&out->lock_cover->node, out->full.x, out->full.y);
		wlr_scene_rect_set_size(out->lock_cover, out->full.width, out->full.height);
		update_notice(out);
	}
	/* lock surfaces follow their screens */
	struct pc_lock_surface *ls;
	wl_list_for_each(ls, &server->lock_surfaces, link) {
		struct pc_output *o = pc_output_for_wlr(server, ls->lock_surface->output);
		if (o) {
			wlr_scene_node_set_position(&ls->tree->node, o->full.x, o->full.y);
			if (o->full.width > 0 && ((int)ls->lock_surface->pending.width != o->full.width ||
					(int)ls->lock_surface->pending.height != o->full.height)) {
				wlr_session_lock_surface_v1_configure(ls->lock_surface,
					o->full.width, o->full.height);
			}
		}
	}
}

void pc_lock_output_added(struct pc_output *out)
{
	pc_lock_arrange(out->server);
}

/* ------------------------------------------------------ the locker */

static void spawn_locker(struct pc_server *server)
{
	if (server->locker_pid > 0 || !server->config.lock_command[0]) {
		return;
	}
	long now = pc_monotonic_seconds();
	if (now - server->locker_restart_window > 30) {
		server->locker_restart_window = now;
		server->locker_restarts = 0;
	}
	server->locker_restarts++;
	server->locker_pid = pc_spawn(server, server->config.lock_command, "locker");
}

void pc_lock_child_exited(struct pc_server *server, pid_t pid)
{
	if (pid != server->locker_pid) {
		return;
	}
	server->locker_pid = 0;
	if (!server->locked || server->lock) {
		return;
	}
	/* The lock screen ended while still locked (crashed, killed, or never
	 * got going): stay locked, show the notice, try again a few times. */
	wlr_log(WLR_ERROR, "the lock screen exited; the session stays locked");
	if (server->config.lock_restart && server->locker_restarts < 3) {
		spawn_locker(server);
	}
}

static void set_focus(struct pc_server *server, struct wlr_surface *s)
{
	server->lock_focus = s;
	pc_update_keyboard_focus(server);
}

struct wlr_surface *pc_lock_keyboard_target(struct pc_server *server)
{
	if (server->lock_focus) {
		return server->lock_focus;
	}
	struct pc_lock_surface *ls;
	wl_list_for_each(ls, &server->lock_surfaces, link) {
		if (ls->lock_surface->surface->mapped) {
			return ls->lock_surface->surface;
		}
	}
	return NULL;
}

/* ---------------------------------------------------- lock surfaces */

static void lock_surface_map(struct wl_listener *l, void *data)
{
	struct pc_lock_surface *ls = wl_container_of(l, ls, map);
	struct pc_server *server = ls->server;
	/* the one on the screen with the pointer gets the keyboard */
	struct pc_output *out = pc_output_at(server, server->cursor->x, server->cursor->y);
	if (!server->lock_focus || (out && out->wlr_output == ls->lock_surface->output)) {
		set_focus(server, ls->lock_surface->surface);
	}
	pc_lock_pointer_motion(server, pc_now_ms());
}

static void lock_surface_destroy(struct wl_listener *l, void *data)
{
	struct pc_lock_surface *ls = wl_container_of(l, ls, destroy);
	struct pc_server *server = ls->server;
	wl_list_remove(&ls->link);
	wl_list_remove(&ls->map.link);
	wl_list_remove(&ls->destroy.link);
	if (server->lock_focus == ls->lock_surface->surface) {
		server->lock_focus = NULL;
		struct wlr_surface *next = pc_lock_keyboard_target(server);
		set_focus(server, next);
	}
	free(ls);
}

static void lock_new_surface(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, lock_new_surface);
	struct wlr_session_lock_surface_v1 *s = data;
	struct pc_output *out = pc_output_for_wlr(server, s->output);
	struct pc_lock_surface *ls = calloc(1, sizeof(*ls));
	ls->server = server;
	ls->lock_surface = s;
	ls->owner = (struct pc_owner){ PC_OWNER_LOCK, ls };
	ls->tree = wlr_scene_subsurface_tree_create(server->lock_tree, s->surface);
	ls->tree->node.data = &ls->owner;
	ls->map.notify = lock_surface_map;
	wl_signal_add(&s->surface->events.map, &ls->map);
	ls->destroy.notify = lock_surface_destroy;
	wl_signal_add(&s->events.destroy, &ls->destroy);
	wl_list_insert(&server->lock_surfaces, &ls->link);
	if (out) {
		wlr_scene_node_set_position(&ls->tree->node, out->full.x, out->full.y);
		wlr_session_lock_surface_v1_configure(s, out->full.width, out->full.height);
	} else {
		wlr_session_lock_surface_v1_configure(s, 640, 480);
	}
}

/* ------------------------------------------------------- lock, unlock */

static void enter_locked(struct pc_server *server, const char *why)
{
	if (server->locked) {
		return;
	}
	wlr_log(WLR_INFO, "locking the session (%s)", why);
	server->locked = true;
	server->locked_since_ms = pc_mono_ms();
	server->locker_restarts = 0;
	/* end grabs, Alt+Tab, drags: nothing of the desktop keeps input */
	pc_reset_cursor_mode(server);
	if (server->switching) {
		pc_modifiers_released(server, 0);
	}
	wlr_seat_pointer_clear_focus(server->seat);
	pc_pointer_focus_changed(server);   /* a game's pointer lock ends */
	wlr_seat_keyboard_notify_clear_focus(server->seat);
	wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	show_desktop(server, false);
	pc_lock_arrange(server);
	pc_logind_set_locked_hint(server, true);
	pc_idle_reset(server);
}

static void leave_locked(struct pc_server *server)
{
	wlr_log(WLR_INFO, "unlocked");
	server->locked = false;
	server->lock_focus = NULL;
	show_desktop(server, true);
	pc_lock_arrange(server);
	pc_logind_set_locked_hint(server, false);
	pc_screens_power(server, true);
	pc_idle_reset(server);
	pc_update_keyboard_focus(server);
	pc_cursor_motion(server, pc_now_ms());
}

static void lock_unlock(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, lock_unlock);
	wl_list_remove(&server->lock_unlock.link);
	wl_list_init(&server->lock_unlock.link);
	server->lock_unlocked_flag = true;
}

static void lock_destroy(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, lock_destroy);
	bool unlocked = server->lock_unlocked_flag;
	wl_list_remove(&server->lock_new_surface.link);
	wl_list_remove(&server->lock_unlock.link);
	wl_list_remove(&server->lock_destroy.link);
	server->lock = NULL;
	server->lock_unlocked_flag = false;
	if (unlocked) {
		leave_locked(server);
	} else if (server->locked) {
		wlr_log(WLR_ERROR, "the lock screen went away without unlocking: staying locked");
		server->lock_focus = NULL;
		pc_lock_arrange(server);
		pc_update_keyboard_focus(server);
	}
}

static void new_lock(struct wl_listener *l, void *data)
{
	struct pc_server *server = wl_container_of(l, server, new_lock);
	struct wlr_session_lock_v1 *lock = data;
	if (server->lock) {
		/* one lock screen at a time; the other one is told to go away */
		wlr_log(WLR_INFO, "a second lock screen asked to lock; refused");
		wlr_session_lock_v1_destroy(lock);
		return;
	}
	enter_locked(server, "lock screen asked");
	server->lock = lock;
	server->lock_unlocked_flag = false;
	server->lock_new_surface.notify = lock_new_surface;
	wl_signal_add(&lock->events.new_surface, &server->lock_new_surface);
	server->lock_unlock.notify = lock_unlock;
	wl_signal_add(&lock->events.unlock, &server->lock_unlock);
	server->lock_destroy.notify = lock_destroy;
	wl_signal_add(&lock->events.destroy, &server->lock_destroy);
	pc_lock_arrange(server);
	/* the desktop is already covered in this frame */
	wlr_session_lock_v1_send_locked(lock);
	pc_logind_release_sleep(server);
}

/* Win+L, logind, idle, suspend: lock and start the lock screen. */
void pc_lock_now(struct pc_server *server, const char *why)
{
	if (!server->locked) {
		enter_locked(server, why);
	}
	if (!server->lock) {
		spawn_locker(server);
	}
}

void pc_lock_before_sleep(struct pc_server *server)
{
	pc_lock_now(server, "suspend");
	if (server->lock) {
		pc_logind_release_sleep(server);
	}
	/* else released when the lock screen has locked, or after a timeout
	 * (logind's InhibitDelayMaxSec); the cover hides the desktop already */
}

void pc_lock_force_unlock(struct pc_server *server)
{
	if (!server->locked) {
		return;
	}
	if (server->lock || !server->config.lock_logind_unlock) {
		wlr_log(WLR_INFO, "logind Unlock ignored: the lock screen is running");
		return;
	}
	if (server->locker_pid > 0) {
		kill(-server->locker_pid, SIGTERM);
	}
	leave_locked(server);
}

/* A key or click while locked with no lock screen: start it again. */
bool pc_lock_key(struct pc_server *server)
{
	if (!server->locked || server->lock) {
		return false;
	}
	if (server->locker_pid <= 0) {
		server->locker_restarts = 0;
		spawn_locker(server);
	}
	return true;
}

/* ---------------------------------------------------------- pointer */

static struct wlr_surface *lock_surface_at(struct pc_server *server, double lx, double ly,
		double *sx, double *sy)
{
	struct wlr_scene_node *node =
		wlr_scene_node_at(&server->lock_tree->node, lx, ly, sx, sy);
	if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wlr_scene_surface *ss =
		wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
	if (!ss || !wlr_session_lock_surface_v1_try_from_wlr_surface(ss->surface)) {
		/* subsurfaces of a lock surface are fine too */
		if (ss && ss->surface) {
			struct wlr_surface *root = wlr_surface_get_root_surface(ss->surface);
			if (wlr_session_lock_surface_v1_try_from_wlr_surface(root)) {
				return ss->surface;
			}
		}
		return NULL;
	}
	return ss->surface;
}

void pc_lock_pointer_motion(struct pc_server *server, uint32_t time)
{
	if (!server->locked) {
		return;
	}
	double sx, sy;
	struct wlr_surface *s = lock_surface_at(server, server->cursor->x, server->cursor->y,
		&sx, &sy);
	if (s) {
		wlr_seat_pointer_notify_enter(server->seat, s, sx, sy);
		wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
	} else {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
	}
}

void pc_lock_button(struct pc_server *server)
{
	double sx, sy;
	struct wlr_surface *s = lock_surface_at(server, server->cursor->x, server->cursor->y,
		&sx, &sy);
	if (s) {
		struct wlr_surface *root = wlr_surface_get_root_surface(s);
		if (root != server->lock_focus) {
			set_focus(server, root);
		}
	} else {
		pc_lock_key(server);
	}
}

void pc_lock_init(struct pc_server *server)
{
	wl_list_init(&server->lock_surfaces);
	server->lock_tree = wlr_scene_tree_create(&server->scene->tree);
	wlr_scene_node_set_enabled(&server->lock_tree->node, false);
	server->lock_mgr = wlr_session_lock_manager_v1_create(server->display);
	server->new_lock.notify = new_lock;
	wl_signal_add(&server->lock_mgr->events.new_lock, &server->new_lock);
}
