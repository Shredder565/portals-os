/*
 * portals-compositor: the Portals window manager and compositor.
 *
 * This header holds the shared state. The code is split by topic:
 *   main.c     start-up, globals, child processes, shutdown
 *   config.c   reading compositor.conf
 *   output.c   screens, the output layout and the layer-shell (taskbar etc.)
 *   view.c     windows: placement, focus, maximise, snap, minimise, taskbar list
 *   xdg.c      Wayland windows and popups (xdg-shell, xdg-decoration)
 *   xwayland.c X11 windows (optional at build time)
 *   decor.c    title bars we draw ourselves (cairo + pango)
 *   input.c    keyboard, pointer, shortcuts, Alt+Tab
 *   control.c  a small test/control socket (off unless asked for)
 *   lock.c     the lock screen (ext-session-lock-v1): stays locked if the locker dies
 *   idle.c     idle timers: screen off, lock; idle-inhibit; output power (DPMS)
 *   logind.c   systemd-logind over D-Bus: Lock/Unlock, lock before suspend
 *   display.c  display settings (wlr-output-management), gamma, night light
 *   pointer.c  games: pointer constraints, relative motion, shortcut inhibit,
 *              virtual pointer/keyboard, touch, touchpad gestures
 *   textinput.c text-input-v3 <-> input-method-v2 relay (for IMEs)
 *
 * Built on wlroots 0.18 (the Debian 13 version).
 */
#ifndef PORTALS_COMPOSITOR_SERVER_H
#define PORTALS_COMPOSITOR_SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>
#include <xkbcommon/xkbcommon.h>

#include "config.h"

#define PC_TITLE_H 32       /* title bar height (logical px), like the Aurorae theme */
#define PC_BUTTON_W 46      /* caption button width, like Windows 11 */
#define PC_RADIUS 8         /* rounded top corners */
#define PC_RESIZE_MARGIN 6  /* invisible grab area around a window for resizing */
#define PC_SHADOW 14       /* shadow size around floating windows */
#define PC_SNAP_EDGE 2      /* how close to a screen edge counts as "at the edge" */

struct wlr_scene_tree;
struct wlr_scene_rect;
struct wlr_scene_buffer;
struct wlr_output;
struct wlr_surface;

/* What a scene-graph node belongs to; stored in wlr_scene_node.data. */
enum pc_owner_type { PC_OWNER_VIEW, PC_OWNER_LAYER, PC_OWNER_DECO, PC_OWNER_LOCK };
struct pc_owner {
	enum pc_owner_type type;
	void *ptr;
};

enum pc_view_type { PC_VIEW_XDG, PC_VIEW_X11 };
enum pc_snap { PC_SNAP_NONE, PC_SNAP_LEFT, PC_SNAP_RIGHT };
enum pc_button { PC_BTN_NONE, PC_BTN_MIN, PC_BTN_MAX, PC_BTN_CLOSE };

/* Where on a window the pointer is. */
enum pc_part {
	PC_PART_NONE, PC_PART_CLIENT, PC_PART_TITLE,
	PC_PART_BTN_MIN, PC_PART_BTN_MAX, PC_PART_BTN_CLOSE, PC_PART_EDGE,
};

struct pc_deco {
	struct wlr_scene_tree *tree;
	struct wlr_scene_buffer *title;     /* title bar picture */
	struct wlr_scene_rect *border[3];   /* left, right, bottom 1px outline */
	struct wlr_scene_buffer *shadow[8]; /* soft shadow: 4 edges, 4 corners */
	int drawn_w;                        /* width the picture was drawn for */
	float drawn_scale;
	bool drawn_active, drawn_max, drawn_square;
	enum pc_button drawn_hover, drawn_pressed;
	char *drawn_title;
};

struct pc_view {
	struct wl_list link;          /* server.views, front = most recently focused */
	struct pc_server *server;
	enum pc_view_type type;
	struct pc_owner owner;
	struct wlr_xdg_toplevel *xdg;
	struct wlr_xwayland_surface *xsurface;
	struct wlr_scene_tree *tree;          /* at the top-left of the client area */
	struct wlr_scene_tree *surface_tree;  /* the client's own surfaces */
	struct pc_deco deco;

	bool mapped, ssd, maximized, minimized, fullscreen;
	bool placed;                 /* got its first position */
	bool hidden_by_desktop;      /* minimised by Win+D, comes back on the next Win+D */
	int desktop_rank;            /* its place in the window order then (0 = front) */
	enum pc_snap snap;
	int x, y, w, h;              /* client area in layout coordinates */
	struct wlr_box saved;        /* client box to go back to after maximise/snap */
	struct wlr_box fs_saved;     /* client box before fullscreen */
	enum pc_button hover, pressed;
	/* resizing from the left/top: keep the right/bottom edge still until the
	 * client has taken the size we asked for */
	uint32_t anchor_edges;
	int anchor_right, anchor_bottom, anchor_w, anchor_h;

	struct wlr_foreign_toplevel_handle_v1 *ftl;
	struct wlr_output *ftl_output;
	struct wlr_xdg_toplevel_decoration_v1 *xdg_decoration;

	struct wl_listener map, unmap, commit, destroy;
	struct wl_listener request_move, request_resize, request_maximize;
	struct wl_listener request_minimize, request_fullscreen, set_title, set_app_id;
	struct wl_listener ftl_activate, ftl_maximize, ftl_minimize, ftl_close, ftl_fullscreen;
	/* X11 only */
	struct wl_listener associate, dissociate, request_configure, request_activate;
	struct wl_listener set_decorations;
	struct wlr_scene_tree *x11_surface_tree;
};

struct pc_output {
	struct wl_list link;
	struct pc_server *server;
	struct wlr_output *wlr_output;
	struct wlr_box full, usable;  /* layout coordinates */
	bool in_layout;               /* turned on (in settings); off = not in the layout */
	bool dpms_off;                /* blanked by the idle timer or output-power */
	bool gamma_applied;           /* a colour ramp is set (night light, gamma program) */
	struct wlr_scene_rect *lock_cover;      /* solid "locked" colour while locked */
	struct wlr_scene_buffer *lock_notice;   /* "This PC is locked" when no locker runs */
	struct wl_listener frame, request_state, destroy;
};

struct pc_layer {
	struct wl_list link;          /* server.layers */
	struct pc_server *server;
	struct pc_owner owner;
	struct wlr_layer_surface_v1 *layer_surface;
	struct wlr_scene_layer_surface_v1 *scene;
	struct wlr_scene_tree *popups;
	bool mapped;
	struct wl_listener map, unmap, commit, destroy, new_popup;
};

struct pc_keyboard {
	struct wl_list link;
	struct pc_server *server;
	struct wlr_keyboard *wlr_keyboard;
	struct wl_listener modifiers, key, destroy;
};

enum pc_cursor_mode { PC_CURSOR_PASSTHROUGH, PC_CURSOR_MOVE, PC_CURSOR_RESIZE,
	PC_CURSOR_BUTTON };

struct pc_child {
	struct wl_list link;
	pid_t pid;
	char *what;      /* "shell", "terminal", or "" */
	long started;    /* monotonic seconds */
};

struct pc_lock_surface;

struct pc_server {
	struct wl_display *display;
	struct wl_event_loop *loop;
	struct wlr_backend *backend;
	struct wlr_session *session;
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;
	struct pc_config config;
	const char *socket;
	bool shutting_down;          /* outputs going away at exit: arrange nothing */

	struct wlr_scene *scene;
	struct wlr_scene_output_layout *scene_layout;
	struct wlr_scene_rect *background;
	/* stacking order, bottom to top */
	struct wlr_scene_tree *layer_tree[4];  /* background, bottom, top, overlay */
	struct wlr_scene_tree *view_tree;
	struct wlr_scene_tree *fullscreen_tree;
	struct wlr_scene_tree *unmanaged_tree;
	struct wlr_scene_tree *ui_tree;        /* snap preview, Alt+Tab */
	struct wlr_scene_tree *drag_tree;
	struct wlr_scene_tree *lock_tree;      /* on top of everything while locked */

	struct wlr_output_layout *output_layout;
	struct wl_list outputs;
	struct wl_listener new_output, layout_change;

	struct wlr_xdg_shell *xdg_shell;
	struct wl_listener new_xdg_toplevel, new_xdg_popup;
	struct wl_list views;
	struct pc_view *focused;

	struct wlr_layer_shell_v1 *layer_shell;
	struct wl_listener new_layer_surface;
	struct wl_list layers;
	struct pc_layer *focused_layer;

	struct wlr_xdg_decoration_manager_v1 *xdg_deco_mgr;
	struct wl_listener new_xdg_decoration;
	struct wlr_server_decoration_manager *kde_deco_mgr;
	struct wlr_foreign_toplevel_manager_v1 *ftl_mgr;
	struct wlr_xdg_activation_v1 *activation;
	struct wl_listener request_activate;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit;
	struct wl_listener new_idle_inhibitor;
	int idle_inhibitors;
	/* idle.c */
	long last_activity_ms;
	bool screens_off;
	struct wl_event_source *idle_timer;
	struct wlr_output_power_manager_v1 *output_power;
	struct wl_listener output_power_set_mode;

	/* lock.c */
	struct wlr_session_lock_manager_v1 *lock_mgr;
	struct wl_listener new_lock;
	bool locked;                  /* the desktop is hidden */
	struct wlr_session_lock_v1 *lock;   /* the locker's lock, NULL if it died */
	bool lock_unlocked_flag;      /* the locker said unlock (destroy follows) */
	struct wl_listener lock_new_surface, lock_unlock, lock_destroy;
	struct wl_list lock_surfaces;       /* pc_lock_surface.link */
	struct wlr_surface *lock_focus;
	pid_t locker_pid;
	int locker_restarts;
	long locker_restart_window;
	long locked_since_ms;
	struct wl_event_source *sleep_release_timer;

	/* logind.c */
	void *bus;                    /* sd_bus * (NULL without logind) */
	struct wl_event_source *bus_source;
	char *session_path;
	int sleep_inhibit_fd;

	/* display.c */
	struct wlr_output_manager_v1 *output_mgr;
	struct wl_listener output_mgr_apply, output_mgr_test;
	struct wlr_gamma_control_manager_v1 *gamma_mgr;
	struct wl_listener gamma_set;
	struct wl_event_source *night_timer;
	int night_temp;               /* colour temperature in use, 6500 = off */

	/* pointer.c */
	struct wlr_relative_pointer_manager_v1 *relative_pointer;
	struct wlr_pointer_constraints_v1 *constraints;
	struct wl_listener new_constraint;
	struct wlr_pointer_constraint_v1 *active_constraint;
	struct wl_listener constraint_set_region, constraint_destroy;
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *kbd_inhibit;
	struct wl_listener new_kbd_inhibitor;
	struct wlr_virtual_pointer_manager_v1 *virtual_pointer;
	struct wl_listener new_virtual_pointer;
	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard;
	struct wl_listener new_virtual_keyboard;
	struct wlr_pointer_gestures_v1 *gestures;
	struct wl_listener swipe_begin, swipe_update, swipe_end;
	struct wl_listener pinch_begin, pinch_update, pinch_end, hold_begin, hold_end;
	struct wl_listener touch_down, touch_up, touch_motion, touch_cancel, touch_frame;
	bool has_touch;
	int touch_emulating_id;       /* touch on a title bar acts as the mouse (-1 = none) */
	struct wlr_tearing_control_manager_v1 *tearing;

	/* textinput.c */
	void *text_input_relay;
	struct wlr_cursor_shape_manager_v1 *cursor_shape;
	struct wl_listener request_cursor_shape;

	struct wlr_xwayland *xwayland;
	struct wl_listener xwayland_ready, new_xwayland_surface;

	/* input */
	struct wlr_seat *seat;
	struct wl_list keyboards;
	struct wl_listener new_input, request_cursor, request_set_selection;
	struct wl_listener request_set_primary_selection, request_start_drag, start_drag;
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_mgr;
	struct wl_listener cursor_motion, cursor_motion_absolute, cursor_button;
	struct wl_listener cursor_axis, cursor_frame;

	enum pc_cursor_mode cursor_mode;
	struct pc_view *grabbed;
	double grab_x, grab_y;
	struct wlr_box grab_box;
	uint32_t resize_edges;
	bool grab_unsnap;            /* dragging a maximised/snapped window: restore on first move */
	double grab_start_x, grab_start_y;
	enum pc_snap snap_preview;   /* while dragging: where the window would snap */
	bool snap_preview_max;
	struct wlr_scene_rect *snap_rect;
	uint32_t last_title_click_ms;
	struct pc_view *last_title_click_view;

	/* keyboard shortcuts */
	uint32_t swallowed[32];      /* keycodes whose release we eat */
	bool super_tap;              /* Super went down alone (for on_super_tap) */
	bool switching;              /* Alt+Tab is open */
	int switch_index;
	struct wlr_scene_buffer *switcher;
	bool desktop_shown;          /* Win+D state */

	/* children (shell, terminal, autostart) */
	struct wl_list children;
	int shell_restarts;
	long shell_restart_window;
	struct wl_event_source *sigchld, *sigterm, *sigint;

	/* control socket (tests) */
	int control_fd;
	char *control_path;
	struct wl_event_source *control_source;
};

/* main.c */
pid_t pc_spawn(struct pc_server *server, const char *cmd, const char *what);
long pc_monotonic_seconds(void);

/* output.c */
void pc_output_init(struct pc_server *server);
struct pc_output *pc_output_at(struct pc_server *server, double lx, double ly);
struct pc_output *pc_output_for_wlr(struct pc_server *server, struct wlr_output *o);
struct pc_output *pc_output_of_view(struct pc_view *view);
void pc_arrange_layers(struct pc_output *output);
void pc_arrange_all(struct pc_server *server);
void pc_layer_init(struct pc_server *server);
float pc_max_scale(struct pc_server *server);

/* view.c */
void pc_view_init_common(struct pc_view *view);
void pc_view_finish_common(struct pc_view *view);
void pc_view_mapped(struct pc_view *view);
void pc_view_unmapped(struct pc_view *view);
void pc_view_focus(struct pc_view *view);
void pc_view_focus_top(struct pc_server *server);
void pc_view_set_box(struct pc_view *view, int x, int y, int w, int h);
void pc_view_move(struct pc_view *view, int x, int y);
void pc_view_size_changed(struct pc_view *view, int w, int h);
void pc_view_maximize(struct pc_view *view, bool on);
void pc_view_snap(struct pc_view *view, enum pc_snap snap);
void pc_view_restore(struct pc_view *view);
void pc_view_minimize(struct pc_view *view, bool on);
void pc_view_fullscreen(struct pc_view *view, bool on);
void pc_view_close(struct pc_view *view);
void pc_view_set_ssd(struct pc_view *view, bool ssd);
void pc_view_title_changed(struct pc_view *view);
const char *pc_view_title(struct pc_view *view);
const char *pc_view_app_id(struct pc_view *view);
struct wlr_surface *pc_view_surface(struct pc_view *view);
void pc_view_refit_all(struct pc_server *server);
void pc_view_show_desktop(struct pc_server *server);
void pc_view_frame_box(struct pc_view *view, struct wlr_box *box);
struct pc_view *pc_view_from_surface(struct pc_server *server, struct wlr_surface *s);
void pc_view_update_output(struct pc_view *view);
void pc_view_send_configure(struct pc_view *view);

/* xdg.c */
void pc_xdg_init(struct pc_server *server);

/* xwayland.c */
void pc_xwayland_init(struct pc_server *server);
void pc_xwayland_finish(struct pc_server *server);

/* decor.c */
void pc_deco_create(struct pc_view *view);
void pc_deco_update(struct pc_view *view);
void pc_deco_destroy(struct pc_view *view);
enum pc_part pc_deco_part_at(struct pc_view *view, double lx, double ly);
struct wlr_buffer *pc_draw_switcher(struct pc_server *server, float scale,
	int *out_w, int *out_h);

/* input.c */
void pc_input_init(struct pc_server *server);
void pc_input_finish(struct pc_server *server);
bool pc_handle_shortcut(struct pc_server *server, uint32_t mods, xkb_keysym_t sym);
void pc_modifiers_released(struct pc_server *server, uint32_t mods);
void pc_cursor_motion(struct pc_server *server, uint32_t time);
void pc_cursor_button(struct pc_server *server, uint32_t time, uint32_t button,
	bool pressed);
void pc_switcher_update(struct pc_server *server);
void pc_focus_layer(struct pc_server *server, struct pc_layer *layer);
void pc_update_keyboard_focus(struct pc_server *server);
void pc_reset_cursor_mode(struct pc_server *server);
void pc_begin_interactive(struct pc_view *view, enum pc_cursor_mode mode,
	uint32_t edges);
uint32_t pc_now_ms(void);

/* input.c (more) */
void pc_activity(struct pc_server *server);
void pc_seat_update_caps(struct pc_server *server);
struct wlr_input_device;
void pc_keyboard_add(struct pc_server *server, struct wlr_input_device *dev, bool is_virtual);

/* lock.c */
void pc_lock_init(struct pc_server *server);
void pc_lock_now(struct pc_server *server, const char *why);
void pc_lock_force_unlock(struct pc_server *server);   /* logind Unlock: only when no locker runs */
void pc_lock_output_added(struct pc_output *out);
void pc_lock_arrange(struct pc_server *server);
bool pc_lock_key(struct pc_server *server);         /* a key/click while locked */
void pc_lock_child_exited(struct pc_server *server, pid_t pid);
void pc_lock_pointer_motion(struct pc_server *server, uint32_t time);
void pc_lock_button(struct pc_server *server);
struct wlr_surface *pc_lock_keyboard_target(struct pc_server *server);
void pc_lock_before_sleep(struct pc_server *server);
const char *pc_lock_state(struct pc_server *server);

/* idle.c */
long pc_mono_ms(void);
void pc_idle_init(struct pc_server *server);
void pc_idle_activity(struct pc_server *server);
void pc_idle_reset(struct pc_server *server);
void pc_output_set_power(struct pc_output *out, bool on);
void pc_screens_power(struct pc_server *server, bool on);

/* logind.c */
void pc_logind_init(struct pc_server *server);
void pc_logind_finish(struct pc_server *server);
void pc_logind_set_locked_hint(struct pc_server *server, bool locked);
void pc_logind_set_idle_hint(struct pc_server *server, bool idle);
void pc_logind_release_sleep(struct pc_server *server);
void pc_logind_take_sleep_inhibitor(struct pc_server *server);

/* display.c */
void pc_display_init(struct pc_server *server);
void pc_display_update(struct pc_server *server);  /* tell clients the current layout */
bool pc_output_place(struct pc_output *out, bool has_pos, int x, int y);
void pc_output_unplace(struct pc_output *out);
bool pc_display_configure(struct pc_server *server, const char *name, const char *what,
	const char *value, char *err, size_t errlen);
void pc_night_light_update(struct pc_server *server);
int pc_night_tick(void *data);
int pc_night_light_temp_at(const struct pc_config *c, int minute_of_day);
void pc_output_apply_gamma(struct pc_output *out);
struct wlr_output_state;
void pc_output_gamma_state(struct pc_output *out, struct wlr_output_state *state);

/* pointer.c */
void pc_pointer_init(struct pc_server *server);
bool pc_pointer_motion_constrained(struct pc_server *server, struct wlr_input_device *dev,
	uint64_t time_usec, double dx, double dy, double dx_unaccel, double dy_unaccel);
void pc_pointer_focus_changed(struct pc_server *server);
bool pc_shortcuts_inhibited(struct pc_server *server);
void pc_touch_attach(struct pc_server *server, struct wlr_input_device *dev);
struct wlr_scene_output;
bool pc_output_commit_tearing(struct pc_output *out, struct wlr_scene_output *so);
void pc_libinput_configure(struct pc_server *server, struct wlr_input_device *dev);

/* textinput.c */
void pc_text_input_init(struct pc_server *server);
void pc_text_input_finish(struct pc_server *server);
void pc_text_input_focus(struct pc_server *server, struct wlr_surface *surface);
struct wlr_keyboard;
bool pc_text_input_key(struct pc_server *server, struct wlr_keyboard *kb,
	uint32_t time, uint32_t key, uint32_t state);
bool pc_text_input_modifiers(struct pc_server *server, struct wlr_keyboard *kb);

/* decor.c (more) */
struct wlr_buffer *pc_draw_lock_notice(struct pc_server *server, int w, int h, float scale);

/* control.c */
bool pc_control_init(struct pc_server *server, const char *path);
void pc_control_finish(struct pc_server *server);
int pc_control_client(const char *path, int argc, char **argv);

#endif
